/**
 * @file
 * @brief Defines the transport-neutral console controller and view projections.
 *
 * REPL and TUI code issue commands through this module and observe reduced session, run, interaction, workspace, and
 * model state without depending on the loopback wire framing.
 * @see centurion.cli.repl
 * @see centurion.cli.tui_state
 */
module;

#include "console_ingress.hpp"

export module centurion.cli.console_controller;

import std;

namespace centurion::cli {

/** @brief Observable connection lifecycle of the interactive console client. */
export enum class console_connection_state { disconnected, connecting, connected, stopped };

/** @brief One renderer-neutral linked workflow projection. */
export struct console_run_view {
  std::string run_id_;       /**< Durable workflow-run identifier. */
  std::string relationship_; /**< Daemon-defined console/run relationship. */
};

/** @brief One daemon-supplied linked-run status suitable for renderer output. */
export struct console_run_status_view {
  std::string   run_id_;       /**< Durable workflow-run identifier. */
  std::string   status_;       /**< Stable Protobuf run-status name. */
  std::uint64_t sequence_{};   /**< Durable event cursor associated with this observation. */
  bool          actionable_{}; /**< Whether the daemon status is waiting for operator input. */
  bool          terminal_{};   /**< Whether the daemon status is terminal. */
};

/** @brief Daemon-authorized instruction to follow a linked run from an explicit durable cursor. */
export struct console_follow_directive_view {
  std::string   console_session_id_; /**< Selected console proving run visibility. */
  std::string   run_id_;             /**< Authorized linked run. */
  std::uint64_t after_sequence_{};   /**< Exclusive event cursor requested by the operator. */
  std::uint64_t current_sequence_{}; /**< Durable head at authorization time. */
};

/** @brief Renderer-neutral durable console-session projection. */
export struct console_session_view {
  std::string                id_;                    /**< Durable console identifier. */
  std::optional<std::string> title_;                 /**< Operator-visible title, when present. */
  std::string                status_;                /**< Stable Protobuf lifecycle name. */
  std::uint64_t              last_entry_sequence_{}; /**< Latest daemon-reported committed sequence. */
};

/** @brief Safe daemon workspace projection rendered without canonical paths. */
export struct console_workspace_view {
  std::string                id_;                /**< Stable daemon workspace identity. */
  std::uint64_t              revision_{};        /**< Current daemon-owned revision. */
  std::optional<std::string> display_name_;      /**< Safe operator label, when present. */
  std::string                status_;            /**< Stable workspace lifecycle name. */
  std::string                registration_mode_; /**< Stable registration authority name. */
  std::string                mount_mode_;        /**< Process visibility only, never tool authority. */
};

/** @brief One exact bounded daemon model row for CLI presentation. */
export struct console_model_catalog_view {
  std::string provider_;             /**< Case-sensitive provider identity. */
  std::string model_;                /**< Case-sensitive model identity. */
  std::string state_;                /**< Stable daemon catalog state. */
  std::string reason_;               /**< Stable redacted selection explanation. */
  bool        selection_eligible_{}; /**< Whether an exact pin may be requested. */
};

/** @brief One snapshot-bound page returned by the daemon model catalog. */
export struct console_model_catalog_page_view {
  std::string                             page_token_;            /**< Token used for this page. */
  std::string                             next_page_token_;       /**< Next opaque token, or empty at completion. */
  std::vector<console_model_catalog_view> models_;                /**< At most 100 exact daemon rows. */
  std::string                             snapshot_key_;          /**< Opaque authority boundary shared by every page. */
  std::uint64_t                           catalog_revision_{};    /**< Durable catalog cursor represented. */
  std::string                             availability_evidence_; /**< Stable current, stale, or none evidence. */
};

/** @brief Current durable console model selection returned by the daemon. */
export struct console_model_selection_view {
  std::uint64_t              revision_{}; /**< Positive console-local selection revision. */
  std::string                mode_;       /**< Stable auto or pinned mode. */
  std::optional<std::string> provider_;   /**< Exact pin provider, absent for auto. */
  std::optional<std::string> model_;      /**< Exact pin model, absent for auto. */
};

/** @brief One renderer-neutral command argument supplied by the daemon catalog. */
export struct console_command_argument_view {
  std::string              name_;       /**< Daemon-defined argument name. */
  bool                     required_{}; /**< Whether the argument is required. */
  bool                     repeated_{}; /**< Whether the final argument consumes remaining tokens. */
  std::vector<std::string> candidates_; /**< Fixed daemon-defined completion candidates. */
};

/** @brief Renderer-neutral daemon command help and completion metadata. */
export struct console_command_view {
  std::string                                key_;                 /**< Stable daemon command key. */
  std::vector<std::string>                   path_;                /**< Ordered command path components. */
  std::string                                summary_;             /**< Renderer-neutral help summary. */
  std::string                                usage_;               /**< Canonical daemon-supplied usage. */
  bool                                       mutating_{};          /**< Whether execution may change durable state. */
  bool                                       available_{};         /**< Whether this daemon can execute the command. */
  std::optional<std::string>                 required_capability_; /**< Missing capability when unavailable. */
  std::vector<console_command_argument_view> arguments_;           /**< Ordered argument/completion metadata. */
};

/** @brief One renderer-neutral committed transcript item. */
export struct console_entry_view {
  std::string                                  id_;                        /**< Durable entry identifier. */
  std::uint64_t                                sequence_{};                /**< Session-local committed sequence. */
  std::string                                  kind_;                      /**< Stable Protobuf entry-kind name. */
  std::string                                  content_json_;              /**< Canonical structured content. */
  std::optional<std::string>                   turn_status_;               /**< Durable turn projection, when attached. */
  std::vector<console_run_view>                run_links_;                 /**< Workflow runs attached by this entry. */
  std::optional<std::string>                   text_;                      /**< Normalized human text, when present. */
  std::optional<std::string>                   status_;                    /**< Structured command status, when present. */
  std::optional<std::string>                   summary_;                   /**< Structured result or notice summary. */
  std::optional<std::string>                   run_id_;                    /**< Structured result run identity. */
  std::optional<console_follow_directive_view> follow_directive_;          /**< Authorized follow activation, when present. */
  bool                                         shows_command_catalog_{};   /**< Result requests catalog help rendering. */
  std::optional<std::size_t>                   pending_interaction_count_; /**< Structured pending count, when present. */
  std::vector<std::string>                     pending_interaction_ids_;   /**< Durable pending interaction identifiers. */
  bool                       replaces_pending_interactions_{}; /**< Whether this entry is an authoritative pending snapshot. */
  std::optional<std::string> resolved_interaction_id_;         /**< Interaction removed by a durable answer. */
  std::vector<std::pair<std::string, std::string>> structured_fields_; /**< Flattened structured result fields. */
  std::vector<std::string> terminal_interaction_ids_; /**< Interactions removed by terminal durable projections. */
};

/**
 * @brief Exactly what the connected daemon advertises for the REPL's workspace service controls.
 *
 * The `/workspace` entries are client-owned rather than catalog commands, so they carry no daemon-computed
 * `console_command_view::available_` flag and must be gated from the daemon's health projection instead. Both axes
 * default to unadvertised: a daemon that publishes nothing is never rendered as offering the affordance.
 */
export struct console_workspace_controls_view {
  bool negotiated_{};       /**< A daemon health projection was read for the current connection. */
  bool list_available_{};   /**< Serving daemon advertising `centurion.workspace.registry` at version one or later. */
  bool select_available_{}; /**< Serving daemon advertising `centurion.workspace.selection` at version one or later. */
};

/** @brief Deterministic durable state shared by interactive renderers. */
export struct console_view_state {
  console_connection_state        connection_{console_connection_state::disconnected}; /**< Local connection state. */
  std::optional<std::string>      session_id_;                           /**< Selected durable console identifier. */
  std::optional<std::string>      title_;                                /**< Selected session title, when present. */
  std::string                     session_status_;                       /**< Selected session lifecycle name. */
  std::uint64_t                   cursor_{};                             /**< Last entry successfully reduced. */
  std::uint64_t                   session_last_entry_sequence_{};        /**< Latest committed sequence reported or reduced. */
  std::vector<console_entry_view> transcript_;                           /**< Ordered de-duplicated durable transcript. */
  std::vector<console_run_view>   linked_runs_;                          /**< De-duplicated linked-run projection. */
  std::vector<console_follow_directive_view> follow_directives_;         /**< Ordered durable follow activations. */
  std::optional<std::string>                 active_turn_status_;        /**< Non-terminal turn status, when active. */
  std::optional<std::string>                 last_error_;                /**< Latest transport or reducer diagnostic. */
  std::uint32_t                              command_catalog_version_{}; /**< Daemon command-catalog compatibility version. */
  std::vector<console_command_view>          commands_;                  /**< Authoritative daemon help/completion metadata. */
  std::vector<console_session_view>          sessions_;   /**< Latest explicitly requested authorized session list. */
  std::vector<console_workspace_view>        workspaces_; /**< Latest explicitly requested safe workspace list. */
  std::vector<std::string> model_identities_;             /**< Exact daemon-projected identities for non-mutating completion. */
  std::vector<std::string>
      selectable_model_identities_; /**< Exact daemon-projected identities eligible for selection completion. */
  std::optional<console_workspace_view> selected_workspace_; /**< Last successful selection for this selected console. */
  console_workspace_controls_view       workspace_controls_; /**< Advertised availability of the `/workspace` controls. */
};

/** @brief Bounded reconnect timing used after a lost console watch. */
export struct console_reconnect_policy {
  std::size_t               maximum_attempts_{5}; /**< Reconnect attempts after the initial watch. */
  std::chrono::milliseconds initial_delay_{100};  /**< Delay before the first reconnect. */
  std::chrono::milliseconds maximum_delay_{2000}; /**< Upper bound for exponential delay. */
};

/** @brief Exact unresolved console-input mutation retained across ambiguous transport failure. */
export struct console_pending_mutation_view {
  std::string request_id_; /**< UUIDv7 idempotency key reused until an authoritative outcome is observed. */
  std::string session_id_; /**< Session selected when the mutation was created. */
  std::string input_;      /**< Opaque input bytes covered by the idempotency key. */
};

/**
 * @brief Return the capped exponential delay for a zero-based reconnect attempt.
 * @param policy Reconnect bounds.
 * @param attempt Zero-based attempt number.
 * @return Delay capped at `maximum_delay_` without integer overflow.
 */
export auto console_reconnect_delay(const console_reconnect_policy& policy, std::size_t attempt) -> std::chrono::milliseconds;

/**
 * @brief Complete partial input exclusively from one daemon command catalog.
 * @param commands Authoritative renderer-neutral command metadata.
 * @param input Partial terminal input.
 * @return Sorted canonical usages or fixed argument candidates.
 */
export auto console_completions(std::span<const console_command_view> commands, std::string_view input)
    -> std::vector<std::string>;

/**
 * @brief Complete CLI workspace-service controls the connected daemon advertises.
 *
 * Each axis of @p controls gates its own usage independently, and an
 * unadvertised axis is omitted rather than offered-and-marked: a completion has
 * no "unavailable" idiom the way the REPL catalog does, so the only honest
 * narrowing is to withhold the candidate. The parameter defaults to a
 * value-initialised projection, whose axes are all `false`, so a caller that has
 * negotiated nothing completes nothing.
 *
 * @param input Partial input.
 * @param controls Negotiated workspace-control projection for the connection.
 * @return Matching canonical usages for the advertised axes only.
 */
export auto workspace_control_completions(std::string_view input, const console_workspace_controls_view& controls = {})
    -> std::vector<std::string>;

/** @brief CLI-private protocol controller shared by the REPL and TUI renderers. */
export class console_controller {
  std::optional<std::filesystem::path>         _config_directory;
  std::optional<tcp_endpoint>                  _endpoint;
  console_view_state                           _state;
  std::function<std::string()>                 _next_request_id;
  std::optional<console_pending_mutation_view> _pending_mutation;

