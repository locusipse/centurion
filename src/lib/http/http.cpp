/**
 * @file
 * @brief Implements bounded asynchronous HTTP transport over libcurl and libuv.
 *
 * Requests are validated against the declared trust policy, dispatched through the shared executor, and returned as
 * cancellation-aware buffered or streaming results for model-provider adapters.
 * @see centurion.http
 * @see centurion.async
 */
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

auto url_hostname(std::string_view url) -> std::optional<std::string> {
  constexpr auto scheme = std::string_view{"http://"};
  if (!url.starts_with(scheme)) {
    return std::nullopt;
  }
  const auto authority_end = url.find('/', scheme.size());
  const auto authority     = url.substr(scheme.size(), authority_end - scheme.size());
  if (authority.empty() || authority.front() == '[' || authority.find('@') != std::string_view::npos) {
    return std::nullopt;
  }
  const auto colon = authority.find(':');
  const auto host  = authority.substr(0, colon);
  if (host.empty() || (colon != std::string_view::npos && authority.find(':', colon + 1U) != std::string_view::npos)) {
    return std::nullopt;
  }
  if (!std::ranges::all_of(
          host, [](unsigned char character) { return std::isalnum(character) != 0 || character == '.' || character == '-'; }) ||
      std::ranges::none_of(host, [](unsigned char character) { return std::isalpha(character) != 0; })) {
    return std::nullopt;
  }
  return lower(std::string(host));
}

auto validate(const request& value, const trusted_hostname_profile& profile) -> std::optional<error> {
  if (!is_loopback_url(value.url_)) {
    const auto hostname = url_hostname(value.url_);
    const auto trusted  = hostname && std::ranges::any_of(profile.hostnames_, [&hostname](const std::string& candidate) {
                           return lower(candidate) == *hostname;
                          });
    if (!trusted) {
      return error{.code_    = error_code::invalid_request,
                   .message_ = "HTTP transport requires numeric loopback or an explicitly trusted hostname",
                   .effect_  = external_effect::not_dispatched};
    }
  }
  if (value.timeout_ <= std::chrono::milliseconds::zero() || value.max_response_bytes_ == 0U || value.max_header_bytes_ == 0U) {
    return error{.code_    = error_code::invalid_request,
                 .message_ = "HTTP request limits must be positive",
                 .effect_  = external_effect::not_dispatched};
  }
  if (value.method_ == method::get && !value.body_.empty()) {
    return error{.code_    = error_code::invalid_request,
                 .message_ = "GET request cannot contain a body",
                 .effect_  = external_effect::not_dispatched};
  }
  for (const auto& header : value.headers_) {
    if (header.name_.empty() || header.name_.find_first_of("\r\n:") != std::string::npos ||
        header.value_.find_first_of("\r\n") != std::string::npos) {
      return error{.code_    = error_code::invalid_request,
                   .message_ = "HTTP request contains an invalid header",
                   .effect_  = external_effect::not_dispatched};
    }
  }
  return std::nullopt;
}

struct stream_state {
  response_head           head_;
  std::deque<std::string> chunks_;
  std::size_t             buffered_bytes_{};
  std::size_t             buffer_capacity_{};
  std::size_t             resume_threshold_{};
  std::optional<error>    failure_;
  std::coroutine_handle<> waiting_{};
  async::executor*        executor_{};
  std::function<void()>   cancel_;
  std::function<void()>   unpause_;
  std::atomic_size_t      peak_buffered_bytes_{};
  std::atomic_size_t      pause_count_{};
  bool                    head_ready_{};
  bool                    complete_{};
  bool                    paused_{};
  bool                    next_pending_{};
};

auto update_peak(stream_state& state) -> void {
  auto peak = state.peak_buffered_bytes_.load(std::memory_order_relaxed);
  while (peak < state.buffered_bytes_ &&
         !state.peak_buffered_bytes_.compare_exchange_weak(peak, state.buffered_bytes_, std::memory_order_relaxed)) {
  }
}

