/**
 * @file
 * @brief Declares the daemon-owned console application engine.
 *
 * This private boundary coordinates repositories, model readiness, command parsing, run/interaction bridges, and
 * snapshot observation independently of loopback or gRPC framing.
 * @see console_service.hpp
 * @see console_command.hpp
 */
#pragma once

#include "chat_prerequisites.hpp"
#include "console_command.hpp"
#include "database_factory_handle.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace centurion::service {

/** @brief Stable daemon-domain classification for console operation failures. */
enum class console_error_code {
  unauthenticated,
  invalid_argument,
  not_found,
  conflict,
  failed_precondition,
  resource_exhausted,
  unavailable,
  cancelled,
  internal,
};

/** @brief Redacted failure returned by daemon-private console operations. */
class console_error {
  console_error_code _code;
  std::string        _message;

public:
  console_error(console_error_code code, std::string message);
  [[nodiscard]] auto code() const noexcept -> console_error_code;
  [[nodiscard]] auto message() const noexcept -> std::string_view;
};

/** @brief Transport-authenticated identity; caller payloads never populate it. */
struct console_principal {
  std::string id_;
};

/** @brief Durable daemon-domain console lifecycle. */
enum class console_status { open, closed };

/** @brief Authorized console projection returned by daemon operations. */
struct console_session_value {
  std::string                                                     id_;
  std::optional<std::string>                                      title_;
  console_status                                                  status_;
  std::uint64_t                                                   last_entry_sequence_;
  std::chrono::sys_time<std::chrono::milliseconds>                created_at_;
  std::chrono::sys_time<std::chrono::milliseconds>                updated_at_;
  std::optional<std::chrono::sys_time<std::chrono::milliseconds>> closed_at_;
};

/** @brief Domain request for idempotent console creation. */
struct create_console_request {
  std::string                request_id_;
  std::optional<std::string> title_;
};

/** @brief Domain request for one authorized console lookup. */
struct get_console_request {
  std::string console_session_id_;
};

/** @brief Domain request for one authorized console-list page. */
struct list_consoles_request {
  std::vector<console_status> statuses_;
  std::uint32_t               page_size_{};
  std::string                 page_token_;
};

/** @brief Authorized console-list page and opaque continuation token. */
struct console_session_page {
  std::vector<console_session_value> sessions_;
  std::string                        next_page_token_;
};

/** @brief Domain request for idempotently closing one authorized console. */
struct close_console_request {
  std::string request_id_;
  std::string console_session_id_;
};

/** @brief Durable console entry kind exposed by the daemon domain boundary. */
enum class console_entry_kind { user_input, assistant_output, command_request, command_result, daemon_notice };

/** @brief Durable console/run relationship exposed by submission results. */
enum class console_run_relationship { chat_turn, workflow_command };

/** @brief Durable console turn status exposed by submission results. */
enum class console_turn_status { accepted, running, waiting, completed, failed, cancelled };

/** @brief One linked run reference returned from submission. */
struct console_run_link_value {
  std::string                                      console_session_id_;
  std::string                                      run_id_;
  std::string                                      source_entry_id_;
  console_run_relationship                         relationship_;
  std::chrono::sys_time<std::chrono::milliseconds> created_at_;
};

/** @brief Conversational turn identity returned from admission. */
struct console_turn_value {
  std::string                                                     id_;
  std::string                                                     console_session_id_;
  std::string                                                     input_entry_id_;
  std::string                                                     run_id_;
  std::optional<std::string>                                      response_entry_id_;
  std::optional<std::string>                                      terminal_notice_entry_id_;
  console_turn_status                                             status_;
  std::chrono::sys_time<std::chrono::milliseconds>                created_at_;
  std::chrono::sys_time<std::chrono::milliseconds>                updated_at_;
  std::optional<std::chrono::sys_time<std::chrono::milliseconds>> completed_at_;
};

/** @brief One fully hydrated committed transcript entry. */
struct console_entry_value {
  std::string                                      id_;
  std::string                                      console_session_id_;
  std::uint64_t                                    sequence_{};
  console_entry_kind                               kind_;
  std::string                                      content_json_;
  std::chrono::sys_time<std::chrono::milliseconds> created_at_;
  std::optional<console_turn_value>                turn_;
  std::vector<console_run_link_value>              run_links_;
};

