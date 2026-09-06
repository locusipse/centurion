/**
 * @file
 * @brief Defines the daemon-owned read-only workspace tool executor.
 *
 * The module validates canonical relative requests and executes them under frozen store limits and workspace authority;
 * model protocol code owns admission, persistence, and continuation.
 * @see centurion.store
 * @see centurion.daemon.model:tool_protocol
 */
export module centurion.daemon.workspace_read;

import centurion.async;
import centurion.store;
import std;

namespace centurion::daemon {

/** @brief Stable redacted classification for a daemon-owned workspace read failure. */
export enum class workspace_read_failure_class {
  invalid_path,
  path_too_long,
  range_out_of_bounds,
  root_unavailable,
  not_found,
  permission_denied,
  symlink_rejected,
  not_regular,
  io_failure,
  result_too_large,
};

/** @brief Redacted workspace-read failure safe for durable status and diagnostics. */
export struct workspace_read_failure {
  workspace_read_failure_class classification_; /**< Stable failure class without path or content data. */
};

/** @brief Encoding used for the lossless content field in a canonical workspace-read result. */
export enum class workspace_read_content_encoding { utf8, base64 };

/** @brief Raw daemon-side request for one bounded workspace-relative read. */
export struct workspace_read_request {
  std::string                  path_;     /**< Untrusted UTF-8 relative path to normalize beneath the retained root. */
  std::uint64_t                offset_{}; /**< Requested starting byte offset. */
  std::optional<std::uint64_t> length_;   /**< Optional requested byte count. */
};

/**
 * @brief Normalize provider-supplied workspace-read arguments without opening a filesystem root.
 * @param request Untrusted relative path and optional byte range.
 * @param limits Frozen durable tool limits for the owning agent session.
 * @return Canonical arguments ready for durable admission, or a stable redacted failure.
 */
export auto normalize_workspace_read_request(const workspace_read_request&            request,
                                             const store::workspace_read_tool_limits& limits)
    -> std::expected<store::workspace_read_arguments, workspace_read_failure>;

/** @brief Canonical bounded result of one handle-relative regular-file read. */
export struct workspace_read_result {
  std::string                     normalized_path_;  /**< Canonical relative path used for handle-relative opening. */
  std::uint64_t                   requested_offset_; /**< Caller-requested byte offset. */
  std::optional<std::uint64_t>    requested_length_; /**< Caller-requested byte count, or empty for the bounded remainder. */
  std::uint64_t                   actual_offset_;    /**< First available byte position, capped at the observed file size. */
  std::uint64_t                   actual_length_;    /**< Number of raw file bytes encoded in the result. */
  bool                            truncated_;        /**< Whether an omitted-length read stopped at the frozen byte ceiling. */
  workspace_read_content_encoding content_encoding_; /**< Lossless representation used by content_. */
  std::string                     content_;          /**< UTF-8 text or base64-encoded raw bytes. */
  std::string                     sha256_;           /**< SHA-256 of the exact raw bytes before content encoding. */
  std::string                     canonical_json_;   /**< Exact bounded JSON ready for single-assignment persistence. */
};

/**
 * @brief Return the stable wire/log spelling of a redacted workspace-read failure.
 * @param value Failure classification.
 * @return Stable lower-case identifier containing no request or filesystem data.
 */
export auto workspace_read_failure_name(workspace_read_failure_class value) noexcept -> std::string_view;

/**
 * @brief Return the canonical result spelling of a workspace-read content encoding.
 * @param value Content encoding.
 * @return `utf8` or `base64`.
 */
export auto workspace_read_content_encoding_name(workspace_read_content_encoding value) noexcept -> std::string_view;

/** @brief Move-only daemon-owned reader retaining one already-open workspace root descriptor. */
export class workspace_file_reader {
  int _root_descriptor{-1};

  explicit workspace_file_reader(int root_descriptor) noexcept;

public:
  /** @brief Close the retained root descriptor. */
  ~workspace_file_reader();

  /**
   * @brief Move ownership of a retained root descriptor.
   * @param other Reader to consume.
   */
  workspace_file_reader(workspace_file_reader&& other) noexcept;

  /**
   * @brief Replace this reader with another retained root descriptor.
   * @param other Reader to consume.
   * @return This reader.
   */
  auto operator=(workspace_file_reader&& other) noexcept -> workspace_file_reader&;

  workspace_file_reader(const workspace_file_reader&)                    = delete;
  auto operator=(const workspace_file_reader&) -> workspace_file_reader& = delete;

