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
  std::string                     provider_call_id_;         /**< Provider provenance, never the logical durable identity. */
  std::string                     tool_name_;                /**< Exact versioned compiled tool name. */
  store::workspace_read_arguments arguments_;                /**< Typed normalized and bounded arguments. */
  std::string                     canonical_arguments_json_; /**< Canonical bounded arguments for durable admission. */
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
 * @param model_name Exact frozen route model identity.
 * @param context_json Compiled provider-neutral user/assistant context array.
 * @param snapshot Immutable empty or exact-one-tool agent snapshot.
 * @param definition Exact compiled tool definition referenced by the snapshot.
 * @param continuation Provider-neutral accepted-call/result messages reconstructed from durable state.
 * @return Canonical provider request, or a content-free fail-closed classification.
 */
export auto render_openai_chat_request(std::string_view model_name, std::string_view context_json,
                                       const store::agent_tool_snapshot& snapshot, const store::tool_definition& definition,
                                       std::span<const model_tool_continuation_message> continuation = {})
    -> std::expected<std::string, model_tool_protocol_error>;

/**
 * @brief Render an OpenAI-compatible request from one accepted provider-neutral handoff checkpoint.
 * @param model_name Exact frozen fallback-route model identity.
 * @param checkpoint_json Canonical accepted handoff checkpoint compiled by the turn repository.
 * @param snapshot Immutable empty or exact-one-tool agent snapshot.
 * @param definition Exact compiled tool definition referenced by the snapshot.
 * @param continuation Provider-neutral accepted-call/result messages reconstructed from durable state.
 * @return Canonical provider request, or a content-free fail-closed classification.
 */
export auto render_openai_chat_handoff_request(std::string_view model_name, std::string_view checkpoint_json,
                                               const store::agent_tool_snapshot&                snapshot,
                                               const store::tool_definition&                    definition,
                                               std::span<const model_tool_continuation_message> continuation = {})
    -> std::expected<std::string, model_tool_protocol_error>;

/**
 * @brief Validate one normalized OpenAI-compatible response against the frozen agent tool snapshot.
 * @param response Complete stream-normalized provider response.
 * @param snapshot Immutable empty or exact-one-tool agent snapshot.
 * @param definition Exact compiled tool definition referenced by the snapshot.
 * @return Preserved text response or one non-empty normalized bounded ordered tool batch.
 */
export auto normalize_openai_model_response(const model::openai_chat::response& response,
                                            const store::agent_tool_snapshot& snapshot, const store::tool_definition& definition)
    -> std::expected<normalized_model_response, model_tool_protocol_error>;

/**
 * @brief Reconstruct the accepted assistant call and exact terminal result from one durable logical call.
 * @param snapshot Immutable snapshot that authorized the call.
 * @param call Terminal durable logical call containing canonical arguments and result or deterministic error.
 * @return Exactly two provider-neutral continuation messages.
 */
export auto model_tool_continuation(const store::agent_tool_snapshot& snapshot, const store::tool_call& call)
    -> std::expected<std::array<model_tool_continuation_message, 2>, model_tool_protocol_error>;

} // namespace centurion::daemon