/** @brief Daemon-authoritative classification of submitted input. */
enum class console_input_disposition { no_op, conversational, command };

/** @brief Domain request carrying opaque console input. */
struct submit_console_request {
  std::string request_id_;
  std::string console_session_id_;
  std::string input_;
};

/** @brief Committed result of one console submission. */
struct submit_console_result {
  console_input_disposition           disposition_;
  std::optional<console_entry_value>  input_entry_;
  std::optional<console_entry_value>  result_entry_;
  std::optional<console_turn_value>   turn_;
  std::vector<console_run_link_value> run_links_;
};

/** @brief Stable terminal model-refresh projection used by console and typed adapters. */
struct model_refresh_value {
  std::string                                      snapshot_id_;
  std::optional<std::string>                       generation_id_;
  bool                                             succeeded_{};
  std::size_t                                      discovered_count_{};
  std::size_t                                      qualified_count_{};
  std::size_t                                      unqualified_count_{};
  std::chrono::sys_time<std::chrono::milliseconds> completed_at_;
  bool                                             replayed_{};
  bool                                             admission_ready_{};
  std::string                                      readiness_detail_;
  std::optional<std::string>                       error_category_;
  std::optional<std::string>                       error_detail_;
  std::uint64_t                                    catalog_revision_{};
  std::string                                      catalog_revision_source_;
  bool                                             availability_stale_{};
  std::string                                      readiness_state_;
  std::string                                      readiness_reason_;
};

/** @brief One exact, redacted model catalog row exposed by daemon operations. */
struct model_catalog_value {
  std::string                provider_;
  std::string                model_;
  std::string                state_;
  std::string                reason_;
  bool                       availability_stale_{};
  std::optional<std::string> registry_entry_id_;
  std::optional<std::string> discovery_snapshot_id_;
  std::optional<std::string> model_family_;
  std::optional<std::string> chat_support_status_;
  std::optional<std::string> interaction_mode_;
  std::optional<std::string> streaming_review_;
  std::optional<std::string> tool_calls_review_;
  std::optional<std::string> structured_output_review_;
  std::optional<std::size_t> context_limit_;
  std::optional<std::size_t> output_limit_;
  std::optional<std::size_t> priority_;
  bool                       selection_eligible_{};
  std::string                selection_reason_;
  std::optional<std::string> registry_generation_;
  std::optional<std::string> registry_entry_version_;
  std::optional<std::string> discovery_provider_;
  std::optional<std::string> discovery_model_;
  std::optional<std::string> discovery_qualification_status_;
  std::optional<std::string> discovery_qualification_reason_;
  std::optional<std::string> route_generation_id_;
  std::optional<std::string> qualification_hash_;
  bool                       selected_in_console_{};
  std::optional<std::string> console_selection_mode_;
  std::optional<std::size_t> console_selection_revision_;
};

/** @brief Atomic catalog authority boundary returned with every query. */
struct model_catalog_snapshot_value {
  std::uint64_t              catalog_revision_{};
  std::string                catalog_source_;
  std::string                registry_generation_;
  std::optional<std::string> catalog_discovery_snapshot_id_;
  std::uint64_t              refresh_revision_{};
  std::string                refresh_outcome_;
  std::optional<std::string> refresh_discovery_snapshot_id_;
  std::optional<std::string> last_successful_discovery_snapshot_id_;
  std::string                readiness_state_;
  std::string                readiness_reason_;
  bool                       availability_stale_{};
};

/** @brief Bounded exact identity page plus its stable continuation boundary. */
struct model_catalog_page_value {
  std::vector<model_catalog_value> entries_;
  std::optional<std::string>       next_page_token_;
  model_catalog_snapshot_value     snapshot_;
};

/** @brief One redacted frozen-use provenance fact. */
struct model_catalog_frozen_use_value {
  std::string turn_id_;
  std::size_t selection_revision_{};
  std::string selection_mode_;
  std::string route_generation_id_;
  std::string registry_entry_id_;
  std::string registry_entry_version_;
  std::string registry_generation_;
  std::string discovery_snapshot_id_;
  std::string qualification_hash_;
};

/** @brief Exact catalog explanation with authorized historical provenance. */
struct model_catalog_explanation_value {
  model_catalog_value                         entry_;
  model_catalog_snapshot_value                snapshot_;
  std::vector<model_catalog_frozen_use_value> historical_frozen_uses_;
};