  /**
   * @brief Open and retain an exact registered workspace root without following a root symlink.
   * @param root Canonical daemon-visible registered-root path.
   * @return Reader bound to the opened directory inode, or a redacted failure.
   */
  static auto open_root(const std::filesystem::path& root) -> std::expected<workspace_file_reader, workspace_read_failure>;

  /**
   * @brief Normalize and synchronously read one regular file beneath the retained root.
   * @param request Untrusted relative path and optional byte range.
   * @param limits Frozen durable tool limits for the owning agent session.
   * @return Canonical bounded result, or a stable redacted failure.
   */
  [[nodiscard]] auto read(const workspace_read_request& request, const store::workspace_read_tool_limits& limits) const
      -> std::expected<workspace_read_result, workspace_read_failure>;
};

/** @brief Terminal disposition of one bounded blocking-pool workspace read. */
export enum class workspace_read_execution_status {
  succeeded,         /**< The exact canonical read result completed while its fence remained current. */
  failed,            /**< The reader returned a stable redacted filesystem failure. */
  cancelled,         /**< Structured cancellation authoritatively won before result consumption. */
  deadline_exceeded, /**< Frozen read deadline won before result consumption. */
  saturated,         /**< The bounded blocking queue rejected admission; retry may succeed later. */
  stopped,           /**< The blocking pool had stopped accepting work. */
  stale,             /**< The captured attempt or generation was superseded before completion. */
};

/** @brief Structured redacted event status for workspace-read runtime telemetry. */
export enum class workspace_read_event_status {
  queued,            /**< Work was accepted by the bounded blocking queue. */
  started,           /**< A blocking worker began the owned filesystem operation. */
  succeeded,         /**< A current operation produced a successful canonical result. */
  failed,            /**< A current operation produced a redacted filesystem failure. */
  cancelled,         /**< Structured cancellation won. */
  deadline_exceeded, /**< Frozen read deadline won. */
  saturated,         /**< Bounded queue admission was rejected. */
  stopped,           /**< Pool shutdown rejected admission. */
  stale,             /**< Attempt or generation fencing rejected completion. */
  late_success,      /**< Success arrived after cancellation or fencing and was discarded. */
  late_failure,      /**< Failure arrived after cancellation or fencing and was discarded. */
};

/** @brief Owned attempt/generation fence shared by one logical tool call and its blocking work. */
export class workspace_read_fence {
  mutable std::mutex _mutex;
  std::string        _attempt_id;
  std::uint64_t      _generation;
  bool               _cancelled{};

public:
  /**
   * @brief Construct the current attempt and generation fence.
   * @param attempt_id Durable tool-call attempt identity.
   * @param generation Captured logical-call generation.
   */
  workspace_read_fence(std::string attempt_id, std::uint64_t generation);

  /**
   * @brief Report whether an attempt/generation may still publish a result.
   * @param attempt_id Candidate attempt identity.
   * @param generation Candidate generation.
   * @return `true` only while the candidate is current and not cancelled.
   */
  [[nodiscard]] auto accepts(std::string_view attempt_id, std::uint64_t generation) const -> bool;

  /**
   * @brief Authoritatively cancel the current attempt and advance its generation.
   * @param attempt_id Expected current attempt identity.
   * @param generation Expected current generation.
   * @return `true` only when this request won the current fence.
   */
  auto cancel(std::string_view attempt_id, std::uint64_t generation) -> bool;

  /**
   * @brief Supersede the current attempt with a new fenced attempt.
   * @param attempt_id Expected current attempt identity.
   * @param generation Expected current generation.
   * @param next_attempt_id Replacement attempt identity.
   * @return `true` only when the expected fence was current.
   */
  auto supersede(std::string_view attempt_id, std::uint64_t generation, std::string next_attempt_id) -> bool;

