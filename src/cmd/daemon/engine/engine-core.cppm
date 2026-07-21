export module centurion.daemon:core;

import :error;

import centurion.daemon.model;
import centurion.store;

import std;

namespace centurion::daemon {

/** @brief Runtime mode owned by one daemon engine lifecycle. */
export enum class engine_mode {
  continuous,   /**< Run supervisors until shutdown is requested. */
  once,         /**< Drain currently claimable workflow and activity work. */
  migrate_only, /**< Initialize the durable store without constructing workers. */
};

/** @brief Internal model-child fault disposition forwarded by embedded daemon tests. */
export enum class engine_model_child_fault {
  none,       /**< Execute the model child normally. */
  rejected,   /**< Reject the child before executor admission. */
  exception,  /**< Complete the admitted child with an observed exception. */
  no_outcome, /**< Complete the admitted child without publishing an outcome. */
};

/** @brief Daemon-private configuration consumed by the engine composition root. */
export struct engine_configuration {
  std::filesystem::path                database_path_;                 /**< SQLite database path. */
  std::filesystem::path                migrations_path_;               /**< SQL migration directory. */
  engine_mode                          mode_{engine_mode::continuous}; /**< Engine lifecycle mode. */
  std::size_t                          max_activity_concurrency_{4};   /**< Logical activity admission bound. */
  std::size_t                          max_workflow_concurrency_{1};   /**< Workflow evaluation admission bound. */
  std::chrono::milliseconds            poll_interval_{250};            /**< Durable supervisor polling interval. */
  bool                                 start_run_{false};              /**< Start the builtin workflow during initialization. */
  std::string                          start_input_json_{"{}"};        /**< Input for the optional builtin workflow run. */
  std::optional<std::string>           start_request_id_;              /**< Optional UUIDv7 idempotency key. */
  bool                                 enable_listener_{false};        /**< Start the daemon TCP service adapter. */
  std::optional<std::uint16_t>         listener_port_;                 /**< Explicit listener port override. */
  std::optional<std::filesystem::path> config_directory_override_;     /**< Configuration directory override. */
  std::optional<std::string>           listener_token_;                /**< Explicit listener bearer token. */
  std::optional<std::string>           model_base_url_;                /**< Optional CLIProxyAPI base URL. */
  std::vector<std::string>             trusted_http_hostnames_;        /**< DNS names allowed by the model transport. */
  std::optional<std::string>           model_api_key_;                 /**< Optional CLIProxyAPI bearer credential. */
  engine_model_child_fault             model_child_fault_{engine_model_child_fault::none}; /**< Deterministic recovery fault. */
  model_http_fetch                     model_http_fetch_{};     /**< Optional effect-aware scripted HTTP seam. */
  tool_turn_fault_hook                 tool_turn_fault_hook_{}; /**< Optional synchronous test-only transaction-boundary hook. */
  agent_turn_clock                     agent_turn_clock_{};     /**< Optional deterministic monotonic turn-budget clock. */
  store::workspace_read_tool_limits workspace_read_tool_limits_{}; /**< Startup-configured tool ceilings frozen at admission. */
  // Supervisor-terminal wake hook (task condvar-shutdown-wake, tech-spec 524
  // §1); see `centurion::daemon::configuration::on_supervisor_terminal_` for
  // the full contract. Forwarded verbatim by `to_engine_configuration`.
  std::function<void()>
      on_supervisor_terminal_{}; /**< Optional wake hook for a supervisor's terminal outcome; unset is a no-op. */
  // Phase-observation hook (task phase-ordering-test, tech-spec 524 §2); see
  // `centurion::daemon::configuration::on_phase_enter_` for the full contract.
  // Forwarded verbatim by `to_engine_configuration`.
  std::function<void(std::string_view phase)>
      on_phase_enter_{}; /**< Optional test-only phase-entry observer; unset is a no-op. */
};

/** @brief A single agent session tracked by the daemon engine. */
export class session {
  std::string _id;

public:
  /** @brief Construct an empty session with no id. */
  session() = default;

  /**
   * @brief Construct a session with the given id.
   * @param id Unique identifier for the session.
   */
  explicit session(std::string id) : _id(std::move(id)) {
  }

