/**
 * @file
 * @brief Defines the daemon's durable model/tool execution protocol.
 *
 * Generalized turn supervision uses this partition to compile requests and advance bounded model continuations under
 * frozen route, checkpoint, workspace, tool, cancellation, and global-budget authority.
 * @see centurion.model.openai_chat
 * @see centurion.store
 */
export module centurion.daemon.model:tool_protocol;

import centurion.model.openai_chat;
import centurion.async;
import centurion.http;
import centurion.store;
import std;

namespace centurion::daemon {

/** @brief Production model-client settings supplied by the daemon composition root. */
export struct model_client_config {
  std::optional<std::string> model_base_url_{};         /**< CLIProxyAPI base URL, when model discovery is enabled. */
  std::vector<std::string>   trusted_http_hostnames_{}; /**< Explicit DNS names allowed by the model transport. */
  std::optional<std::string> model_api_key_{};          /**< CLIProxyAPI bearer credential, when required. */
};

/** @brief Test-only durable model/tool boundary observed by an inert-by-default fault hook. */
export enum class tool_turn_fault_point {
  after_model_pending_commit,           /**< Retry/failover pending state committed before route attempt admission. */
  after_model_attempt_freeze,           /**< Complete frozen attempt committed without a dispatch fact. */
  after_model_dispatch_fact_commit,     /**< Durable dispatch fact committed before the streaming transition. */
  after_model_dispatch_commit,          /**< Dispatch fact and streaming transition committed before provider I/O. */
  after_provider_response_received,     /**< Provider response received before any durable terminal interpretation. */
  after_provider_failure_commit,        /**< Classified provider failure committed before retry/fallback selection. */
  after_fallback_checkpoint_commit,     /**< Portable handoff committed before the next frozen candidate attempt. */
  before_call_admission,                /**< Provider call normalized but no logical call committed. */
  after_call_admission,                 /**< Accepted logical call committed before pending transition. */
  after_pending_transition,             /**< Pending logical call committed before dispatch. */
  after_dispatch_transition,            /**< Dispatch attempt committed before filesystem execution. */
  after_filesystem_result_received,     /**< Filesystem result received but not terminally committed. */
  after_terminal_result_commit,         /**< Exact terminal result committed before continuation. */
  after_continuation_checkpoint_commit, /**< Exact ordered tool-results checkpoint committed before the next model request. */
  before_continuation_provider_retry,   /**< Terminal history loaded before the next provider-attempt admission. */
};

/** @brief Optional test observer invoked synchronously at durable model/tool boundaries. */
export using tool_turn_fault_hook = std::function<void(tool_turn_fault_point)>;

/** @brief Optional monotonic clock seam for deterministic hard turn-budget tests. */
export using agent_turn_clock = std::function<std::chrono::steady_clock::time_point()>;

/** @brief Optional scripted model HTTP seam with the same effect-aware outcome as the production client. */
export using model_http_fetch =
    std::function<async::task<std::expected<http::response, http::error>>(http::client&, http::request)>;

/** @brief Stable fail-closed classification for the daemon-owned model/tool codec. */
export enum class model_tool_protocol_error {
  invalid_context,
  invalid_snapshot,
  unauthorized_tool_call,
  unknown_tool,
  multiple_tool_calls,
  excess_tool_calls,
  duplicate_tool_call,
  mixed_terminal_output,
  invalid_arguments,
  invalid_continuation,
};

/**
 * @brief Return a content-free diagnostic spelling for a model/tool codec failure.
 * @param value Stable failure classification.
 * @return Lower-case identifier containing no arguments, results, paths, or provider content.
 */
export auto model_tool_protocol_error_name(model_tool_protocol_error value) noexcept -> std::string_view;

/** @brief One complete provider-neutral tool call accepted from a normalized model stream. */
export struct accepted_model_tool_call {
  std::string provider_call_id_;  /**< Provider provenance, never the logical durable identity. */
  std::string tool_definition_id_;/**< Frozen snapshot entry this call was matched to and validated under. */
  std::string tool_name_;         /**< Exact versioned compiled tool name. */
  /**
   * @brief Typed read arguments, present only for the workspace-read definition.
   *
   * Empty for every other admitted capability. The canonical bounded arguments below are
   * always present and are what durable admission records; a typed executor-facing form for
   * the mutation capability arrives with the mutation executor, and until then a caller that
   * needs the typed form must refuse rather than reinterpret another tool's arguments as a
   * read.
   */
  std::optional<store::workspace_read_arguments> arguments_;
  std::string                                    canonical_arguments_json_; /**< Canonical bounded arguments. */
};

/** @brief Provider-neutral outcome of validating one complete normalized model response. */
export struct normalized_model_response {
  std::string                           provider_request_id_; /**< Provider request provenance. */
  std::string                           model_;               /**< Concrete provider-reported model identity. */
  std::string                           content_;             /**< Unmodified terminal assistant content. */
  model::openai_chat::finish_reason     finish_reason_;       /**< Unmodified normalized terminal reason. */
  model::openai_chat::usage             usage_;               /**< Unmodified provider token accounting. */
  std::vector<accepted_model_tool_call> tool_calls_;          /**< Accepted calls in stable provider batch order. */
};

/** @brief Provider-neutral continuation message reconstructed from one terminal durable tool call. */
export struct model_tool_continuation_message {
  /** @brief Position and provider role of one continuation message. */
  enum class role {
    assistant_tool_call, /**< Accepted assistant function-call message. */
    tool_result,         /**< Exact recorded terminal tool-result message. */
  };

