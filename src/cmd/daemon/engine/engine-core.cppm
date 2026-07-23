export module centurion.daemon:core;

import :error;

import centurion.daemon.model;
import centurion.activity;
import centurion.store;
import centurion.workflow;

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

/** @brief Daemon-private deterministic seams, populated only by the public test boundary. */
export struct engine_test_configuration {
  engine_model_child_fault model_child_fault_{engine_model_child_fault::none}; /**< Model-child dispatch fault to inject. */
  model_http_fetch         model_http_fetch_{};                                /**< Deterministic model HTTP fetch seam. */
  tool_turn_fault_hook     tool_turn_fault_hook_{};                            /**< Deterministic tool-turn fault seam. */
  agent_turn_clock         agent_turn_clock_{};                                /**< Deterministic agent-turn clock seam. */
  std::function<void(std::string_view)> on_phase_enter_{}; /**< Optional callback invoked as each initialization phase begins. */
};

/** @brief Daemon-private configuration consumed by the engine composition root. */
export struct engine_configuration {
  std::filesystem::path       database_path_;                                          /**< SQLite database path. */
  std::filesystem::path       migrations_path_;                                        /**< SQL migration directory. */
  engine_mode                 mode_{engine_mode::continuous};                          /**< Engine lifecycle mode. */
  activity::supervisor_config activity_supervisor_{4, std::chrono::milliseconds(250)}; /**< Activity admission policy. */
  workflow::supervisor_config workflow_supervisor_{
      1, std::chrono::milliseconds(250), nullptr, {}};                      /**< Workflow admission policy. */
  std::chrono::milliseconds         console_projection_poll_interval_{250}; /**< Console projection refresh policy. */
  std::chrono::milliseconds         transport_poll_interval_{250};          /**< Transport fallback follow policy. */
  bool                              start_run_{false};             /**< Start the builtin workflow during initialization. */
  std::string                       start_input_json_{"{}"};       /**< Input for the optional builtin workflow run. */
  std::optional<std::string>        start_request_id_;             /**< Optional UUIDv7 idempotency key. */
  bool                              enable_listener_{false};       /**< Start the daemon TCP service adapter. */
  std::uint16_t                     listener_port_{};              /**< Resolved listener port. */
  std::string                       listener_token_;               /**< Resolved listener bearer token. */
  model_client_config               model_{};                      /**< Model-module production settings. */
  engine_test_configuration         test_{};                       /**< Test-only deterministic seams. */
  store::workspace_read_tool_limits workspace_read_tool_limits_{}; /**< Startup-configured tool ceilings frozen at admission. */
  // Supervisor-terminal wake hook (task condvar-shutdown-wake, tech-spec 524
  // §1); see `centurion::daemon::runtime_configuration::on_supervisor_terminal_` for
  // the full contract. Forwarded verbatim by `to_engine_configuration`.
  std::function<void()>
      on_supervisor_terminal_{}; /**< Optional wake hook for a supervisor's terminal outcome; unset is a no-op. */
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
   * @return Success, or an invalid-configuration or listener error.
   */
  auto start_transport(state& runtime) -> std::expected<void, error>;
};

} // namespace centurion::daemon