auto notify_consumer(stream_state& state) -> void {
  if (const auto continuation = std::exchange(state.waiting_, {})) {
    state.executor_->post([continuation] { continuation.resume(); });
  }
}

struct stream_next_awaitable {
  std::shared_ptr<stream_state> state_;
  bool                          invalid_{};

  [[nodiscard]] auto await_ready() const noexcept -> bool {
    return false;
  }

  template <typename Promise>
  auto await_suspend(std::coroutine_handle<Promise> continuation) -> void {
    auto& executor = continuation.promise().current_executor();
    if (std::addressof(executor) != state_->executor_ || state_->next_pending_) {
      invalid_ = true;
      executor.post([continuation] { continuation.resume(); });
      return;
    }
    state_->next_pending_ = true;
    if (!state_->chunks_.empty() || state_->failure_ || state_->complete_) {
      executor.post([continuation] { continuation.resume(); });
      return;
    }
    state_->waiting_ = continuation;
  }

  auto await_resume() -> std::expected<std::optional<std::string>, error> {
    if (invalid_) {
      return std::unexpected(
          error{.code_ = error_code::invalid_request, .message_ = "HTTP stream requires one consumer on its I/O executor"});
    }
    state_->next_pending_ = false;
    if (!state_->chunks_.empty()) {
      auto chunk = std::move(state_->chunks_.front());
      state_->chunks_.pop_front();
      state_->buffered_bytes_ -= chunk.size();
      if (state_->paused_ && state_->buffered_bytes_ <= state_->resume_threshold_) {
        state_->unpause_();
      }
      return std::optional<std::string>(std::move(chunk));
    }
    if (state_->failure_) {
      return std::unexpected(*state_->failure_);
    }
    return std::nullopt;
  }
};

auto next_stream_chunk(std::shared_ptr<stream_state> state) -> async::task<std::expected<std::optional<std::string>, error>> {
  co_return co_await stream_next_awaitable{.state_ = std::move(state)};
}

} // namespace

struct client::runtime : std::enable_shared_from_this<runtime> {
  struct transfer {
    runtime*                                                           owner_{};
    request                                                            request_;
    response                                                           response_;
    std::optional<error>                                               failure_;
    std::optional<std::expected<response, error>>                      result_;
    std::coroutine_handle<>                                            continuation_{};
    std::shared_ptr<stream_state>                                      stream_;
    std::optional<std::expected<std::shared_ptr<stream_state>, error>> stream_open_result_;
    std::coroutine_handle<>                                            stream_open_continuation_{};
    CURL*                                                              easy_{};
    curl_slist*                                                        request_headers_{};
    std::size_t                                                        header_bytes_{};
    std::size_t                                                        accepted_body_bytes_{};
    bool                                                               cancelled_{};
    std::unique_ptr<std::stop_callback<std::function<void()>>>         cancellation_;
  };

  static auto observed_external_effect(const transfer& state) noexcept -> external_effect {
    if (!state.easy_)
      return external_effect::not_dispatched;
    long       request_bytes{};
    curl_off_t uploaded_bytes{};
    const auto request_status = curl_easy_getinfo(state.easy_, CURLINFO_REQUEST_SIZE, std::addressof(request_bytes));
    const auto upload_status  = curl_easy_getinfo(state.easy_, CURLINFO_SIZE_UPLOAD_T, std::addressof(uploaded_bytes));
    if (request_status == CURLE_OK && upload_status == CURLE_OK && request_bytes == 0L && uploaded_bytes == 0)
      return external_effect::not_dispatched;
    return external_effect::ambiguous;
  }

  static auto with_observed_effect(const transfer& state, error failure) -> error {
    failure.effect_ = observed_external_effect(state);
    return failure;
  }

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

  struct stream_awaitable {
    std::shared_ptr<runtime>  owner_;
    std::shared_ptr<transfer> transfer_;
    std::stop_token           token_;

