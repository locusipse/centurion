module;

#include <curl/curl.h>
#include <uv.h>

module centurion.http;

import centurion.async;
import std;

namespace centurion::http {
namespace {

auto is_loopback_url(std::string_view url) -> bool {
  constexpr auto ipv4         = std::string_view{"http://127.0.0.1"};
  constexpr auto ipv6         = std::string_view{"http://[::1]"};
  const auto     valid_suffix = [url](std::size_t host_length) {
    return url.size() == host_length || url[host_length] == ':' || url[host_length] == '/';
  };
  return (url.starts_with(ipv4) && valid_suffix(ipv4.size())) || (url.starts_with(ipv6) && valid_suffix(ipv6.size()));
}

auto lower(std::string value) -> std::string {
  std::ranges::transform(value, value.begin(),
                         [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
  return value;
}

auto validate(const request& value) -> std::optional<error> {
  if (!is_loopback_url(value.url_)) {
    return error{.code_ = error_code::invalid_request, .message_ = "initial HTTP transport requires a numeric loopback URL"};
  }
  if (value.timeout_ <= std::chrono::milliseconds::zero() || value.max_response_bytes_ == 0U || value.max_header_bytes_ == 0U) {
    return error{.code_ = error_code::invalid_request, .message_ = "HTTP request limits must be positive"};
  }
  if (value.method_ == method::get && !value.body_.empty()) {
    return error{.code_ = error_code::invalid_request, .message_ = "GET request cannot contain a body"};
  }
  for (const auto& header : value.headers_) {
    if (header.name_.empty() || header.name_.find_first_of("\r\n:") != std::string::npos ||
        header.value_.find_first_of("\r\n") != std::string::npos) {
      return error{.code_ = error_code::invalid_request, .message_ = "HTTP request contains an invalid header"};
    }
  }
  return std::nullopt;
}

} // namespace

struct client::runtime : std::enable_shared_from_this<runtime> {
  struct transfer {
    runtime*                                                   owner_{};
    request                                                    request_;
    response                                                   response_;
    std::optional<error>                                       failure_;
    std::optional<std::expected<response, error>>              result_;
    std::coroutine_handle<>                                    continuation_{};
    CURL*                                                      easy_{};
    curl_slist*                                                request_headers_{};
    std::size_t                                                header_bytes_{};
    bool                                                       cancelled_{};
    std::unique_ptr<std::stop_callback<std::function<void()>>> cancellation_;
  };

  struct socket_watch {
    uv_poll_t                poll_{};
    curl_socket_t            socket_{};
    std::shared_ptr<runtime> owner_;
  };

  struct close_context {
    std::shared_ptr<runtime> owner_;
  };

  struct transfer_awaitable {
    std::shared_ptr<runtime>  owner_;
    std::shared_ptr<transfer> transfer_;
    std::stop_token           token_;

    [[nodiscard]] auto await_ready() const noexcept -> bool {
      return false;
    }

    auto await_suspend(std::coroutine_handle<> continuation) -> void {
      transfer_->continuation_ = continuation;
      owner_->start(transfer_, token_);
    }

    auto await_resume() -> std::expected<response, error> {
      return std::move(*transfer_->result_);
    }
  };

  async::io_executor*                                  executor_;
  uv_loop_t*                                           loop_{};
  CURLM*                                               multi_{};
  uv_timer_t                                           timer_{};
  std::unordered_map<CURL*, std::shared_ptr<transfer>> transfers_;
  std::unordered_set<socket_watch*>                    watches_;
  bool                                                 shutting_down_{};

  explicit runtime(async::io_executor& executor) : executor_(std::addressof(executor)) {
  }

  auto initialize() -> std::optional<std::string> {
    static std::once_flag initialized;
    static CURLcode       global_status = CURLE_OK;
    std::call_once(initialized, [] { global_status = curl_global_init(CURL_GLOBAL_DEFAULT); });
    if (global_status != CURLE_OK) {
      return std::string("libcurl global initialization failed");
    }
    loop_  = static_cast<uv_loop_t*>(executor_->native_loop_handle());
    multi_ = curl_multi_init();
    if (!multi_) {
      return std::string("libcurl multi initialization failed");
    }
    if (uv_timer_init(loop_, std::addressof(timer_)) != 0) {
      curl_multi_cleanup(multi_);
      multi_ = nullptr;
      return std::string("libcurl timer initialization failed");
    }
    timer_.data = this;
    if (curl_multi_setopt(multi_, CURLMOPT_SOCKETFUNCTION, socket_callback) != CURLM_OK ||
        curl_multi_setopt(multi_, CURLMOPT_SOCKETDATA, this) != CURLM_OK ||
        curl_multi_setopt(multi_, CURLMOPT_TIMERFUNCTION, timer_callback) != CURLM_OK ||
        curl_multi_setopt(multi_, CURLMOPT_TIMERDATA, this) != CURLM_OK) {
      curl_multi_cleanup(multi_);
      multi_      = nullptr;
      timer_.data = new close_context{.owner_ = shared_from_this()};
      uv_close(reinterpret_cast<uv_handle_t*>(std::addressof(timer_)), timer_closed);
      return std::string("libcurl multi callback configuration failed");
    }
    return std::nullopt;
  }

  auto perform(request value, std::stop_token token) -> transfer_awaitable {
    auto state      = std::make_shared<transfer>();
    state->owner_   = this;
    state->request_ = std::move(value);
    return transfer_awaitable{.owner_ = shared_from_this(), .transfer_ = std::move(state), .token_ = token};
  }

  static auto fetch(std::shared_ptr<runtime> owner, request value) -> async::task<std::expected<response, error>> {
    const auto token = co_await async::current_stop_token();
    co_return co_await owner->perform(std::move(value), token);
  }

  static auto write_callback(char* data, std::size_t size, std::size_t count, void* context) noexcept -> std::size_t {
    auto&      state = *static_cast<transfer*>(context);
    const auto bytes = size * count;
    if (bytes > state.request_.max_response_bytes_ - std::min(state.request_.max_response_bytes_, state.response_.body_.size())) {
      state.failure_ = error{.code_ = error_code::response_too_large, .message_ = "HTTP response body exceeded its limit"};
      return 0;
    }
    try {
      if (state.response_.chunks_.size() >= 4096U) {
        state.failure_ = error{.code_ = error_code::response_too_large, .message_ = "HTTP response contained too many chunks"};
        return 0;
      }
      state.response_.chunks_.emplace_back(data, bytes);
      state.response_.body_.append(data, bytes);
      return bytes;
    } catch (...) {
      state.failure_ = error{.code_ = error_code::transport, .message_ = "HTTP response buffering failed"};
      return 0;
    }
  }

  static auto header_callback(char* data, std::size_t size, std::size_t count, void* context) noexcept -> std::size_t {
    auto&      state = *static_cast<transfer*>(context);
    const auto bytes = size * count;
    state.header_bytes_ += bytes;
    if (state.header_bytes_ > state.request_.max_header_bytes_) {
      state.failure_ = error{.code_ = error_code::response_too_large, .message_ = "HTTP response headers exceeded their limit"};
      return 0;
    }
    try {
      std::string_view line(data, bytes);
      const auto       colon = line.find(':');
      if (colon != std::string_view::npos) {
        auto name  = lower(std::string(line.substr(0, colon)));
        auto value = line.substr(colon + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
          value.remove_prefix(1);
        }
        while (!value.empty() && (value.back() == '\r' || value.back() == '\n')) {
          value.remove_suffix(1);
        }
        state.response_.headers_.push_back(header{.name_ = std::move(name), .value_ = std::string(value)});
      }
      return bytes;
    } catch (...) {
      state.failure_ = error{.code_ = error_code::transport, .message_ = "HTTP header buffering failed"};
      return 0;
    }
  }

  auto configure(const std::shared_ptr<transfer>& state) -> std::optional<error> {
    if (auto invalid = validate(state->request_)) {
      return invalid;
    }
    state->easy_ = curl_easy_init();
    if (!state->easy_) {
      return error{.code_ = error_code::transport, .message_ = "libcurl transfer initialization failed"};
    }
    for (const auto& field : state->request_.headers_) {
      const auto line = std::format("{}: {}", field.name_, field.value_);
      auto*      next = curl_slist_append(state->request_headers_, line.c_str());
      if (!next) {
        return error{.code_ = error_code::transport, .message_ = "libcurl header allocation failed"};
      }
      state->request_headers_ = next;
    }
    const auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(state->request_.timeout_).count();
    curl_easy_setopt(state->easy_, CURLOPT_URL, state->request_.url_.c_str());
    curl_easy_setopt(state->easy_, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(state->easy_, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(state->easy_, CURLOPT_PROTOCOLS_STR, "http");
    curl_easy_setopt(state->easy_, CURLOPT_NOPROXY, "*");
    curl_easy_setopt(state->easy_, CURLOPT_TIMEOUT_MS, static_cast<long>(timeout));
    curl_easy_setopt(state->easy_, CURLOPT_HTTPHEADER, state->request_headers_);
    curl_easy_setopt(state->easy_, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(state->easy_, CURLOPT_WRITEDATA, state.get());
    curl_easy_setopt(state->easy_, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(state->easy_, CURLOPT_HEADERDATA, state.get());
    curl_easy_setopt(state->easy_, CURLOPT_PRIVATE, state.get());
    if (state->request_.method_ == method::post) {
      curl_easy_setopt(state->easy_, CURLOPT_POST, 1L);
      curl_easy_setopt(state->easy_, CURLOPT_POSTFIELDS, state->request_.body_.data());
      curl_easy_setopt(state->easy_, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(state->request_.body_.size()));
    }
    return std::nullopt;
  }

  auto start(const std::shared_ptr<transfer>& state, std::stop_token token) -> void {
    if (!executor_->on_loop_thread()) {
      std::terminate();
    }
    if (shutting_down_ || token.stop_requested()) {
      finish(state, std::unexpected(error{.code_ = error_code::cancelled, .message_ = "HTTP request cancelled"}));
      return;
    }
    if (auto failure = configure(state)) {
      cleanup(*state);
      finish(state, std::unexpected(std::move(*failure)));
      return;
    }
    transfers_.emplace(state->easy_, state);
    const auto weak      = std::weak_ptr<transfer>(state);
    state->cancellation_ = std::make_unique<std::stop_callback<std::function<void()>>>(token, [owner = weak_from_this(), weak] {
      if (auto runtime = owner.lock()) {
        runtime->executor_->post([runtime = std::move(runtime), weak] {
          if (auto transfer = weak.lock()) {
            runtime->cancel(transfer);
          }
        });
      }
    });
    const auto added     = curl_multi_add_handle(multi_, state->easy_);
    if (added != CURLM_OK) {
      transfers_.erase(state->easy_);
      cleanup(*state);
      finish(state, std::unexpected(error{.code_ = error_code::transport, .message_ = "libcurl rejected the transfer"}));
      return;
    }
    drive(CURL_SOCKET_TIMEOUT, 0);
  }

  auto cancel(const std::shared_ptr<transfer>& state) -> void {
    if (!state->easy_ || !transfers_.contains(state->easy_)) {
      return;
    }
    state->cancelled_ = true;
    curl_multi_remove_handle(multi_, state->easy_);
    transfers_.erase(state->easy_);
    cleanup(*state);
    finish(state, std::unexpected(error{.code_ = error_code::cancelled, .message_ = "HTTP request cancelled"}));
  }

  auto cleanup(transfer& state) -> void {
    state.cancellation_.reset();
    if (state.request_headers_) {
      curl_slist_free_all(state.request_headers_);
      state.request_headers_ = nullptr;
    }
    if (state.easy_) {
      curl_easy_cleanup(state.easy_);
      state.easy_ = nullptr;
    }
  }

  auto finish(const std::shared_ptr<transfer>& state, std::expected<response, error> result) -> void {
    if (state->result_) {
      return;
    }
    state->result_          = std::move(result);
    const auto continuation = state->continuation_;
    executor_->post([continuation] { continuation.resume(); });
  }

  auto drain_completions() -> void {
    int messages{};
    while (auto* message = curl_multi_info_read(multi_, std::addressof(messages))) {
      if (message->msg != CURLMSG_DONE) {
        continue;
      }
      const auto found = transfers_.find(message->easy_handle);
      if (found == transfers_.end()) {
        continue;
      }
      auto state = found->second;
      curl_multi_remove_handle(multi_, message->easy_handle);
      transfers_.erase(found);
      long status{};
      curl_easy_getinfo(message->easy_handle, CURLINFO_RESPONSE_CODE, std::addressof(status));
      state->response_.status_              = status;
      std::expected<response, error> result = std::move(state->response_);
      if (state->failure_) {
        result = std::unexpected(std::move(*state->failure_));
      } else if (message->data.result == CURLE_OPERATION_TIMEDOUT) {
        result = std::unexpected(error{.code_ = error_code::deadline_exceeded, .message_ = "HTTP request deadline exceeded"});
      } else if (message->data.result != CURLE_OK) {
        result = std::unexpected(error{.code_ = error_code::transport, .message_ = "HTTP transfer failed"});
      }
      cleanup(*state);
      finish(state, std::move(result));
    }
  }

  auto drive(curl_socket_t socket, int action) -> void {
    int running{};
    if (curl_multi_socket_action(multi_, socket, action, std::addressof(running)) != CURLM_OK) {
      for (const auto& state : transfers_ | std::views::values) {
        state->failure_ = error{.code_ = error_code::transport, .message_ = "libcurl multi processing failed"};
      }
    }
    drain_completions();
  }

  static auto poll_callback(uv_poll_t* handle, int status, int events) -> void {
    auto& watch = *static_cast<socket_watch*>(handle->data);
    auto& owner = *watch.owner_;
    int   action{};
    if (status < 0) {
      action = CURL_CSELECT_ERR;
    } else {
      if ((events & UV_READABLE) != 0) {
        action |= CURL_CSELECT_IN;
      }
      if ((events & UV_WRITABLE) != 0) {
        action |= CURL_CSELECT_OUT;
      }
    }
    owner.drive(watch.socket_, action);
  }

  static auto poll_closed(uv_handle_t* handle) -> void {
    auto* watch = static_cast<socket_watch*>(handle->data);
    watch->owner_->watches_.erase(watch);
    delete watch;
  }

  static auto socket_callback(CURL*, curl_socket_t socket, int what, void* context, void* socket_context) -> int {
    auto& owner = *static_cast<runtime*>(context);
    auto* watch = static_cast<socket_watch*>(socket_context);
    if (what == CURL_POLL_REMOVE) {
      if (watch) {
        curl_multi_assign(owner.multi_, socket, nullptr);
        uv_poll_stop(std::addressof(watch->poll_));
        uv_close(reinterpret_cast<uv_handle_t*>(std::addressof(watch->poll_)), poll_closed);
      }
      return 0;
    }
    if (!watch) {
      watch             = new socket_watch{.socket_ = socket, .owner_ = owner.shared_from_this()};
      watch->poll_.data = watch;
      if (uv_poll_init_socket(owner.loop_, std::addressof(watch->poll_), socket) != 0) {
        delete watch;
        return -1;
      }
      owner.watches_.insert(watch);
      curl_multi_assign(owner.multi_, socket, watch);
    }
    int events{};
    if ((what & CURL_POLL_IN) != 0) {
      events |= UV_READABLE;
    }
    if ((what & CURL_POLL_OUT) != 0) {
      events |= UV_WRITABLE;
    }
    return uv_poll_start(std::addressof(watch->poll_), events, poll_callback) == 0 ? 0 : -1;
  }

  static auto curl_timer_callback(uv_timer_t* handle) -> void {
    auto& owner = *static_cast<runtime*>(handle->data);
    owner.drive(CURL_SOCKET_TIMEOUT, 0);
  }

  static auto timer_callback(CURLM*, long timeout_ms, void* context) -> int {
    auto& owner = *static_cast<runtime*>(context);
    uv_timer_stop(std::addressof(owner.timer_));
    if (timeout_ms >= 0) {
      uv_timer_start(std::addressof(owner.timer_), curl_timer_callback, static_cast<std::uint64_t>(timeout_ms), 0);
    }
    return 0;
  }

  static auto timer_closed(uv_handle_t* handle) -> void {
    delete static_cast<close_context*>(handle->data);
  }

  auto shutdown() -> void {
    if (std::exchange(shutting_down_, true)) {
      return;
    }
    auto active = transfers_ | std::views::values | std::ranges::to<std::vector>();
    for (const auto& state : active) {
      cancel(state);
    }
    curl_multi_cleanup(multi_);
    multi_ = nullptr;
    uv_timer_stop(std::addressof(timer_));
    timer_.data = new close_context{.owner_ = shared_from_this()};
    uv_close(reinterpret_cast<uv_handle_t*>(std::addressof(timer_)), timer_closed);
  }
};

client::client(async::io_executor& executor) : _runtime(std::make_shared<runtime>(executor)) {
  std::mutex                 mutex;
  std::condition_variable    ready;
  bool                       initialized{};
  std::optional<std::string> failure;
  if (executor.try_post([runtime = _runtime, &mutex, &ready, &initialized, &failure] {
        failure = runtime->initialize();
        {
          std::scoped_lock lock(mutex);
          initialized = true;
        }
        ready.notify_all();
      }) != async::schedule_status::accepted) {
    throw std::runtime_error("libcurl client initialization was rejected by the I/O executor");
  }
  std::unique_lock lock(mutex);
  ready.wait(lock, [&initialized] { return initialized; });
  if (failure) {
    throw std::runtime_error(*failure);
  }
}

client::~client() {
  if (_runtime) {
    _runtime->executor_->post([runtime = std::move(_runtime)] { runtime->shutdown(); });
  }
}

auto client::fetch(request value) -> async::task<std::expected<response, error>> {
  return runtime::fetch(_runtime, std::move(value));
}

} // namespace centurion::http
