/// @file
/// @brief Streaming HTTPS requests over the system's libcurl, on one driver thread.
///
/// The only code that includes curl's headers. Every transfer of the process runs on one driver thread that owns a curl
/// multi handle; a coroutine awaits its transfer and holds no thread while it waits. The driver hands each chunk of a
/// successful response's body to the caller's sink, on the driver thread, and resumes the awaiting coroutine on its own
/// executor when the transfer ends. Only HTTPS is spoken, over HTTP/1.1, with the system libcurl's trust store unless a
/// CA bundle is named; plain HTTP is allowed only to a loopback address, and only when the request asks for it (tests).
export module centurion.capabilities.https;

import std;
import centurion.engine.async;

export namespace centurion::capabilities::https {

/// The least libcurl the module runs on: the first with `CURLOPT_PROTOCOLS_STR`.
constexpr auto minimum_libcurl = std::string_view{"7.85.0"};

/// The most bytes of a failed response's body that are kept, for its error message.
constexpr auto max_error_body = std::size_t{65'536};

/// One POST.
struct request {
  std::string                           url_;         ///< `https://` URL, or loopback `http://`.
  std::vector<std::string>              headers_;     ///< Request headers, each `name: value`.
  std::string                           body_;        ///< Request body.
  std::optional<std::string>            ca_bundle_{}; ///< A CA bundle file instead of the trust store.
  std::chrono::steady_clock::time_point deadline_{std::chrono::steady_clock::time_point::max()}; ///< End of the whole transfer.
  std::chrono::milliseconds             stall_{120'000};        ///< Longest wait for any response byte.
  std::chrono::milliseconds             connect_{30'000};       ///< Longest wait for the connection.
  bool                                  allow_loopback_http_{}; ///< Accept `http://` to 127.0.0.1, ::1 or localhost.
};

/// Why a transfer ended without a complete response.
enum class failure {
  refused,   ///< The request was refused before any network access: a bad URL, or libcurl too old.
  connect,   ///< No connection: resolution, connection or TLS failed.
  transport, ///< The connection failed after it was made.
  stalled,   ///< No byte arrived within the stall timeout.
  deadline,  ///< The transfer's deadline passed.
  cancelled, ///< The caller's stop token was requested.
  aborted,   ///< The caller's sink asked to stop.
};

/// The stable name of @p kind.
/// @param kind A failure.
/// @return `refused`, `connect`, `transport`, `stalled`, `deadline`, `cancelled` or `aborted`.
[[nodiscard]] auto name(failure kind) -> std::string_view;

/// How a transfer ended.
struct response {
  long                                             status_{};       ///< HTTP status, 0 when none arrived.
  std::vector<std::pair<std::string, std::string>> headers_;        ///< Response headers, names in lower case.
  std::string                                      error_body_;     ///< Body of a status other than 2xx, at most 64 KiB.
  bool                                             body_started_{}; ///< Whether any byte of a 2xx body reached the sink.
  std::optional<failure>                           failure_{};      ///< Set when the transfer did not complete.
  std::string                                      detail_;         ///< libcurl's message for a failure; never a header.

  /// The value of header @p lower_name, if present.
  /// @param lower_name A header name in lower case.
  /// @return The last value received for it.
  [[nodiscard]] auto header(std::string_view lower_name) const -> std::optional<std::string_view>;
};

/// Receives the body of a 2xx response, chunk by chunk, on the driver thread. It returns `false` to abort the transfer.
using sink = std::function<bool(std::string_view)>;

/// Whether the libcurl loaded at run time is at least `minimum_libcurl`.
/// @return `true` when it is.
[[nodiscard]] auto libcurl_usable() -> bool;

/// The version of the libcurl loaded at run time, such as `8.7.1`.
/// @return Its version string.
[[nodiscard]] auto libcurl_version() -> std::string;

/// The driver: one thread and one curl multi handle that run every transfer given to it.
class driver {
  struct state;
  std::unique_ptr<state> _state;

public:
  /// Starts the driver thread.
  driver();
  /// Cancels every transfer still running, then joins the thread.
  ~driver();
  driver(driver const&)                    = delete;
  auto operator=(driver const&) -> driver& = delete;

  /// Starts a transfer. @p done is called once, on the driver thread, when it ends; never before `start` returns its id.
  /// @param call The request.
  /// @param body The sink for a 2xx body.
  /// @param done Called with how the transfer ended.
  /// @return The transfer's id, for `cancel`.
  auto start(request call, sink body, std::function<void(response)> done) -> std::uint64_t;

  /// Ends transfer @p id as cancelled, if it is still running.
  /// @param id A transfer id `start` returned.
  auto cancel(std::uint64_t id) -> void;
};

/// The process's driver, started on first use.
/// @return The one driver.
[[nodiscard]] auto shared_driver() -> driver&;

/// Awaits one transfer on a driver: the coroutine resumes on its own executor when the transfer ends, and its stop token
/// cancels the transfer.
class transfer_awaitable {
  struct state {
    engine::async::executor*                                 executor_{};
    std::coroutine_handle<>                                  continuation_{};
    response                                                 result_;
    std::atomic_bool                                         completed_{};
    std::atomic_bool                                         armed_{};
    std::atomic_bool                                         posted_{};
    std::optional<std::stop_callback<std::function<void()>>> cancellation_;

    auto post_resume() -> void {
      if (!posted_.exchange(true, std::memory_order_acq_rel)) {
        auto const continuation = continuation_;
        executor_->post([continuation] { continuation.resume(); });
      }
    }
  };

  driver*                _driver;
  request                _request;
  sink                   _sink;
  std::shared_ptr<state> _state = std::make_shared<state>();

public:
  /// Prepares a transfer of @p call on @p on, its body to @p body.
  /// @param on The driver; outlives the transfer.
  /// @param call The request.
  /// @param body The sink for a 2xx body.
  transfer_awaitable(driver& on, request call, sink body)
      : _driver(std::addressof(on)), _request(std::move(call)), _sink(std::move(body)) {
  }

  /// A transfer always suspends.
  /// @return `false`.
  [[nodiscard]] constexpr auto await_ready() const noexcept -> bool {
    return false;
  }

  /// Starts the transfer and ties it to the coroutine's stop token.
  /// @tparam Promise A task promise exposing its executor and stop token.
  /// @param continuation The suspended coroutine.
  template <typename Promise> auto await_suspend(std::coroutine_handle<Promise> continuation) -> void {
    _state->executor_     = std::addressof(continuation.promise().current_executor());
    _state->continuation_ = continuation;
    auto        shared    = _state;
    auto const  id        = _driver->start(std::move(_request), std::move(_sink), [shared](response ended) {
      shared->result_ = std::move(ended);
      shared->completed_.store(true, std::memory_order_release);
      if (shared->armed_.load(std::memory_order_acquire)) {
        shared->post_resume();
      }
    });
    auto* const on        = _driver;
    _state->cancellation_.emplace(continuation.promise().stop_token(), std::function<void()>([on, id] { on->cancel(id); }));
    _state->armed_.store(true, std::memory_order_release);
    if (_state->completed_.load(std::memory_order_acquire)) {
      _state->post_resume();
    }
  }

  /// How the transfer ended.
  /// @return The response.
  auto await_resume() -> response {
    _state->cancellation_.reset();
    return std::move(_state->result_);
  }
};

/// Awaits a POST of @p call on @p on.
/// @param on The driver; outlives the transfer.
/// @param call The request.
/// @param body The sink for a 2xx body.
/// @return The awaitable.
[[nodiscard]] inline auto post(driver& on, request call, sink body) -> transfer_awaitable {
  return transfer_awaitable{on, std::move(call), std::move(body)};
}

} // namespace centurion::capabilities::https
