/// @file
/// @brief The driver thread and its curl multi handle.
module;

#include <curl/curl.h>

module centurion.capabilities.https;

import std;

namespace centurion::capabilities::https {
namespace {

using clock_type = std::chrono::steady_clock;

constexpr auto idle_poll = std::chrono::milliseconds{1'000};

auto lower(std::string_view text) -> std::string {
  auto out = std::string{text};
  std::ranges::transform(out, out.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return out;
}

auto trim(std::string_view text) -> std::string_view {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
    text.remove_suffix(1);
  }
  return text;
}

// A loopback `http://` URL: the scheme, then 127.0.0.1, [::1] or localhost, then a port, a path or nothing.
auto loopback_http(std::string_view url) -> bool {
  constexpr auto scheme = std::string_view{"http://"};
  if (!url.starts_with(scheme)) {
    return false;
  }
  url.remove_prefix(scheme.size());
  for (auto const host : {std::string_view{"127.0.0.1"}, std::string_view{"[::1]"}, std::string_view{"localhost"}}) {
    if (url.starts_with(host) && (url.size() == host.size() || url[host.size()] == ':' || url[host.size()] == '/')) {
      return true;
    }
  }
  return false;
}

// One transfer: its easy handle, the caller's sink and completion, and what has arrived.
struct transfer {
  std::uint64_t                 id_{};
  CURL*                         easy_{};
  curl_slist*                   headers_{};
  request                       call_;
  sink                          sink_;
  std::function<void(response)> done_;
  response                      out_;
  clock_type::time_point        last_byte_{};
  bool                          aborted_{};

  transfer()                                   = default;
  transfer(transfer const&)                    = delete;
  auto operator=(transfer const&) -> transfer& = delete;
  ~transfer() {
    if (easy_ != nullptr) {
      curl_easy_cleanup(easy_);
    }
    if (headers_ != nullptr) {
      curl_slist_free_all(headers_);
    }
  }
};

auto status_of(transfer& t) -> long {
  if (t.out_.status_ == 0) {
    auto code = long{};
    curl_easy_getinfo(t.easy_, CURLINFO_RESPONSE_CODE, &code);
    t.out_.status_ = code;
  }
  return t.out_.status_;
}

auto on_body(char* data, std::size_t size, std::size_t count, void* user) -> std::size_t {
  auto&      t     = *static_cast<transfer*>(user);
  auto const bytes = size * count;
  t.last_byte_     = clock_type::now();
  auto const code  = status_of(t);
  if (code < 200 || code >= 300) {
    auto const room = max_error_body - std::min(max_error_body, t.out_.error_body_.size());
    t.out_.error_body_.append(data, std::min(room, bytes));
    return bytes;
  }
  t.out_.body_started_ = true;
  if (!t.sink_(std::string_view{data, bytes})) {
    t.aborted_ = true;
    return CURL_WRITEFUNC_ERROR;
  }
  return bytes;
}

auto on_header(char* data, std::size_t size, std::size_t count, void* user) -> std::size_t {
  auto&      t     = *static_cast<transfer*>(user);
  auto const bytes = size * count;
  auto const line  = std::string_view{data, bytes};
  t.last_byte_     = clock_type::now();
  if (line.starts_with("HTTP/")) {
    // A new response (after a 100 Continue, say): only the last one's headers count.
    t.out_.headers_.clear();
    t.out_.status_ = 0;
    return bytes;
  }
  if (auto const colon = line.find(':'); colon != std::string_view::npos) {
    t.out_.headers_.emplace_back(lower(trim(line.substr(0, colon))), std::string{trim(line.substr(colon + 1))});
  }
  return bytes;
}

} // namespace

auto name(failure kind) -> std::string_view {
  switch (kind) {
  case failure::refused:
    return "refused";
  case failure::connect:
    return "connect";
  case failure::transport:
    return "transport";
  case failure::stalled:
    return "stalled";
  case failure::deadline:
    return "deadline";
  case failure::cancelled:
    return "cancelled";
  case failure::aborted:
    return "aborted";
  }
  return "transport";
}

auto response::header(std::string_view lower_name) const -> std::optional<std::string_view> {
  auto found = std::optional<std::string_view>{};
  for (auto const& [key, value] : headers_) {
    if (key == lower_name) {
      found = value;
    }
  }
  return found;
}

auto libcurl_usable() -> bool {
  auto const* info = curl_version_info(CURLVERSION_NOW);
  return info != nullptr && info->version_num >= 0x075500;
}

auto libcurl_version() -> std::string {
  auto const* info = curl_version_info(CURLVERSION_NOW);
  return info != nullptr && info->version != nullptr ? std::string{info->version} : std::string{"unknown"};
}

/// The driver's shared state: transfers waiting to start, cancellations, the running transfers by id, and the thread.
struct driver::state {
  std::mutex                             mutex_;      ///< Guards the queues and the flag below.
  std::vector<std::unique_ptr<transfer>> starting_;   ///< Transfers waiting for the driver thread to add them.
  std::vector<std::uint64_t>             cancelling_; ///< Ids whose cancellation the driver thread has yet to apply.
  std::map<std::uint64_t, std::unique_ptr<transfer>>
                running_;    ///< The transfers on the multi handle, by id; the driver thread's alone.
  std::uint64_t next_id_{1}; ///< The next transfer's id.
  bool          stopping_{}; ///< Set when the driver is destroyed.
  CURLM*        multi_{};    ///< The curl multi handle.
  std::jthread  thread_;     ///< The driver thread.