/** @brief Durable Auto or exact pinned console selection projection. */
struct console_model_selection_value {
  std::string                                      id_;
  std::string                                      console_session_id_;
  std::size_t                                      revision_{};
  std::string                                      mode_;
  std::optional<std::string>                       provider_;
  std::optional<std::string>                       model_;
  std::optional<std::string>                       selected_registry_entry_id_;
  std::chrono::sys_time<std::chrono::milliseconds> created_at_;
  bool                                             replayed_{};
};

/** @brief One durable model-catalog change returned by a catalog watch. */
struct model_catalog_revision_value {
  std::uint64_t                                    sequence_{};
  std::string                                      source_;
  std::string                                      registry_generation_;
  std::optional<std::string>                       discovery_snapshot_id_;
  std::optional<std::string>                       route_generation_id_;
  std::string                                      readiness_state_;
  std::string                                      reason_;
  std::chrono::sys_time<std::chrono::milliseconds> created_at_;
  bool                                             availability_stale_{};
};

/** @brief Domain parameters for a bounded catalog query. */
struct list_models_request {
  std::uint32_t              page_size_{};
  std::string                page_token_;
  std::optional<std::string> provider_;
  std::optional<std::string> state_;
};

/** @brief Domain parameters for exact catalog explanation. */
struct explain_model_request {
  std::string                provider_;
  std::string                model_;
  std::optional<std::string> console_session_id_;
  bool                       include_historical_frozen_uses_{};
  std::uint32_t              historical_frozen_use_limit_{};
};

/** @brief Domain parameters for revision-fenced selection. */
struct select_console_model_call {
  std::string                request_id_;
  std::string                console_session_id_;
  std::size_t                expected_revision_{};
  std::string                mode_;
  std::optional<std::string> provider_;
  std::optional<std::string> model_;
};

/** @brief Domain parameters for replaying and following catalog revisions. */
struct watch_models_request {
  std::uint64_t after_revision_{};
  bool          replay_only_{};
};

/** @brief Non-blocking consumer for one committed model catalog revision. */
using model_catalog_revision_sink = std::function<bool(const model_catalog_revision_value&)>;

/** @brief Non-blocking consumer for a cursor-stable stream keepalive. */
using stream_keepalive_sink = std::function<bool(std::uint64_t)>;

/** @brief Canonical identity supplied to the shared daemon model-refresh boundary. */
struct model_refresh_call {
  std::string principal_;
  std::string request_id_;
  std::string semantic_sha256_;
};

/** @brief Injected shared model-refresh operation and model-administration authorizer. */
using model_refresh_operation  = std::function<std::expected<model_refresh_value, console_error>(const model_refresh_call&)>;
using model_refresh_authorizer = std::function<bool(std::string_view)>;

/** @brief Run-control action selected by one daemon catalog command. */
enum class console_run_control_action { pause, resume, cancel };

/** @brief Canonical call supplied to the shared typed RunService boundary. */
struct console_run_control_call {
  console_run_control_action action_;                  /**< Requested pause, resume, or cancellation. */
  std::string                principal_;               /**< Transport-authenticated principal. */
  std::string                request_id_;              /**< Derived UUIDv7 idempotency identity. */
  std::string                console_session_id_;      /**< Selected authorizing console. */
  std::string                run_id_;                  /**< Authorized target run. */
  std::uint64_t              expected_event_sequence_; /**< Optimistic durable cursor. */
};

/** @brief Stable run-control projection returned to console result rendering. */
struct console_run_control_value {
  std::string   run_id_;                    /**< Controlled root run. */
  std::string   run_status_;                /**< Stable lowercase durable run status. */
  std::uint64_t event_sequence_{};          /**< Result projection event cursor. */
  std::string   intent_;                    /**< `pause`, `cancel`, or `none`. */
  std::uint64_t control_generation_{};      /**< Monotonic control generation. */
  std::uint64_t cancellation_generation_{}; /**< Authoritative cancellation fence. */
  bool          replayed_{};                /**< Whether the typed request replayed. */
  bool          achieved_state_{};          /**< Whether no new domain event was needed. */
  bool          quiesced_{};                /**< Whether the root is paused or terminal. */
};

/** @brief Injected adapter to the canonical typed daemon RunService boundary. */
using console_run_control_operation =
    std::function<std::expected<console_run_control_value, console_error>(const console_run_control_call&)>;