  auto require_endpoint() -> std::expected<std::reference_wrapper<const tcp_endpoint>, ingress_error>;
  auto apply_session(const console_session_record& session, bool selecting) -> std::expected<void, ingress_error>;
  auto refresh_model_completions() -> void;
  auto refresh_workspace_controls() -> void;
  auto apply_record(const console_entry_record& entry) -> std::expected<void, ingress_error>;
  auto commit_entry(console_entry_view entry) -> std::expected<void, ingress_error>;

public:
  /**
   * @brief Construct a controller using standard endpoint/auth discovery.
   * @param config_directory Optional configuration-directory override.
   */
  explicit console_controller(std::optional<std::filesystem::path> config_directory = std::nullopt);

  /**
   * @brief Construct with an injectable request-id source for deterministic tests.
   * @param config_directory Optional configuration-directory override.
   * @param next_request_id Callable producing a fresh UUIDv7 for each mutation.
   */
  console_controller(std::optional<std::filesystem::path> config_directory, std::function<std::string()> next_request_id);

  /** @brief Return the current renderer-neutral state. @return Stable state reference until the next mutation. */
  [[nodiscard]] auto state() const noexcept -> const console_view_state&;

  /**
   * @brief Return the exact unresolved input mutation, when transport outcome is ambiguous.
   * @return Pending mutation retained until the daemon returns its authoritative outcome.
   */
  [[nodiscard]] auto pending_mutation() const noexcept -> const std::optional<console_pending_mutation_view>&;