  /// Ends @p t: removes it from the multi handle and calls its completion.
  /// @param t The transfer.
  /// @param why Its failure, or none for a response.
  /// @param detail What went wrong, for the response's detail.
  auto finish(std::unique_ptr<transfer> t, std::optional<failure> why, std::string detail = {}) -> void {
    curl_multi_remove_handle(multi_, t->easy_);
    if (why) {
      t->out_.failure_ = why;
      t->out_.detail_  = std::move(detail);
    } else {
      status_of(*t);
    }
    auto done = std::move(t->done_);
    auto out  = std::move(t->out_);
    t.reset();
    done(std::move(out));
  }

  /// Configures @p t's easy handle; a refusal is the reason.
  /// @param t The transfer.
  /// @return None when configured, else why the request is refused.
  auto configure(transfer& t) -> std::optional<std::string> {
    if (!libcurl_usable()) {
      return std::format("libcurl is older than {}", minimum_libcurl);
    }
    auto const http = t.call_.allow_loopback_http_ && loopback_http(t.call_.url_);
    if (!t.call_.url_.starts_with("https://") && !http) {
      return std::string{"only https URLs are allowed"};
    }
    t.easy_ = curl_easy_init();
    if (t.easy_ == nullptr) {
      return std::string{"libcurl could not make a handle"};
    }
    for (auto const& line : t.call_.headers_) {
      auto* next = curl_slist_append(t.headers_, line.c_str());
      if (next == nullptr) {
        return std::string{"libcurl could not hold a header"};
      }
      t.headers_ = next;
    }
    auto const protocols = http ? "http,https" : "https";
    auto const ms        = [](std::chrono::milliseconds d) { return static_cast<long>(d.count()); };
    auto       ok        = true;
    ok                   = ok && curl_easy_setopt(t.easy_, CURLOPT_URL, t.call_.url_.c_str()) == CURLE_OK;
    ok                   = ok && curl_easy_setopt(t.easy_, CURLOPT_PROTOCOLS_STR, protocols) == CURLE_OK;
    ok                   = ok && curl_easy_setopt(t.easy_, CURLOPT_REDIR_PROTOCOLS_STR, protocols) == CURLE_OK;
    ok                   = ok && curl_easy_setopt(t.easy_, CURLOPT_FOLLOWLOCATION, 0L) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1)) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_NOSIGNAL, 1L) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_SSL_VERIFYPEER, 1L) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_SSL_VERIFYHOST, 2L) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_CONNECTTIMEOUT_MS, ms(t.call_.connect_)) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_HTTPHEADER, t.headers_) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_POST, 1L) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(t.call_.body_.size())) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_POSTFIELDS, t.call_.body_.data()) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_WRITEFUNCTION, &on_body) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_WRITEDATA, &t) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_HEADERFUNCTION, &on_header) == CURLE_OK;
    ok = ok && curl_easy_setopt(t.easy_, CURLOPT_HEADERDATA, &t) == CURLE_OK;
    if (t.call_.ca_bundle_) {
      ok = ok && curl_easy_setopt(t.easy_, CURLOPT_CAINFO, t.call_.ca_bundle_->c_str()) == CURLE_OK;
    }
    if (!ok) {
      return std::string{"libcurl refused an option"};
    }
    return std::nullopt;
  }

  /// Moves the starting transfers onto the multi handle and ends the cancelled ones.
  auto take_requests() -> void {
    auto starting   = std::vector<std::unique_ptr<transfer>>{};
    auto cancelling = std::vector<std::uint64_t>{};
    {
      auto const lock = std::scoped_lock{mutex_};
      starting.swap(starting_);
      cancelling.swap(cancelling_);
    }
    for (auto& t : starting) {
      if (auto const refused = configure(*t)) {
        finish(std::move(t), failure::refused, *refused);
        continue;
      }
      if (curl_multi_add_handle(multi_, t->easy_) != CURLM_OK) {
        finish(std::move(t), failure::refused, "libcurl could not start the transfer");
        continue;
      }
      t->last_byte_ = clock_type::now();
      auto const id = t->id_;
      running_.emplace(id, std::move(t));
    }
    for (auto const id : cancelling) {
      if (auto found = running_.find(id); found != running_.end()) {
        auto t = std::move(found->second);
        running_.erase(found);
        finish(std::move(t), failure::cancelled);
      }
    }
  }

  /// Ends every transfer past its deadline or its stall timeout.
  auto expire() -> void {
    auto const now = clock_type::now();
    for (auto it = running_.begin(); it != running_.end();) {
      auto const& t   = *it->second;
      auto        why = std::optional<failure>{};
      if (now >= t.call_.deadline_) {
        why = failure::deadline;
      } else if (now - t.last_byte_ >= t.call_.stall_) {
        why = failure::stalled;
      }
      if (!why) {
        ++it;
        continue;
      }
      auto ended = std::move(it->second);
      it         = running_.erase(it);
      finish(std::move(ended), why);
    }
  }

  /// Ends every transfer libcurl reports done.
  auto collect() -> void {
    auto left = 0;
    while (auto* message = curl_multi_info_read(multi_, &left)) {
      if (message->msg != CURLMSG_DONE) {
        continue;
      }
      auto const found =
          std::ranges::find_if(running_, [&](auto const& entry) { return entry.second->easy_ == message->easy_handle; });
      if (found == running_.end()) {
        continue;
      }
      auto       t      = std::move(found->second);
      auto const result = message->data.result;
      running_.erase(found);
      if (result == CURLE_OK) {
        finish(std::move(t), std::nullopt);
      } else if (t->aborted_) {
        finish(std::move(t), failure::aborted);
      } else {
        auto const connect = result == CURLE_COULDNT_RESOLVE_HOST || result == CURLE_COULDNT_CONNECT ||
                             result == CURLE_SSL_CONNECT_ERROR || result == CURLE_PEER_FAILED_VERIFICATION ||
                             result == CURLE_OPERATION_TIMEDOUT || result == CURLE_SSL_CACERT_BADFILE ||
                             result == CURLE_COULDNT_RESOLVE_PROXY;
        auto const before  = !t->out_.body_started_ && t->out_.status_ == 0;
        finish(std::move(t), connect && before ? failure::connect : failure::transport, curl_easy_strerror(result));
      }
    }
  }

  /// The time until the next deadline or stall, at most one idle poll.
  /// @return Milliseconds for `curl_multi_poll`.
  [[nodiscard]] auto wait() const -> int {
    auto until = clock_type::now() + idle_poll;
    for (auto const& [id, t] : running_) {
      until = std::min({until, t->call_.deadline_, t->last_byte_ + t->call_.stall_});
    }
    auto const ms = std::chrono::duration_cast<std::chrono::milliseconds>(until - clock_type::now()).count();
    return static_cast<int>(std::clamp<long long>(ms, 0, idle_poll.count()));
  }

  /// The driver thread's loop: takes requests, runs and polls the multi handle, and ends transfers, until stopped.
  auto run() -> void {
    while (true) {
      {
        auto const lock = std::scoped_lock{mutex_};
        if (stopping_) {
          break;
        }
      }
      take_requests();
      auto running = 0;
      curl_multi_perform(multi_, &running);
      collect();
      expire();
      curl_multi_poll(multi_, nullptr, 0, wait(), nullptr);
    }
    // Stopping: every transfer still waiting or running ends as cancelled.
    {
      auto const lock = std::scoped_lock{mutex_};
      for (auto& t : starting_) {
        running_.emplace(t->id_, std::move(t));
      }
      starting_.clear();
    }
    while (!running_.empty()) {
      auto t = std::move(running_.begin()->second);
      running_.erase(running_.begin());
      if (t->easy_ == nullptr) {
        auto done    = std::move(t->done_);
        auto out     = std::move(t->out_);
        out.failure_ = failure::cancelled;
        done(std::move(out));
        continue;
      }
      finish(std::move(t), failure::cancelled);
    }
  }
};