/** @brief Stable interaction status used by the Protobuf-free console boundary. */
enum class console_interaction_status { pending, answered, expired, cancelled };

/** @brief Authorized bounded interaction projection rendered by console clients. */
struct console_interaction_value {
  std::string                  id_;
  std::string                  run_id_;
  std::uint32_t                interaction_version_{};
  std::string                  type_;
  console_interaction_status   status_{};
  std::string                  prompt_;
  std::vector<std::string>     options_;
  std::optional<std::string>   response_;
  std::uint64_t                requested_event_sequence_{};
  std::optional<std::uint64_t> terminal_event_sequence_;
  std::int64_t                 requested_at_ms_{};
  std::optional<std::int64_t>  resolved_at_ms_;
  std::optional<std::int64_t>  expires_at_ms_;
};

/** @brief Canonical call supplied to the shared typed interaction-list boundary. */
struct console_interaction_list_call {
  std::string                principal_;
  std::string                console_session_id_;
  console_interaction_status status_{};
  std::uint32_t              page_size_{};
  std::string                page_token_;
};

/** @brief Authorized interaction page returned to console rendering. */
struct console_interaction_page {
  std::vector<console_interaction_value> interactions_;
  std::string                            next_page_token_;
};

/** @brief Canonical call supplied to the shared typed interaction-answer boundary. */
struct console_interaction_answer_call {
  std::string principal_;
  std::string request_id_;
  std::string console_session_id_;
  std::string interaction_id_;
  std::string answer_;
};

/** @brief Stable durable answer projection returned to console rendering. */
struct console_interaction_answer_value {
  console_interaction_value interaction_;
  std::uint64_t             run_event_sequence_{};
  bool                      run_released_{};
  bool                      replayed_{};
  bool                      achieved_state_{};
};

using console_interaction_list_operation =
    std::function<std::expected<console_interaction_page, console_error>(const console_interaction_list_call&)>;
using console_interaction_answer_operation =
    std::function<std::expected<console_interaction_answer_value, console_error>(const console_interaction_answer_call&)>;

/** @brief Domain request for replaying and optionally following a console. */
struct watch_console_request {
  std::string   console_session_id_;
  std::uint64_t after_sequence_{};
  bool          replay_only_{};
};

/** @brief Frozen bounds for one daemon-owned agent context compilation. */
struct agent_context_limits {
  std::size_t maximum_entries_{64};         /**< Maximum selected transcript entries. */
  std::size_t maximum_bytes_{256U * 1024U}; /**< Maximum canonical rendered bytes. */
  std::size_t maximum_tokens_{64U * 1024U}; /**< Maximum deterministic estimated tokens. */
};

/** @brief Durable-lineage request used to prepare one `agent.run` input. */
struct prepare_agent_run_context_request {
  std::string                console_session_id_; /**< Authorized owning console. */
  bool                       workflow_context_{}; /**< Whether activity-input, rather than transcript, is authoritative. */
  std::optional<std::string> turn_id_;            /**< Conversational turn for interactive context only. */
  std::string                activity_id_;        /**< Owning durable `agent.run` activity. */
  std::string                model_profile_;      /**< Frozen logical model profile. */
  agent_context_limits       limits_;             /**< Frozen selection ceilings. */
};

/** @brief One selected authority reference returned to an `agent.run` handler. */
struct agent_context_entry_value {
  std::string        entry_id_;       /**< Authoritative console entry identity. */
  std::uint64_t      sequence_{};     /**< Session-local transcript order. */
  console_entry_kind kind_;           /**< User or assistant source role. */
  std::string        content_sha256_; /**< Exact authoritative content digest. */
};

/** @brief Verified ephemeral context plus its immutable durable snapshot evidence. */
struct prepared_agent_run_context {
  std::string                            snapshot_id_;           /**< Durable context snapshot identity. */
  std::string                            snapshot_sha256_;       /**< Canonical compilation manifest digest. */
  std::string                            compiler_version_;      /**< Frozen prompt compiler behavior version. */
  std::string                            tokenizer_version_;     /**< Frozen deterministic token estimator version. */
  std::string                            rendered_context_json_; /**< Ephemeral canonical context containing transcript data. */
  std::vector<agent_context_entry_value> entries_;               /**< Ordered authority references without copied content. */
  std::size_t                            selected_bytes_{};      /**< Canonical rendered bytes. */
  std::size_t                            selected_tokens_{};     /**< Versioned deterministic estimate. */
  bool                                   truncated_{};           /**< Whether older eligible history was omitted. */
};