  /** @brief Resolve endpoint and bearer authentication material. @return Success or classified discovery failure. */
  auto connect() -> std::expected<void, ingress_error>;

  /**
   * @brief Create and select a durable console session.
   * @param title Optional operator-visible title.
   * @return Success or daemon/transport failure.
   */
  auto create_session(std::optional<std::string> title = std::nullopt) -> std::expected<void, ingress_error>;

  /**
   * @brief List authorized durable sessions through the daemon service.
   * @param include_closed Whether terminal sessions are included.
   * @return Session projections or daemon/transport failure.
   */
  auto list_sessions(bool include_closed = false) -> std::expected<std::vector<console_session_view>, ingress_error>;

  /**
   * @brief Report what the connected daemon advertises for the client-owned `/workspace` controls.
   *
   * The health projection is read at most once per connection and cached, so renderers consume controller state
   * rather than performing transport work. An unreachable or unreadable projection leaves both axes unadvertised.
   * @return Advertised availability of the workspace list and select controls.
   */
  auto workspace_controls() -> console_workspace_controls_view;

  /** @brief List safe authorized workspaces through the daemon. @return Safe projections or a classified failure. */
  auto list_workspaces() -> std::expected<std::vector<console_workspace_view>, ingress_error>;

  /**
   * @brief Explicitly bind the selected console to one daemon workspace revision.
   * @param workspace_id Stable daemon workspace identity.
   * @param expected_revision Revision shown by a prior daemon projection.
   * @return Success or a classified daemon failure.
   */
  auto select_workspace(std::string_view workspace_id, std::uint64_t expected_revision) -> std::expected<void, ingress_error>;

