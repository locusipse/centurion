/**
 * @file
 * @brief Defines the trusted asynchronous HTTP client contract.
 *
 * The module models bounded requests, responses, streaming callbacks, trust classification, and transport failures
 * used primarily by provider-neutral model clients.
 * @see centurion.async
 * @see centurion.model
 */
export module centurion.http;

import centurion.async;
import std;

namespace centurion::http {

/** @brief HTTP request method supported by the initial transport. */
export enum class method {
  get,  /**< Retrieve a resource without a request body. */
  post, /**< Submit one bounded request body. */
};

/** @brief One HTTP header name and value. */
export struct header {
  std::string name_;  /**< Header field name. */
  std::string value_; /**< Header field value. */
};

/** @brief Stable transport failure classification. */
export enum class error_code {
  invalid_request,    /**< URL, header, or method violates the transport policy. */
  cancelled,          /**< Structured cancellation won before completion. */
  deadline_exceeded,  /**< The configured request deadline elapsed. */
  response_too_large, /**< Headers or body exceeded a configured bound. */
  transport,          /**< libcurl or the peer ended the transfer unsuccessfully. */
};

/** @brief Trustworthy observation of whether an HTTP request may have produced an external effect. */
export enum class external_effect {
  not_dispatched, /**< The transport observed that no request bytes were sent. */
  ambiguous,      /**< Dispatch occurred or the transport cannot prove that it did not occur. */
};

/** @brief Classified HTTP transport failure without provider semantics. */
export struct error {
  error_code      code_;                               /**< Stable transport classification. */
  std::string     message_;                            /**< Redacted diagnostic suitable for logs. */
  external_effect effect_{external_effect::ambiguous}; /**< Conservative external-effect observation. */
};

/** @brief Bounded HTTP request accepted by the loopback-only initial client. */
export struct request {
  method                    method_{method::get};               /**< HTTP method. */
  std::string               url_;                               /**< Numeric-loopback HTTP URL. */
  std::vector<header>       headers_;                           /**< Explicit request headers. */
  std::string               body_;                              /**< Optional POST body. */
  std::chrono::milliseconds timeout_{std::chrono::seconds(30)}; /**< Overall transfer deadline. */
  std::size_t               max_response_bytes_{1024U * 1024U}; /**< Maximum accepted response body. */
  std::size_t               max_header_bytes_{64U * 1024U};     /**< Maximum accepted response headers. */
};

/** @brief Completed bounded HTTP response. */
export struct response {
  long                     status_;  /**< HTTP response status code. */
  std::vector<header>      headers_; /**< Normalized response headers. */
  std::vector<std::string> chunks_;  /**< Body chunks in libcurl delivery order. */
  std::string              body_;    /**< Concatenated body bytes. */
};

/** @brief HTTP status and headers published before streamed body consumption. */
export struct response_head {
  long                status_;  /**< HTTP response status code. */
  std::vector<header> headers_; /**< Normalized response headers. */
};

/** @brief Capacity thresholds for one incrementally consumed response body. */
export struct stream_options {
  std::size_t buffer_capacity_{64U * 1024U};  /**< Maximum queued body bytes. */
  std::size_t resume_threshold_{32U * 1024U}; /**< Buffered-byte level at which a paused transfer resumes. */
};

/** @brief Observable flow-control counters for one streamed response. */
export struct stream_metrics {
  std::size_t peak_buffered_bytes_; /**< Highest queued-byte count observed. */
  std::size_t pause_count_;         /**< Number of times curl delivery paused for capacity. */
};

/** @brief Explicit opt-in policy for DNS names trusted on a local Compose network. */
export struct trusted_hostname_profile {
  std::vector<std::string> hostnames_; /**< Exact, case-insensitive DNS names the client may resolve over HTTP. */
};

/** @brief Move-only handle for one bounded incremental HTTP response body. */
export class stream_response {
  std::shared_ptr<void> _state;

  explicit stream_response(std::shared_ptr<void> state);

  friend class client;

public:
  /** @brief Cancel an unfinished transfer owned by this handle. */
  ~stream_response();

  /**
   * @brief Move ownership of a streamed response.
   * @param other Response whose ownership transfers.
   */
  stream_response(stream_response&& other) noexcept;

  /**
   * @brief Replace this response with another streamed response.
   * @param other Response whose ownership transfers.
   * @return This response after replacement.
   */
  auto operator=(stream_response&& other) noexcept -> stream_response&;

  /** @brief Stream responses cannot be copied. */
  stream_response(const stream_response&) = delete;

  /** @brief Stream responses cannot be copy-assigned. */
  auto operator=(const stream_response&) -> stream_response& = delete;

  /**
   * @brief Return the final HTTP status and headers.
   * @return Immutable response head available for this handle's lifetime.
   */
  [[nodiscard]] auto head() const noexcept -> const response_head&;

  /**
   * @brief Await the next response chunk or terminal end-of-stream.
   * @return A body chunk, `std::nullopt` at clean EOF, or a transport error.
   * @note Exactly one coroutine may await `next()` at a time.
   */
  auto next() -> async::task<std::expected<std::optional<std::string>, error>>;

  /**
   * @brief Snapshot bounded-buffer flow-control counters.
   * @return Peak queued bytes and curl pause count.
   */
  [[nodiscard]] auto metrics() const noexcept -> stream_metrics;
};

/** @brief Event-driven libcurl client attached to one libuv I/O executor. */
export class client {
  struct runtime;
  std::shared_ptr<runtime> _runtime;

  static auto stream_impl(std::shared_ptr<runtime> runtime, request value, stream_options options)
      -> async::task<std::expected<stream_response, error>>;

public:
  /**
   * @brief Attach one libcurl multi handle to an I/O executor.
   * @param executor Loop executor that owns all curl and libuv handles.
   * @param profile Explicit trusted-hostname policy for local Compose HTTP.
   * @throws std::runtime_error When libcurl or loop integration initialization fails.
   */
  explicit client(async::io_executor& executor, trusted_hostname_profile profile = {});

  /** @brief Cancel active transfers and retire loop-owned transport handles. */
  ~client();

  /** @brief Clients cannot be copied. */
  client(const client&) = delete;

  /** @brief Clients cannot be copy-assigned. */
  auto operator=(const client&) -> client& = delete;

  /** @brief Clients cannot move while active callbacks retain runtime identity. */
  client(client&&) = delete;

  /** @brief Clients cannot be move-assigned while active callbacks retain runtime identity. */
  auto operator=(client&&) -> client& = delete;

  /**
   * @brief Perform one bounded loopback HTTP transfer.
   * @param value Request and resource limits.
   * @return Completed response or classified transport failure.
   * @note The returned task retains transport ownership and may outlive this client object.
   * @pre The task is awaited from the executor supplied to this client.
   */
  auto fetch(request value) -> async::task<std::expected<response, error>>;

  /**
   * @brief Open one bounded incremental loopback HTTP response.
   * @param value Request and total resource limits.
   * @param options Per-stream buffering and resume thresholds.
   * @return Stream handle after final response headers arrive, or a transport failure.
   * @pre The task and all stream consumption run on the executor supplied to this client.
   */
  auto stream(request value, stream_options options = {}) -> async::task<std::expected<stream_response, error>>;
};

} // namespace centurion::http