/** @brief Claimed durable response activity input. */
struct commit_console_response_activity_request {
  std::string activity_id_;       /**< Claimed `console.response.commit` identity. */
  std::string run_id_;            /**< Scheduling workflow run. */
  std::string agent_result_json_; /**< Exact completed `agent.run` result used as activity input. */
  std::string response_entry_id_; /**< Fresh entry identity used only if no response exists. */
};

/** @brief Exact durable success replayed by the response activity. */
struct committed_console_response_activity {
  std::string   turn_id_;             /**< Completed conversational turn. */
  std::string   console_session_id_;  /**< Owning console session. */
  std::string   run_id_;              /**< Authoritative workflow run. */
  std::string   response_entry_id_;   /**< Committed assistant entry. */
  std::uint64_t response_sequence_{}; /**< Publishable durable transcript cursor. */
  std::string   result_json_;         /**< Stable activity success JSON. */
};

/** @brief Non-blocking consumer for one committed console entry. */
using console_entry_sink = std::function<bool(const console_entry_value&)>;

/** @brief One configured vendor's startup version check, as Health reports it (decision 1158). */
struct provider_readiness_view {
  std::string                vendor_;        /**< Vendor name, e.g. `claude`. */
  bool                       available_{};   /**< Whether its CLI ran and reported an in-range version. */
  std::optional<std::string> version_;       /**< What `--version` reported, when it reported one. */
  std::string                version_range_; /**< The accepted range, as `[at_least, below)`. */
  std::string                diagnostic_;    /**< Why it is unavailable, naming the executable. */
};

/** @brief Shared, thread-safe holder for published provider verdicts, keeping the engine movable. */
struct provider_readiness_board {
  mutable std::mutex                   mutex_;     /**< Guards `providers_`. */
  std::vector<provider_readiness_view> providers_; /**< Last published verdicts. */
};

/**
 * @brief Daemon-private, Protobuf-free console lifecycle and query operations.
 *
 * Each invocation opens a short-lived SQLite handle so transport workers do
 * not share one connection. The authenticated principal is always supplied by
 * the adapter and is the sole ownership authority.
 */
class console_engine {
  struct notification_state;

public:
  using timestamp    = std::chrono::sys_time<std::chrono::milliseconds>;
  using clock_source = std::function<timestamp()>;

  static constexpr std::uint32_t default_page_size   = 50;
  static constexpr std::uint32_t maximum_page_size   = 100;
  static constexpr std::size_t   maximum_title_bytes = 256;
  static constexpr std::size_t   maximum_input_bytes = 64U * 1024U;
  static constexpr std::size_t   watch_page_size     = 128;
  static constexpr std::size_t   maximum_watchers    = 2;
  static constexpr std::size_t   maximum_entry_bytes = 128U * 1024U;

  explicit console_engine(std::filesystem::path database_path, clock_source clock = {});

  /**
   * @brief Publish each configured vendor's startup version check for Health (decision 1158).
   *
   * Called once by the runtime after it registers provider activities. Safe to
   * call from any thread; `provider_readiness` returns what was last published.
   */
  auto publish_provider_readiness(std::vector<provider_readiness_view> providers) -> void;