    [[nodiscard]] auto await_ready() const noexcept -> bool {
      return false;
    }

    auto await_suspend(std::coroutine_handle<> continuation) -> void {
      transfer_->stream_open_continuation_ = continuation;
      owner_->start(transfer_, token_);
    }

    auto await_resume() -> std::expected<std::shared_ptr<stream_state>, error> {
      return std::move(*transfer_->stream_open_result_);
    }
  };

  async::io_executor*                                  executor_;
  uv_loop_t*                                           loop_{};
  CURLM*                                               multi_{};
  uv_timer_t                                           timer_{};
  std::unordered_map<CURL*, std::shared_ptr<transfer>> transfers_;
  std::unordered_set<socket_watch*>                    watches_;
  bool                                                 shutting_down_{};

  trusted_hostname_profile profile_;

  explicit runtime(async::io_executor& executor, trusted_hostname_profile profile)
      : executor_(std::addressof(executor)), profile_(std::move(profile)) {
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

  auto open_stream(request value, stream_options options, std::stop_token token) -> stream_awaitable {
    auto state                        = std::make_shared<transfer>();
    state->owner_                     = this;
    state->request_                   = std::move(value);
    state->stream_                    = std::make_shared<stream_state>();
    state->stream_->executor_         = executor_;
    state->stream_->buffer_capacity_  = options.buffer_capacity_;
    state->stream_->resume_threshold_ = options.resume_threshold_;
    return stream_awaitable{.owner_ = shared_from_this(), .transfer_ = std::move(state), .token_ = token};
  }

  static auto fetch(std::shared_ptr<runtime> owner, request value) -> async::task<std::expected<response, error>> {
    const auto token = co_await async::current_stop_token();
    co_return co_await owner->perform(std::move(value), token);
  }

  static auto write_callback(char* data, std::size_t size, std::size_t count, void* context) noexcept -> std::size_t {
    auto&      state = *static_cast<transfer*>(context);
    const auto bytes = size * count;
    if (state.stream_) {
      auto& stream = *state.stream_;
      if (bytes > state.request_.max_response_bytes_ - std::min(state.request_.max_response_bytes_, state.accepted_body_bytes_)) {
        stream.failure_ = error{.code_ = error_code::response_too_large, .message_ = "HTTP response body exceeded its limit"};
        return 0;
      }
      if (bytes > stream.buffer_capacity_ - std::min(stream.buffer_capacity_, stream.buffered_bytes_)) {
        stream.paused_ = true;
        stream.pause_count_.fetch_add(1U, std::memory_order_relaxed);
        return CURL_WRITEFUNC_PAUSE;
      }
      try {
        stream.chunks_.emplace_back(data, bytes);
        stream.buffered_bytes_ += bytes;
        state.accepted_body_bytes_ += bytes;
        update_peak(stream);
        notify_consumer(stream);
        return bytes;
      } catch (...) {
        stream.failure_ = error{.code_ = error_code::transport, .message_ = "HTTP stream buffering failed"};
        return 0;
      }
    }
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
      if (line.starts_with("HTTP/")) {
        state.response_.headers_.clear();
      }
      const auto colon = line.find(':');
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
      if (state.stream_ && (line == "\r\n" || line == "\n")) {
        long status{};
        curl_easy_getinfo(state.easy_, CURLINFO_RESPONSE_CODE, std::addressof(status));
        if (status >= 200L) {
          state.owner_->publish_stream_head(state, status);
        }
      }
      return bytes;
    } catch (...) {
      state.failure_ = error{.code_ = error_code::transport, .message_ = "HTTP header buffering failed"};
      return 0;
    }
  }