  /**
   * @brief Read one bounded snapshot-bound model catalog page.
   * @param page_token Opaque token returned by the immediately preceding page, or empty for the first page.
   * @return Exact daemon rows and shared authority boundary, or a classified transport failure.
   */
  auto model_catalog_page(std::string page_token = {}) -> std::expected<console_model_catalog_page_view, ingress_error>;

  /** @brief Read the selected console's latest durable model choice. @return Daemon selection or classified failure. */
  auto current_model_selection() -> std::expected<console_model_selection_view, ingress_error>;

  /**
   * @brief Append a revision-fenced Auto or exact pinned model choice for the selected console.
   * @param expected_revision Latest daemon revision observed by the caller.
   * @param provider Exact pin provider, or absent for Auto.
   * @param model Exact pin model, or absent for Auto.
   * @return Committed daemon revision or classified conflict/transport failure.
   */
  auto select_model(std::uint64_t expected_revision, std::optional<std::string> provider = std::nullopt,
                    std::optional<std::string> model = std::nullopt)
      -> std::expected<console_model_selection_view, ingress_error>;

  /** @brief Execute the daemon-owned authenticated model refresh. @return Its committed catalog revision or failure. */
  auto refresh_models() -> std::expected<std::uint64_t, ingress_error>;

  /**
   * @brief Replay and follow durable model catalog revisions from one exclusive cursor.
   * @param after_revision Last durable revision already reduced.
   * @param replay_only Whether to stop after replay reaches the durable head.
   * @param stop Cancellation token owned by the caller.
   * @param observer Called for each strictly next committed revision.
   * @return Success on local stop/end, or classified replay/transport failure.
   */
  auto watch_models(std::uint64_t after_revision, bool replay_only, std::stop_token stop,
                    const std::function<void(std::uint64_t)>& observer) -> std::expected<void, ingress_error>;