  /** @brief The last published provider verdicts; empty when no vendor is configured or advertised. */
  [[nodiscard]] auto provider_readiness() const -> std::vector<provider_readiness_view>;
  /**
   * @brief Construct console operations with an executable conversational prerequisite gate.
   * @param database_path Migrated SQLite database path opened per operation.
   * @param chat_gate Shared daemon-owned readiness probes; null selects a fail-closed empty gate.
   * @param clock Durable timestamp source.
   */
  explicit console_engine(std::filesystem::path database_path, std::shared_ptr<chat_prerequisite_gate> chat_gate,
                          clock_source clock = {});
  /** @brief Construct console operations with the daemon's shared model-refresh boundary. */
  explicit console_engine(std::filesystem::path database_path, std::shared_ptr<chat_prerequisite_gate> chat_gate,
                          model_refresh_operation refresh_models, model_refresh_authorizer authorize_model_admin,
                          clock_source clock = {}, console_run_control_operation control_run = {},
                          console_interaction_list_operation   list_interactions  = {},
                          console_interaction_answer_operation answer_interaction = {});
  /**
   * @brief Construct operations whose every scoped connection is minted by the injected factory.
   * @param database_factory Checked source for scoped SQLite connections.
   * @param chat_gate Shared daemon-owned readiness probes; null selects a fail-closed empty gate.
   * @param refresh_models Shared operation for refreshing the model catalog.
   * @param authorize_model_admin Authorization check for model-catalog refresh requests.
   * @param clock Durable timestamp source.
   * @param control_run Adapter for durable workflow control requests.
   * @param list_interactions Adapter for listing pending interactions.
   * @param answer_interaction Adapter for answering a pending interaction.
   */
  explicit console_engine(database_factory_handle database_factory, std::shared_ptr<chat_prerequisite_gate> chat_gate,
                          model_refresh_operation refresh_models, model_refresh_authorizer authorize_model_admin,
                          clock_source clock = {}, console_run_control_operation control_run = {},
                          console_interaction_list_operation   list_interactions  = {},
                          console_interaction_answer_operation answer_interaction = {}, std::string policy_snapshot = {},
                          std::string budget_snapshot = {});
  ~console_engine();

  auto create(const console_principal& principal, const create_console_request& request)
      -> std::expected<console_session_value, console_error>;
  [[nodiscard]] auto get(const console_principal& principal, const get_console_request& request) const
      -> std::expected<console_session_value, console_error>;
  [[nodiscard]] auto list(const console_principal& principal, const list_consoles_request& request) const
      -> std::expected<console_session_page, console_error>;
  auto close(const console_principal& principal, const close_console_request& request)
      -> std::expected<console_session_value, console_error>;
  auto submit(const console_principal& principal, const submit_console_request& request)
      -> std::expected<submit_console_result, console_error>;
  /** @brief Authorize and invoke the shared daemon model-refresh boundary. */
  auto refresh_models(const console_principal& principal, std::string_view request_id, std::string_view semantic_sha256)
      -> std::expected<model_refresh_value, console_error>;
  [[nodiscard]] auto list_models(const console_principal& principal, const list_models_request& request) const
      -> std::expected<model_catalog_page_value, console_error>;
  [[nodiscard]] auto explain_model(const console_principal& principal, const explain_model_request& request) const
      -> std::expected<model_catalog_explanation_value, console_error>;
  [[nodiscard]] auto current_model_selection(const console_principal& principal, std::string_view console_session_id) const
      -> std::expected<console_model_selection_value, console_error>;
  auto select_model(const console_principal& principal, const select_console_model_call& request)
      -> std::expected<console_model_selection_value, console_error>;
  /**
   * @brief Follow committed catalog revisions and cursor-stable idle keepalives.
   * @param principal Authorized console identity.
   * @param request Durable revision cursor and replay policy.
   * @param sink Consumer for committed catalog revisions.
   * @param stop Cooperative cancellation token.
   * @param keepalive Optional consumer for non-advancing keepalive cursors.
   * @return Success at the requested replay or cancellation boundary; otherwise a typed console error.
   */
  [[nodiscard]] auto watch_models(const console_principal& principal, const watch_models_request& request,
                                  const model_catalog_revision_sink& sink, std::stop_token stop,
                                  const stream_keepalive_sink& keepalive = {}) const -> std::expected<void, console_error>;
  /**
   * @brief Publish an in-process wake-up hint for a committed catalog revision.
   *
   * The daemon composition root routes the model-refresh worker's post-commit
   * catalog-revision hook here, so a live @ref watch_models follower wakes on the
   * committing thread instead of waiting out its bounded durable re-read. The
   * hint is a lossy, best-effort wake, not an authoritative delivery: followers
   * always re-read the durable catalog, so a dropped or coalesced hint costs at
   * most one recheck interval of latency and never loses or reorders a revision.
   * The catalog's single writer is the refresh worker, so this is the process's
   * one publisher of the shared catalog-revision sequence.
   *
   * @param sequence Committed durable catalog-revision sequence.
   */
  auto publish_catalog_revision(std::uint64_t sequence) -> void;
  auto reconcile() -> std::expected<void, console_error>;
  /** @brief Execute and return every conversational prerequisite probe. */
  [[nodiscard]] auto chat_readiness() const -> chat_readiness_report;
  /** @brief Project the command catalog against this engine's executable capabilities. */
  [[nodiscard]] auto effective_command_catalog() const -> command_catalog;
  /**
   * @brief Memoized readiness facts that back the pre-dispatch capability gate.
   *
   * Captures exactly the evidence `console_service::advertised_capability`
   * consults so the gate can resolve any capability key from this projection
   * instead of re-running the underlying `list_models`, command-catalog, and
   * chat probes — each of which opens a fresh SQLite connection — on every
   * gated call.
   */
  struct capability_readiness {
    bool            models_catalog_ready_{}; /**< Whether the model catalog is queryable. */
    bool            chat_ready_{};           /**< Whether the conversational submission path is executable. */
    command_catalog command_catalog_;        /**< Projected command availability and catalog version. */
  };