driver::driver() : _state(std::make_unique<state>()) {
  static auto const initialised = curl_global_init(CURL_GLOBAL_DEFAULT);
  (void)initialised;
  _state->multi_  = curl_multi_init();
  _state->thread_ = std::jthread([s = _state.get()] { s->run(); });
}

driver::~driver() {
  {
    auto const lock   = std::scoped_lock{_state->mutex_};
    _state->stopping_ = true;
  }
  curl_multi_wakeup(_state->multi_);
  if (_state->thread_.joinable()) {
    _state->thread_.join();
  }
  curl_multi_cleanup(_state->multi_);
}

auto driver::start(request call, sink body, std::function<void(response)> done) -> std::uint64_t {
  auto t   = std::make_unique<transfer>();
  t->call_ = std::move(call);
  t->sink_ = std::move(body);
  t->done_ = std::move(done);
  auto id  = std::uint64_t{};
  {
    auto const lock = std::scoped_lock{_state->mutex_};
    id              = _state->next_id_++;
    t->id_          = id;
    _state->starting_.push_back(std::move(t));
  }
  curl_multi_wakeup(_state->multi_);
  return id;
}

auto driver::cancel(std::uint64_t id) -> void {
  {
    auto const lock = std::scoped_lock{_state->mutex_};
    _state->cancelling_.push_back(id);
  }
  curl_multi_wakeup(_state->multi_);
}

auto shared_driver() -> driver& {
  static auto one = driver{};
  return one;
}

} // namespace centurion::capabilities::https