  auto configure(const std::shared_ptr<transfer>& state) -> std::optional<error> {
    if (auto invalid = validate(state->request_, profile_)) {
      return invalid;
    }
    if (state->stream_ && (state->stream_->buffer_capacity_ < static_cast<std::size_t>(CURL_MAX_WRITE_SIZE) ||
                           state->stream_->resume_threshold_ >= state->stream_->buffer_capacity_)) {
      return error{.code_    = error_code::invalid_request,
                   .message_ = "HTTP stream capacity must fit one curl chunk and exceed its resume threshold",
                   .effect_  = external_effect::not_dispatched};
    }
    state->easy_ = curl_easy_init();
    if (!state->easy_) {
      return error{.code_    = error_code::transport,
                   .message_ = "libcurl transfer initialization failed",
                   .effect_  = external_effect::not_dispatched};
    }
    for (const auto& field : state->request_.headers_) {
      const auto line = std::format("{}: {}", field.name_, field.value_);
      auto*      next = curl_slist_append(state->request_headers_, line.c_str());
      if (!next) {
        return error{.code_    = error_code::transport,
                     .message_ = "libcurl header allocation failed",
                     .effect_  = external_effect::not_dispatched};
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

  auto publish_stream_head(transfer& state, long status) -> void {
    auto& stream = *state.stream_;
    if (stream.head_ready_) {
      return;
    }
    stream.head_              = response_head{.status_ = status, .headers_ = std::move(state.response_.headers_)};
    stream.head_ready_        = true;
    state.stream_open_result_ = state.stream_;
    const auto continuation   = std::exchange(state.stream_open_continuation_, {});
    executor_->post([continuation] { continuation.resume(); });
  }

  auto finish_stream(const std::shared_ptr<transfer>& state, std::optional<error> failure) -> void {
    auto& stream = *state->stream_;
    if (stream.complete_) {
      return;
    }
    if (failure) {
      stream.failure_ = std::move(*failure);
      stream.chunks_.clear();
      stream.buffered_bytes_ = 0U;
    }
    stream.complete_ = true;
    cleanup(*state);
    if (!stream.head_ready_) {
      state->stream_open_result_ = std::unexpected(
          stream.failure_.value_or(error{.code_ = error_code::transport, .message_ = "HTTP response ended before headers"}));
      const auto continuation = std::exchange(state->stream_open_continuation_, {});
      executor_->post([continuation] { continuation.resume(); });
      return;
    }
    notify_consumer(stream);
  }

  auto fail(const std::shared_ptr<transfer>& state, error failure) -> void {
    if (state->stream_) {
      finish_stream(state, std::move(failure));
    } else {
      cleanup(*state);
      finish(state, std::unexpected(std::move(failure)));
    }
  }

  auto start(const std::shared_ptr<transfer>& state, std::stop_token token) -> void {
    if (!executor_->on_loop_thread()) {
      std::terminate();
    }
    if (shutting_down_ || token.stop_requested()) {
      fail(state, error{.code_    = error_code::cancelled,
                        .message_ = "HTTP request cancelled",
                        .effect_  = external_effect::not_dispatched});
      return;
    }
    if (auto failure = configure(state)) {
      fail(state, std::move(*failure));
      return;
    }
    transfers_.emplace(state->easy_, state);
    const auto weak = std::weak_ptr<transfer>(state);
    if (state->stream_) {
      state->stream_->cancel_ = [owner = weak_from_this(), weak] {
        if (auto runtime = owner.lock()) {
          runtime->executor_->post([runtime = std::move(runtime), weak] {
            if (auto transfer = weak.lock()) {
              runtime->cancel(transfer);
            }
          });
        }
      };
      state->stream_->unpause_ = [owner = weak_from_this(), weak] {
        if (auto runtime = owner.lock()) {
          if (auto transfer = weak.lock()) {
            runtime->resume_stream(transfer);
          }
        }
      };
    }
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
      fail(state, error{.code_    = error_code::transport,
                        .message_ = "libcurl rejected the transfer",
                        .effect_  = external_effect::not_dispatched});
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
    fail(state, with_observed_effect(*state, error{.code_ = error_code::cancelled, .message_ = "HTTP request cancelled"}));
  }

  auto resume_stream(const std::shared_ptr<transfer>& state) -> void {
    if (!state->easy_ || !transfers_.contains(state->easy_) || !state->stream_->paused_) {
      return;
    }
    state->stream_->paused_ = false;
    if (curl_easy_pause(state->easy_, CURLPAUSE_CONT) != CURLE_OK) {
      curl_multi_remove_handle(multi_, state->easy_);
      transfers_.erase(state->easy_);
      fail(state, error{.code_ = error_code::transport, .message_ = "libcurl failed to resume the HTTP stream"});
      return;
    }
    drive(CURL_SOCKET_TIMEOUT, 0);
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
      if (state->stream_) {
        std::optional<error> failure;
        if (state->stream_->failure_) {
          failure = std::move(*state->stream_->failure_);
        } else if (state->failure_) {
          failure = std::move(*state->failure_);
        } else if (message->data.result == CURLE_OPERATION_TIMEDOUT) {
          failure = with_observed_effect(
              *state, error{.code_ = error_code::deadline_exceeded, .message_ = "HTTP request deadline exceeded"});
        } else if (message->data.result != CURLE_OK) {
          failure = with_observed_effect(*state, error{.code_ = error_code::transport, .message_ = "HTTP transfer failed"});
        }
        if (!failure && !state->stream_->head_ready_ && status >= 200L) {
          publish_stream_head(*state, status);
        }
        finish_stream(state, std::move(failure));
        continue;
      }
      state->response_.status_              = status;
      std::expected<response, error> result = std::move(state->response_);
      if (state->failure_) {
        result = std::unexpected(std::move(*state->failure_));
      } else if (message->data.result == CURLE_OPERATION_TIMEDOUT) {
        result = std::unexpected(with_observed_effect(
            *state, error{.code_ = error_code::deadline_exceeded, .message_ = "HTTP request deadline exceeded"}));
      } else if (message->data.result != CURLE_OK) {
        result = std::unexpected(
            with_observed_effect(*state, error{.code_ = error_code::transport, .message_ = "HTTP transfer failed"}));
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

stream_response::stream_response(std::shared_ptr<void> state) : _state(std::move(state)) {
}

stream_response::~stream_response() {
  if (_state) {
    std::static_pointer_cast<stream_state>(_state)->cancel_();
  }
}

stream_response::stream_response(stream_response&& other) noexcept = default;

auto stream_response::operator=(stream_response&& other) noexcept -> stream_response& {
  if (this != std::addressof(other)) {
    if (_state) {
      std::static_pointer_cast<stream_state>(_state)->cancel_();
    }
    _state = std::move(other._state);
  }
  return *this;
}

auto stream_response::head() const noexcept -> const response_head& {
  return std::static_pointer_cast<stream_state>(_state)->head_;
}

auto stream_response::next() -> async::task<std::expected<std::optional<std::string>, error>> {
  return next_stream_chunk(std::static_pointer_cast<stream_state>(_state));
}

auto stream_response::metrics() const noexcept -> stream_metrics {
  const auto state = std::static_pointer_cast<stream_state>(_state);
  return stream_metrics{
      .peak_buffered_bytes_ = state->peak_buffered_bytes_.load(std::memory_order_relaxed),
      .pause_count_         = state->pause_count_.load(std::memory_order_relaxed),
  };
}

client::client(async::io_executor& executor, trusted_hostname_profile profile)
    : _runtime(std::make_shared<runtime>(executor, std::move(profile))) {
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

auto client::stream_impl(std::shared_ptr<runtime> runtime, request value, stream_options options)
    -> async::task<std::expected<stream_response, error>> {
  const auto token  = co_await async::current_stop_token();
  auto       opened = co_await runtime->open_stream(std::move(value), options, token);
  if (!opened) {
    co_return std::unexpected(std::move(opened.error()));
  }
  co_return stream_response(std::move(*opened));
}

auto client::stream(request value, stream_options options) -> async::task<std::expected<stream_response, error>> {
  return stream_impl(_runtime, std::move(value), options);
}

} // namespace centurion::http