  /** @brief Bounded lifetime of one memoized capability-gate projection. */
  static constexpr std::chrono::milliseconds capability_readiness_ttl{250};

  /**
   * @brief Return the capability-gate readiness projection, recomputed at most once per @ref capability_readiness_ttl.
   * @return Immutable snapshot shared safely across concurrent gate probes.
   * @note The TTL bounds staleness in both directions: a since-revoked capability
   *       stops being advertised, and a newly ready one begins being advertised,
   *       within one TTL rather than persisting indefinitely. The per-run
   *       authorization that actually protects run data (console lineage) is
   *       evaluated separately and is never served from this cache.
   */
  [[nodiscard]] auto advertised_capability_readiness() const -> std::shared_ptr<const capability_readiness>;
  /**
   * @brief Prepare or replay the durable prompt-context input for one `agent.run` activity.
   * @param principal Authenticated invocation principal.
   * @param request Authorized turn/activity lineage, model profile, and frozen limits.
   * @return Verified ephemeral context and immutable snapshot evidence.
   */
  auto prepare_agent_run_context(const console_principal& principal, const prepare_agent_run_context_request& request)
      -> std::expected<prepared_agent_run_context, console_error>;
  /**
   * @brief Validate and atomically commit a completed agent result as one assistant response.
   * @param request Claimed response activity and exact durable upstream result.
   * @return Exact success, including replay after worker loss or restart.
   */
  auto commit_console_response_activity(const commit_console_response_activity_request& request)
      -> std::expected<committed_console_response_activity, console_error>;
  /** @brief Execute the durable prompt-compilation readiness probe. @return Success only when the schema seam is queryable. */
  [[nodiscard]] auto prompt_compilation_ready() const -> std::expected<void, console_error>;
  /**
   * @brief Follow committed console entries and cursor-stable idle keepalives.
   * @param principal Authorized console identity.
   * @param request Durable entry cursor and replay policy.
   * @param sink Consumer for committed console entries.
   * @param stop Cooperative cancellation token.
   * @param keepalive Optional consumer for non-advancing keepalive cursors.
   * @return Success at the requested replay or cancellation boundary; otherwise a typed console error.
   */
  [[nodiscard]] auto watch(const console_principal& principal, const watch_console_request& request,
                           const console_entry_sink& sink, std::stop_token stop,
                           const stream_keepalive_sink& keepalive = {}) const -> std::expected<void, console_error>;

private:
  database_factory_handle                   _database_factory;
  std::string                               _policy_snapshot;
  std::string                               _budget_snapshot;
  clock_source                              _clock;
  std::shared_ptr<chat_prerequisite_gate>   _chat_gate;
  std::shared_ptr<provider_readiness_board> _provider_readiness = std::make_shared<provider_readiness_board>();
  model_refresh_operation                   _refresh_models;
  model_refresh_authorizer                  _authorize_model_admin;
  console_run_control_operation             _control_run;
  console_interaction_list_operation        _list_interactions;
  console_interaction_answer_operation      _answer_interaction;
  std::unique_ptr<notification_state>       _notifications;
  mutable std::atomic_size_t                _active_watchers{};
  // Short-TTL memoization of the capability-gate readiness projection. The gate
  // runs on both the serialized writer executor and the concurrent blocking
  // executor, so the cache is guarded by its own mutex and the recompute is done
  // under the lock to collapse a concurrent cold-miss stampede into one probe.
  mutable std::mutex                                  _capability_cache_mutex;
  mutable std::shared_ptr<const capability_readiness> _capability_cache;
  mutable std::chrono::steady_clock::time_point       _capability_cache_expiry{};
};

} // namespace centurion::service