  role                       role_;                   /**< Assistant-call or tool-result position. */
  std::string                call_id_;                /**< Stable provider or logical call identifier shared by both messages. */
  std::string                tool_name_;              /**< Exact versioned tool name. */
  std::string                canonical_payload_json_; /**< Canonical arguments or exact recorded terminal result. */
  std::optional<std::size_t> batch_ordinal_{};        /**< Generalized durable batch, absent for legacy calls. */
  std::optional<std::size_t> batch_position_{};       /**< Stable generalized position, absent for legacy calls. */
};

/**
 * @brief Render an OpenAI-compatible streaming request with no advertised tools.
 * @param model_name Exact frozen route model identity.
 * @param context_json Compiled provider-neutral user/assistant context array.
 * @return Canonical request JSON preserving the established zero-tool request shape.
 */
export auto render_openai_chat_request(std::string_view model_name, std::string_view context_json)
    -> std::expected<std::string, model_tool_protocol_error>;

/**
 * @brief Render an OpenAI-compatible request from one exact durable tool snapshot.
 *
 * Every entry of the frozen surface is advertised, in snapshot ordinal order.
 *
 * @param model_name Exact frozen route model identity.
 * @param context_json Compiled provider-neutral user/assistant context array.
 * @param snapshot Immutable empty or ordered multi-tool agent snapshot.
 * @param surface Compiled definitions positionally matching the snapshot's ordered entries.
 * @param continuation Provider-neutral accepted-call/result messages reconstructed from durable state.
 * @return Canonical provider request, or a content-free fail-closed classification.
 */
export auto render_openai_chat_request(std::string_view model_name, std::string_view context_json,
                                       const store::agent_tool_snapshot&                snapshot,
                                       std::span<const store::tool_definition>          surface,
                                       std::span<const model_tool_continuation_message> continuation = {})
    -> std::expected<std::string, model_tool_protocol_error>;

/**
 * @brief Render an OpenAI-compatible request from one accepted provider-neutral handoff checkpoint.
 * @param model_name Exact frozen fallback-route model identity.
 * @param checkpoint_json Canonical accepted handoff checkpoint compiled by the turn repository.
 * @param snapshot Immutable empty or ordered multi-tool agent snapshot.
 * @param surface Compiled definitions positionally matching the snapshot's ordered entries.
 * @param continuation Provider-neutral accepted-call/result messages reconstructed from durable state.
 * @return Canonical provider request, or a content-free fail-closed classification.
 */
export auto render_openai_chat_handoff_request(std::string_view model_name, std::string_view checkpoint_json,
                                               const store::agent_tool_snapshot&                snapshot,
                                               std::span<const store::tool_definition>          surface,
                                               std::span<const model_tool_continuation_message> continuation = {})
    -> std::expected<std::string, model_tool_protocol_error>;

/**
 * @brief Validate one normalized OpenAI-compatible response against the frozen agent tool snapshot.
 *
 * A call is matched to the frozen entry whose definition carries the name the call used, and
 * is then validated — arguments schema, canonicalization, and bounds — under **that** entry's
 * definition. A name no frozen entry carries is @ref model_tool_protocol_error::unknown_tool
 * per ADR-0039 and terminates the owning turn.
 *
 * @param response Complete stream-normalized provider response.
 * @param snapshot Immutable empty or ordered multi-tool agent snapshot.
 * @param surface Compiled definitions positionally matching the snapshot's ordered entries.
 * @return Preserved text response or one non-empty normalized bounded ordered tool batch.
 */
export auto normalize_openai_model_response(const model::openai_chat::response&     response,
                                            const store::agent_tool_snapshot&       snapshot,
                                            std::span<const store::tool_definition> surface)
    -> std::expected<normalized_model_response, model_tool_protocol_error>;

/**
 * @brief Reconstruct the accepted assistant call and exact terminal result from one durable logical call.
 *
 * The call is matched to its frozen entry by `tool_call::tool_definition_id_` — a lookup, not
 * a position — and every subsequent check (digest, tool name, arguments codec) is the matched
 * entry's. A call naming one tool can therefore never be validated under another tool's
 * rules; a call whose definition the snapshot never froze is refused outright, which keeps
 * the ADR-0039 authority violation terminal rather than repairable.
 *
 * @param snapshot Immutable snapshot that authorized the call.
 * @param surface Compiled definitions positionally matching the snapshot's ordered entries.
 * @param call Terminal durable logical call containing canonical arguments and result or deterministic error.
 * @return Exactly two provider-neutral continuation messages.
 */
export auto model_tool_continuation(const store::agent_tool_snapshot& snapshot, std::span<const store::tool_definition> surface,
                                    const store::tool_call& call)
    -> std::expected<std::array<model_tool_continuation_message, 2>, model_tool_protocol_error>;

} // namespace centurion::daemon
