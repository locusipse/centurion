export module centurion.daemon;

// The engine composition root and its classified error live in partitions that
// are imported without `export`: they are daemon-private, reachable from this
// module's own units but not from consumers, which see only the lifecycle API
// below. Partitions replace the previously separate `centurion.daemon.engine`
// and `centurion.daemon.error` modules, whose privacy depended on a CMake file
// set rather than the language.
import :core;
import :error;

import centurion.daemon.model;
import centurion.store;
import std;

namespace centurion::daemon {

/** @brief Operational mode selected for one daemon invocation. */
export enum class run_mode {
  continuous,   /**< Poll and execute until a process shutdown signal arrives. */
  once,         /**< Drain currently claimable activities and then exit. */
  migrate_only, /**< Apply checked migrations and exit without starting workers. */
};

/** @brief Deterministic model-child fault used to verify durable dispatch recovery. */
export enum class model_child_fault {
  none,       /**< Execute the model child normally. */
  rejected,   /**< Reject the child before executor admission. */
  exception,  /**< Complete the admitted child with an observed exception. */
  no_outcome, /**< Complete the admitted child without publishing an outcome. */
};

/** @brief Minimal daemon configuration used before the full configuration layer. */
export struct configuration {
  std::filesystem::path     database_path_;               /**< SQLite database path. */
  std::filesystem::path     migrations_path_{};           /**< SQL migration directory; empty selects the build default. */
  run_mode                  mode_{run_mode::continuous};  /**< Invocation lifecycle mode. */
  std::size_t               max_activity_concurrency_{4}; /**< Logical activity admission bound. */
  std::size_t               max_workflow_concurrency_{1}; /**< Workflow evaluation admission bound. */
  std::chrono::milliseconds activity_poll_interval_{250}; /**< Durable supervisor polling interval. */
  std::stop_token           shutdown_token_{};            /**< Cancellation token; the process edge (main.cpp) supplies one
                                                                derived from its `std::stop_source` in continuous mode, embedded
                                                                and test callers may supply their own, and this library never
                                                                installs a signal handler of its own. */
  bool                       start_run_{false};           /**< Start the builtin workflow through the embedded service. */
  std::string                start_input_json_{"{}"};     /**< Canonical JSON input for the embedded start. */
  std::optional<std::string> start_request_id_{};         /**< Optional UUIDv7 idempotency key for the embedded start. */
  // Loopback TCP transport (ADR-0003, tech-spec 468). The `centuriond` binary
  // turns the listener on for continuous mode (the containerized operator
  // surface a compose socket-accept healthcheck depends on); the library
  // default is off so embedded/library `run()` callers and existing tests are
  // unaffected unless they opt in.
  bool                         enable_listener_{false}; /**< Start the loopback TCP listener in continuous mode. */
  std::optional<std::uint16_t> listener_port_{};        /**< Explicit loopback port; empty resolves it via `centurion::config`. */
  std::optional<std::filesystem::path> config_directory_override_{}; /**< Overrides `~/.centurion` for endpoint/port/token
                                                                        discovery; primarily tests and the container mount. */
  // Loopback bearer-token auth (task 4992). `listener_token_` is an explicit
  // override (tests, so they never touch a real `~/.centurion/token`); empty
  // resolves the token via `config::ensure_bearer_token`, generating one if
  // absent, exactly as `listener_port_`/`resolve_endpoint_port` do for the
  // port.
  std::optional<std::string>        listener_token_{}; /**< Explicit bearer token; empty resolves it via `centurion::config`. */
  std::optional<std::string>        model_base_url_{}; /**< Optional CLIProxyAPI base URL probed during startup. */
  std::vector<std::string>          trusted_http_hostnames_{}; /**< Explicit DNS names allowed for the model transport. */
  std::optional<std::string>        model_api_key_{};          /**< Optional CLIProxyAPI bearer credential. */
  model_child_fault                 model_child_fault_{model_child_fault::none}; /**< Optional deterministic recovery fault. */
  model_http_fetch                  model_http_fetch_{};                         /**< Optional effect-aware scripted HTTP seam. */
  tool_turn_fault_hook              tool_turn_fault_hook_{}; /**< Optional synchronous test-only transaction-boundary hook. */
  agent_turn_clock                  agent_turn_clock_{};     /**< Optional deterministic monotonic turn-budget clock. */
  store::workspace_read_tool_limits workspace_read_tool_limits_{}; /**< Startup-configured workspace-read ceilings. */
  // Supervisor-terminal wake hook (task condvar-shutdown-wake, tech-spec 524
  // §1). Invoked synchronously, from a supervisor's own coroutine, the moment
  // either continuous supervisor commits a terminal outcome — exactly where
  // `running()` first begins returning `false`. `main.cpp` sets this to a
  // closure that notifies its shutdown condition variable instead of polling
  // `running()`. May be invoked more than once (each supervisor commits
  // independently); callers must be idempotent.
  std::function<void()> on_supervisor_terminal_{}; /**< Optional wake hook for a supervisor's terminal outcome; unset is a no-op. */
  // Phase-observation hook (task phase-ordering-test, tech-spec 524 §2). Invoked
  // synchronously, on the caller's thread, at the start of each of
  // `initialize()`'s named phases, with that phase's name (`"open_store"`,
  // `"seed_registries"`, `"build_repositories"`, `"recover_and_reconcile"`,
  // `"register_activities"`, `"drain_once"`, `"wire_supervisors"`,
  // `"start_transport"`). Test-only: unset is a no-op and production behavior is
  // unchanged.
  std::function<void(std::string_view phase)>
      on_phase_enter_{}; /**< Optional test-only phase-entry observer; unset is a no-op. */
};

/**
 * @brief Embeddable daemon lifecycle facade.
 *
 * Wraps the daemon-private composition root (the `engine` class in the
 * `:core` partition) so process-lifetime concerns — driving the loop and
 * deciding when to stop — belong to the caller (`main.cpp`, or an
 * embedded/test harness), while the subsystem wiring (store, repositories,
 * executors, supervisors, transport) stays daemon-private. Nothing on this
 * facade installs a signal handler or owns a blocking loop; callers drive
 * `running()` themselves (tech-spec 524 §1 "Edge-owned lifecycle").
 */
export class runtime {
  class state;
  std::unique_ptr<state> _state;

public:
  /**
   * @brief Construct a runtime for the supplied daemon configuration.
   * @param configuration Store, mode, and supervisor policies.
   */
  explicit runtime(configuration configuration);

  /** @brief Release the composition root, shutting it down if still running. */
  ~runtime();

  runtime(const runtime&)                    = delete;
  auto operator=(const runtime&) -> runtime& = delete;
  runtime(runtime&&)                         = delete;
  auto operator=(runtime&&) -> runtime&      = delete;

  /**
   * @brief Construct and start the configured durable runtime.
   * @return Success, or a human-readable initialization failure.
   * @post On failure, all runtime state acquired by the attempt has been stopped and released.
   */
  auto initialize() -> std::expected<void, std::string>;

  /**
   * @brief Report whether continuous supervisors are still active.
   * @return `true` while neither supervisor has produced a terminal outcome.
   */
  [[nodiscard]] auto running() const -> bool;

  /**
   * @brief Stop admission, drain owned work, and release runtime state.
   * @return Success, or a human-readable shutdown failure.
   */
  auto shutdown() -> std::expected<void, std::string>;
};

} // namespace centurion::daemon