  /**
   * @brief Select an authorized persisted session and reset cross-session state.
   * @param session_id Durable console identifier.
   * @return Success or daemon/transport failure.
   */
  auto select_session(std::string_view session_id) -> std::expected<void, ingress_error>;

  /**
   * @brief Select one daemon-authorized linked run without replaying the console transcript.
   * @param session_id Durable console proving run visibility.
   * @param run_id Durable linked-run identifier.
   * @return Success or daemon/transport/authorization failure.
   */
  auto select_linked_run(std::string_view session_id, std::string_view run_id) -> std::expected<void, ingress_error>;

  /** @brief Close the selected session without cancelling linked work. @return Success or daemon/transport failure. */
  auto close_session() -> std::expected<void, ingress_error>;

  /**
   * @brief Submit opaque terminal input for daemon-side classification and reduction.
   * @param input Unclassified UTF-8 input.
   * @return Success or daemon/transport/reducer failure.
   */
  auto submit(std::string_view input) -> std::expected<void, ingress_error>;

  /**
   * @brief Replay and follow committed entries after the last reduced cursor.
   * @param stop Cancellation token owned by the renderer scope.
   * @param observer Called synchronously after each newly reduced committed entry.
   * @return Success on clean stop/end, otherwise a classified failure.
   */
  auto watch_once(std::stop_token stop = {}, const std::function<void(const console_entry_view&)>& observer = {})
      -> std::expected<void, ingress_error>;

  /**
   * @brief Reconnect a lost watch with bounded exponential backoff.
   * @param policy Attempt and delay bounds.
   * @param stop Cancellation token owned by the renderer scope.
   * @param observer Called synchronously after each newly reduced committed entry.
   * @return Success on cancellation/clean end, or the final classified failure.
   */
  auto follow(const console_reconnect_policy& policy = {}, std::stop_token stop = {},
              const std::function<void(const console_entry_view&)>& observer = {}) -> std::expected<void, ingress_error>;

  /**
   * @brief Replay and follow daemon status for a run linked to the selected console.
   * @param run_id Durable linked-run identifier.
   * @param policy Bounded reconnect timing.
   * @param stop Cancellation token owned by the renderer scope.
   * @param observer Called once for each distinct daemon-supplied status.
   * @return Success on local stop or terminal status, otherwise a classified failure.
   */
  auto follow_linked_run(std::string_view run_id, const console_reconnect_policy& policy, std::stop_token stop,
                         const std::function<void(const console_run_status_view&)>& observer)
      -> std::expected<void, ingress_error>;

  /**
   * @brief Validate and follow a linked run from an explicit exclusive event cursor.
   * @param run_id Durable linked-run identifier.
   * @param after_sequence Exclusive durable event cursor authorized by the daemon.
   * @param policy Bounded reconnect timing.
   * @param stop Cancellation token owned by the renderer scope.
   * @param observer Called once for each distinct event-derived daemon status.
   * @return Success on local stop or terminal status, otherwise a classified failure.
   */
  auto follow_linked_run(std::string_view run_id, std::uint64_t after_sequence, const console_reconnect_policy& policy,
                         std::stop_token stop, const std::function<void(const console_run_status_view&)>& observer)
      -> std::expected<void, ingress_error>;

  /**
   * @brief Reduce one committed entry without transport I/O.
   * @param session_id Entry's owning session.
   * @param sequence Durable session-local sequence.
   * @param id Durable entry identifier.
   * @param kind Stable entry-kind name.
   * @param content_json Canonical structured content.
   * @return Success, duplicate no-op, or deterministic cross-session/gap failure.
   */
  auto reduce_committed_entry(std::string_view session_id, std::uint64_t sequence, std::string_view id, std::string_view kind,
                              std::string_view content_json) -> std::expected<void, ingress_error>;

  /**
   * @brief Complete a partial command exclusively from daemon catalog metadata.
   * @param input Partial terminal input.
   * @return Sorted canonical command usages or fixed argument candidates.
   */
  [[nodiscard]] auto completions(std::string_view input) -> std::vector<std::string>;

  /** @brief Stop the local controller without changing daemon work. */
  auto stop() noexcept -> void;
};

} // namespace centurion::cli