  /**
   * @brief Report whether the expected fence was authoritatively cancelled.
   * @param attempt_id Original attempt identity.
   * @param generation Original generation.
   * @return `true` only when cancellation advanced that exact fence.
   */
  [[nodiscard]] auto cancelled(std::string_view attempt_id, std::uint64_t generation) const -> bool;
};

/** @brief Fully owned input transferred to one blocking workspace-read operation. */
export struct workspace_read_execution_request {
  std::string                                  logical_call_id_; /**< Durable provider-neutral logical call identity. */
  std::string                                  attempt_id_;      /**< Durable dispatch attempt identity. */
  std::string                                  workspace_id_;    /**< Registered workspace identity, never an absolute path. */
  std::uint64_t                                generation_{};    /**< Captured cancellation/completion generation. */
  std::shared_ptr<const workspace_file_reader> reader_;          /**< Retained immutable root-handle owner. */
  workspace_read_request                       read_;            /**< Owned untrusted relative arguments. */
  store::workspace_read_tool_limits            limits_;          /**< Frozen durable read and result bounds. */
  std::shared_ptr<workspace_read_fence>        fence_;           /**< Owned attempt/generation completion fence. */
};

/** @brief Bounded terminal value returned to the durable caller after offload. */
export struct workspace_read_execution_result {
  workspace_read_execution_status       status_;     /**< Terminal runtime disposition. */
  std::string                           attempt_id_; /**< Captured attempt identity. */
  std::uint64_t                         generation_; /**< Captured generation. */
  std::optional<workspace_read_result>  result_;     /**< Canonical success, present only for succeeded. */
  std::optional<workspace_read_failure> failure_;    /**< Redacted reader failure, present only for failed. */
  bool                                  retryable_;  /**< Whether bounded admission may be retried. */
};

/** @brief Content- and path-redacted telemetry emitted by the workspace-read runtime. */
export struct workspace_read_telemetry {
  std::string                                 logical_call_id_; /**< Durable logical call identity. */
  std::string                                 attempt_id_;      /**< Durable attempt identity. */
  std::string                                 workspace_id_;    /**< Registered workspace identity. */
  std::uint64_t                               generation_{};    /**< Captured completion generation. */
  std::string                                 path_sha256_;  /**< SHA-256 of relative path bytes; raw path is never retained. */
  workspace_read_event_status                 status_;       /**< Structured runtime event status. */
  std::optional<workspace_read_failure_class> failure_;      /**< Stable redacted failure class. */
  std::optional<std::uint64_t>                byte_count_;   /**< Successful raw-byte count when available. */
  std::uint64_t                               latency_ms_{}; /**< Monotonic elapsed milliseconds. */
  bool                                        retryable_{};  /**< Whether admission may be retried. */
};

/** @brief Value-owned synchronous operation executed only on a blocking worker. */
export using workspace_read_operation = std::function<std::expected<workspace_read_result, workspace_read_failure>(
    const workspace_file_reader&, const workspace_read_request&, const store::workspace_read_tool_limits&)>;

/** @brief Thread-safe observer for redacted workspace-read telemetry. */
export using workspace_read_telemetry_sink = std::function<void(const workspace_read_telemetry&)>;

/** @brief Injectable monotonic clock used for structured latency telemetry. */
export using workspace_read_clock = std::function<std::chrono::steady_clock::time_point()>;

/**
 * @brief Return the stable spelling of a workspace-read execution status.
 * @param value Execution status.
 * @return Stable lower-case identifier.
 */
export auto workspace_read_execution_status_name(workspace_read_execution_status value) noexcept -> std::string_view;

/**
 * @brief Return the stable spelling of a workspace-read telemetry event.
 * @param value Event status.
 * @return Stable lower-case identifier.
 */
export auto workspace_read_event_status_name(workspace_read_event_status value) noexcept -> std::string_view;

/**
 * @brief Render one telemetry record as canonical path/content-redacted JSON.
 * @param value Structured telemetry record.
 * @return Canonical JSON containing only stable identifiers, hashes, sizes, and classifications.
 */
export auto workspace_read_telemetry_json(const workspace_read_telemetry& value) -> std::string;

/** @brief Daemon-owned control layer that offloads workspace reads to the bounded blocking pool. */
export class workspace_read_runtime {
  async::blocking_executor*     _executor;
  workspace_read_operation      _operation;
  workspace_read_telemetry_sink _telemetry;
  workspace_read_clock          _clock;

public:
  /**
   * @brief Bind runtime execution to the daemon-owned blocking pool.
   * @param executor Bounded pool whose lifetime encloses this runtime and its structured tasks.
   * @param telemetry Thread-safe redacted telemetry observer.
   * @param operation Optional synchronous test seam; empty selects `workspace_file_reader::read`.
   * @param clock Optional monotonic test clock; empty selects `steady_clock::now`.
   */
  explicit workspace_read_runtime(async::blocking_executor& executor, workspace_read_telemetry_sink telemetry = {},
                                  workspace_read_operation operation = {}, workspace_read_clock clock = {});

  workspace_read_runtime(const workspace_read_runtime&)                    = delete;
  auto operator=(const workspace_read_runtime&) -> workspace_read_runtime& = delete;

  /**
   * @brief Execute one fully owned request with structured cancellation and completion fencing.
   * @param request Owned request, retained root, limits, and attempt/generation fence.
   * @return Lazy task that resumes on its owning executor with a bounded terminal value.
   */
  auto execute(workspace_read_execution_request request) const -> async::task<workspace_read_execution_result>;
};

} // namespace centurion::daemon