  /**
   * @brief Return the session's unique identifier.
   * @return A view of the id, valid for the session's lifetime.
   */
  [[nodiscard]] auto id() const -> std::string_view {
    return _id;
  }
};

/** @brief Daemon-private composition root for durable workflow execution. */
export class engine {
  class state;
  std::unique_ptr<state> _state;

public:
  /**
   * @brief Construct an engine for the supplied daemon runtime policy.
   * @param configuration Store, worker, supervisor, and transport policy.
   */
  explicit engine(engine_configuration configuration);

  /** @brief Destroy the engine after requesting an orderly shutdown. */
  ~engine();

  engine(const engine&)                    = delete;
  auto operator=(const engine&) -> engine& = delete;
  engine(engine&&)                         = delete;
  auto operator=(engine&&) -> engine&      = delete;

  /**
   * @brief Construct and start the configured durable runtime.
   * @return Success, or an initialization error.
   * @post On failure, all runtime state acquired by the attempt has been stopped and released.
   */
  auto initialize() -> std::expected<void, error>;

  /**
   * @brief Report whether continuous supervisors are still active.
   * @return `true` while neither supervisor has produced a terminal outcome.
   */
  [[nodiscard]] auto running() const -> bool;

  /**
   * @brief Stop admission, drain owned work, and release runtime state.
   * @return Success, or a shutdown error from an owned supervisor.
   * @post All owned runtime state is released, including when a supervisor reports an error.
   */
  auto shutdown() -> std::expected<void, error>;

private:
  // Ordered initialization phases (tech-spec 524 §2). `initialize()` runs them in
  // declaration order over `engine::state`; each acquires the state the next
  // depends on, and a failing phase unwinds through `shutdown()` in
  // reverse-construction order. migrate_only stops after `build_repositories`;
  // once drains via `drain_once` after `register_activities`.

  /**
   * @brief Open the durable store and apply pending migrations.
   * @param runtime Engine composition state that receives the opened database.
   * @return Success, or an invalid-configuration or store error.
   */
  auto open_store(state& runtime) -> std::expected<void, error>;

  /**
   * @brief Seed and reconcile the trusted model registry and the compiled tool registry.
   * @param runtime Engine composition state holding the opened database.
   * @return Success, or a store reconciliation error.
   */
  auto seed_registries(state& runtime) -> std::expected<void, error>;

  /**
   * @brief Build the notifier, console engine, and durable repositories, and ensure builtin workflow definitions.
   * @param runtime Engine composition state receiving the repositories and console engine.
   * @return Success, or a store or configuration error.
   */
  auto build_repositories(state& runtime) -> std::expected<void, error>;

  /**
   * @brief Start the optional embedded run, recover workflows, and reconcile console projections before supervision.
   * @param runtime Engine composition state holding the repositories and console engine.
   * @return Success, or an execution or recovery error.
   */
  auto recover_and_reconcile(state& runtime) -> std::expected<void, error>;

  /**
   * @brief Register evaluators, activities, prerequisite probes, and workers, and perform the startup model refresh.
   * @param runtime Engine composition state receiving the registries, executors, and workers.
   * @return Success, or a registration or execution error.
   */
  auto register_activities(state& runtime) -> std::expected<void, error>;

  /**
   * @brief Drain currently claimable workflow and activity work in a single pass and return.
   * @param runtime Engine composition state holding the workers and executor.
   * @return Success, or a recovery or execution error.
   */
  auto drain_once(state& runtime) -> std::expected<void, error>;

  /**
   * @brief Construct the activity and workflow supervisors and spawn continuous supervision on the daemon scope.
   * @param runtime Engine composition state receiving the supervisors and daemon scope.
   * @return Success, or an execution or scope error.
   */
  auto wire_supervisors(state& runtime) -> std::expected<void, error>;

  /**
   * @brief Construct and start the loopback TCP transport when the listener is enabled.
   * @param runtime Engine composition state receiving the listener.
   * @return Success, or an endpoint or listener error.
   */
  auto start_transport(state& runtime) -> std::expected<void, error>;
};

} // namespace centurion::daemon
