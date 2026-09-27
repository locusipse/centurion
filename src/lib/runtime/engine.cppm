/**
 * @file
 * @brief Defines the public daemon engine, migration, and run-mode API.
 *
 * The process entry point supplies resolved configuration through this module; private partitions own composition,
 * recovery, services, providers, tools, and worker supervision.
 * @see centurion.daemon.config
 * @see centurion.daemon:core
 */
export module centurion.daemon;

// The engine composition root and its classified error live in partitions that
// are imported without `export`: they are daemon-private, reachable from this
// module's own units but not from consumers, which see only the lifecycle API
// below. Partitions replace the previously separate `centurion.daemon.engine`
// and `centurion.daemon.error` modules, whose privacy depended on a CMake file
// set rather than the language.
import :core;
import :error;

// The liveness surface is the one partition consumers *do* see. It carries no
// host type at all -- every hold is erased behind `std::shared_ptr<void>` -- so
// exporting it hands a registered integration the acquire/release/report edge
// without `centurion::runtime` acquiring a link edge to `centurion::host`, and
// without pre-empting ADR-0053's choice of which target composes the lifecycle.
export import :liveness;

import centurion.config;
import centurion.daemon.model;
import centurion.extension;
import centurion.runtime.policy;
import centurion.store;
import std;

namespace centurion::daemon {

// These core-partition types are intentionally exposed at the lifecycle
// boundary; the private engine remains unreachable to consumers.
export using centurion::daemon::database_connection_factory;
export using centurion::daemon::transport_config;

/** @brief Operational mode selected for one daemon invocation. */
export enum class run_mode {
  continuous,   /**< Poll and execute until a process shutdown signal arrives. */
  once,         /**< Drain currently claimable workflow and activity work, then exit. */
  migrate_only, /**< Apply checked migrations at the invocation edge and exit without constructing an engine. */
};

/**
 * @brief Open and migrate a daemon database at the invocation edge.
 * @param database_path SQLite database path to open.
 * @param migrations_path SQL migration directory; empty selects the build default.
 * @return Success, or a human-readable database or migration failure.
 *
 * This is the complete `run_mode::migrate_only` path. It deliberately does
 * not construct `runtime` or the daemon-private engine.
 */
export auto migrate_database(std::filesystem::path database_path, std::filesystem::path migrations_path = {})
    -> std::expected<void, std::string>;

/** @brief Deterministic model-child fault used to verify durable dispatch recovery. */
export enum class model_child_fault {
  none,       /**< Execute the model child normally. */
  rejected,   /**< Reject the child before executor admission. */
  exception,  /**< Complete the admitted child with an observed exception. */
  no_outcome, /**< Complete the admitted child without publishing an outcome. */
};

/**
 * @brief Deterministic seams injected only by daemon tests.
 *
 * Production invocation configuration intentionally carries none of these
 * hooks.  They cross the runtime boundary explicitly so tests retain the same
 * fault and clock control without making those controls production policy.
 */
export struct engine_test_config {
  model_child_fault                     model_child_fault_{model_child_fault::none}; /**< Model-child dispatch fault to inject. */
  model_http_fetch                      model_http_fetch_{};                         /**< Deterministic model HTTP fetch seam. */
  tool_turn_fault_hook                  tool_turn_fault_hook_{};                     /**< Deterministic tool-turn fault seam. */
  agent_turn_clock                      agent_turn_clock_{};                         /**< Deterministic agent-turn clock seam. */
  std::function<void(std::string_view)> on_phase_enter_{}; /**< Optional callback invoked as each initialization phase begins. */
};

/**
 * @brief Durable repositories a composition root may read while this runtime is initialized.
 *
 * Handed to a visitor for the duration of one call rather than returned, so a composition cannot
 * retain a handle past `shutdown()`. Both references are live for the whole visit.
 */
export using durable_evidence_visitor = std::function<void(const store::workflow_repository&, const store::activity_repository&)>;

/**
 * @brief Resolved daemon-private application settings injected by the composition root.
 *
 * This is deliberately not the command invocation: command-line policy,
 * directory discovery, and listener credential resolution live in
 * `centurion.daemon.config`.  The runtime receives values only after that
 * edge mapping has completed.
 */
export struct runtime_configuration {
  std::filesystem::path database_path_;     /**< SQLite database path. */
  std::filesystem::path migrations_path_{}; /**< SQL migration directory; empty selects the build default. */
  std::filesystem::path
      bundles_path_{}; /**< Workflow-bundle directory the daemon edge installs at startup (ADR-0055); empty installs none. */
  /**
   * @brief Command policy document the daemon edge validates and projects at startup; empty grants no commands.
   *
   * A consumer that ships no C++ declares the commands it needs here, and the
   * stock `command.exec` activity runs them. The policy is validated before
   * anything serves and projected into `command_policies`, because migration
   * 0031 refuses an execution naming a revision nobody projected — so startup
   * is the only place that ordering can be established.
   */
  std::filesystem::path command_policy_path_{};
  /**
   * @brief Vendor agent CLIs this host may launch, validated at the daemon edge.
   *
   * Absent when none are configured. Holds credential references only, never
   * a credential value (task 6592).
   */
  std::optional<config::provider_configuration> providers_{};
  /**
   * @brief The `containerised` topology (tech spec D3): provider descriptors
   *   are registered but never authorized, so they are not advertised and a
   *   workflow requesting one is a terminal authority violation.
   */
  bool                                             containerised_{false};
  std::vector<runtime_policy::configuration_entry> profile_configuration_{}; /**< Selected closed profile settings. */
  std::vector<runtime_policy::configuration_entry>
      invocation_configuration_{}; /**< Explicit settings that override the profile. */
  std::shared_ptr<database_connection_factory>
      database_factory_{}; /**< Optional edge-prepared factory; when absent the lifecycle facade prepares the default factory. */
  /**
   * Consumer-registered extension contracts, composed into this runtime's activity dispatch and its
   * contract-resolving Lua surface (`lua-5.5-v3`).
   *
   * The registry is built and owned by the *host*, not by the runtime: an extension's factory is bound at
   * registration to an executor the host supplies, so the host -- which owns process lifetime and the
   * supervision boundary ADR-0051 assigns to it -- also owns the objects a handler's owned work outlives.
   * The runtime holds a share of that ownership for its own lifetime and never mutates the registry.
   *
   * Leaving this unset is the stock daemon's composition: no extension contract is adapted, `lua-5.5-v3`
   * is not registered, and the activity worker claims every contract exactly as before. Setting it is
   * additive -- it never changes what a `lua-5.5`, `-v1`, or `-v2` definition means.
   */
  std::shared_ptr<extension::registry> extensions_{};
  /**
   * The integration liveness-hold surface, bound by the composition root to the
   * `host::liveness_registry` it owns and shared with this runtime for the runtime's lifetime --
   * the same ownership shape ADR-0052 fixed for `extensions_` and Planar decision 1094 restates for
   * the host lifecycle objects.
   *
   * Leaving it unset is the stock composition: `runtime::liveness()` hands back an empty share and
   * nothing can take a hold. Setting it is additive -- a hold defers *idle* retirement only and
   * changes nothing about how work is admitted, evaluated or drained.
   *
   * Which target constructs the registry behind it is ADR-0053's question, not this field's. The
   * field is deliberately expressed in types `centurion::runtime` owns, so either answer stays
   * available.
   */
  std::shared_ptr<liveness_holds> liveness_holds_{};
  /**
   * Drain-aware admission probe supplied by the composition root that owns this process's host
   * lifecycle (ADR-0050, ADR-0053). Forwarded to every transport that takes one.
   *
   * **Leaving it unset admits everything**, which is the shipped behaviour of every embedded, test
   * and CLI composition that owns no host lifecycle: those have nothing to drain, so gating them
   * would refuse work for a transition that cannot occur in them. That is a contract, not an
   * accident of `std::function`'s empty state, and it is asserted directly.
   *
   * **Set both of this pair or neither** (decision 1096). The two fields are one composition
   * choice, not two independent options: because an empty probe legitimately means "no host
   * lifecycle", emptiness cannot also be allowed to mean "the other one was forgotten" -- the two
   * are indistinguishable at runtime, and the difference between them is a drain that waits and one
   * that does not. A half-wired pair is refused at listener construction, and is a hard startup
   * failure rather than a degraded mode.
   *
   * That enforcement is now uniform, and reached before any transport is composed: all four
   * listeners (`tcp_listener`, `unix_listener`, `tls_listener`, `inprocess_server`) refuse a
   * half-wired pair at their own construction, and `engine::initialize` refuses one before any
   * phase runs -- so a half-wired pair fails startup even in a composition whose transports are
   * all disabled, or which composes none at all, which is what makes "hard startup failure" a
   * property of the configuration rather than of which transports happened to be enabled.
   */
  admission_probe admission_probe_{};
  /**
   * Drain-aware durable-write probe, supplied by the same composition root and subject to the same
   * empty-is-permissive and both-or-neither contract stated on `admission_probe_` (ADR-0051,
   * ADR-0053). It answers a different question than `admission_probe_`: an admission lease is a
   * *decision* taken at the durable boundary, while this is a *wait* taken anywhere that strictly
   * encloses the write.
   */
  quiescence_probe          quiescence_probe_{};
  run_mode                  mode_{run_mode::continuous};            /**< Invocation lifecycle mode. */
  std::size_t               max_activity_concurrency_{4};           /**< Logical activity admission bound. */
  std::size_t               max_workflow_concurrency_{1};           /**< Workflow evaluation admission bound. */
  std::chrono::milliseconds activity_poll_interval_{250};           /**< Durable supervisor polling interval. */
  std::chrono::milliseconds workflow_poll_interval_{250};           /**< Durable workflow-supervisor polling interval. */
  std::chrono::milliseconds console_projection_poll_interval_{250}; /**< Console projection polling interval. */
  std::stop_token           shutdown_token_{};              /**< Cancellation token; the process edge (main.cpp) supplies one
                                                                  derived from its `std::stop_source` in continuous mode, embedded
                                                                  and test callers may supply their own, and this library never
                                                                  installs a signal handler of its own. */
  bool                           start_run_{false};         /**< Start the builtin workflow through the embedded service. */
  std::string                    start_input_json_{"{}"};   /**< Canonical JSON input for the embedded start. */
  std::optional<std::string>     start_request_id_{};       /**< Optional UUIDv7 idempotency key for the embedded start. */
  transport_config               transport_{};              /**< Loopback TCP transport policy resolved by the invocation edge. */
  config::service_plane_snapshot service_plane_{};          /**< Restart-bound authenticated gRPC listener policy. */
  std::optional<std::string>     model_base_url_{};         /**< Optional CLIProxyAPI base URL probed during startup. */
  std::vector<std::string>       trusted_http_hostnames_{}; /**< Explicit DNS names allowed for the model transport. */
  std::optional<std::string>     model_api_key_{};          /**< Optional CLIProxyAPI bearer credential. */
  bool workspace_tools_enabled_{false}; /**< Startup-configured `workspace.tools.enabled`; advertisement opt-in only. */
  store::workspace_read_tool_limits workspace_read_tool_limits_{}; /**< Startup-configured workspace-read ceilings. */
  // Supervisor-terminal wake hook (task condvar-shutdown-wake, tech-spec 524
  // §1). Invoked synchronously, from a supervisor's own coroutine, the moment
  // either continuous supervisor commits a terminal outcome — exactly where
  // `running()` first begins returning `false`. `main.cpp` sets this to a
  // closure that notifies its shutdown condition variable instead of polling
  // `running()`. May be invoked more than once (each supervisor commits
  // independently); callers must be idempotent.
  std::function<void()>
      on_supervisor_terminal_{}; /**< Optional wake hook for a supervisor's terminal outcome; unset is a no-op. */
};

/**
 * @brief Per-run history cursors a reconcile scan carries between passes.
 *
 * `last_event_sequence_` is monotonic per run and already present in the projection
 * `non_terminal_runs` returns, so consulting it costs nothing and saves a full `events()` read per
 * parked run per pass. Owned by the caller because the saving is only real across calls.
 */
export using liveness_journal_cursors = std::map<std::string, std::uint64_t, std::less<>>;

/**
 * @brief Re-derive every non-terminal run's journaled liveness holds from durable history.
 *
 * The one implementation of that scan, shared by `daemon::host_lifecycle` -- which wraps it in
 * `runtime::observe_durable` -- and by the tests that exercise it against a real repository without
 * standing up a whole runtime. A second copy of this loop in a test would evidence the copy.
 *
 * Two properties make the steady state and recovery after a restart the same computation, which is
 * why there is no separate recovery path. Holds are a *fold over committed history*, so the answer
 * does not depend on how long this process has been up; and runs outside the non-terminal set are
 * dropped, so a run that completed, failed, was cancelled or went nondeterministic releases its
 * holds by leaving the set -- by every path at once, and without the workflow having executed a
 * release statement.
 *
 * Reconciliation is by difference, never by re-acquisition. `host::liveness_registry` counts rather
 * than deduplicates, so a scan that re-took what history reports on every pass would add one count
 * per pass and the host would never retire.
 *
 * @param workflows Repository the non-terminal set and each run's history are read from.
 * @param table Hold table reconciled in place; it owns exactly one hold per (run, label).
 * @param cursors Per-run history cursors carried between passes; pruned to the non-terminal set.
 * @return The total holds derived after this pass, or a redacted reason history could not be read.
 */
export [[nodiscard]] auto reconcile_liveness_from_history(const store::workflow_repository& workflows, liveness_hold_table& table,
                                                          liveness_journal_cursors& cursors)
    -> std::expected<std::size_t, std::string>;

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
   * @param test_configuration Deterministic seams injected only by test callers.
   */
  explicit runtime(runtime_configuration configuration, engine_test_config test_configuration = {});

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

  /**
   * @brief The configured integration liveness-hold surface.
   *
   * The share is taken at construction and kept for this runtime's whole lifetime, so it survives
   * `initialize()` consuming the rest of the configuration and remains valid for a hold taken
   * before or after the engine exists.
   *
   * @return The configured surface, or an empty share when none was configured.
   */
  [[nodiscard]] auto liveness() const -> const std::shared_ptr<liveness_holds>&;

  /**
   * @brief Read this runtime's durable evidence without taking ownership of anything.
   *
   * The composition root that owns the host lifecycle (ADR-0053) needs the same durable facts
   * `host::observe_retirement_evidence` and `host::observe_unresolved_work` read, and it has no
   * other way to reach them: the repositories are engine-private and `main.cpp` reaches the engine
   * only through `runtime_configuration`. Passing those two free functions straight through this
   * visitor is what makes the retirement decision *composed* rather than re-derived -- nothing
   * outside `centurion::host` reimplements what retains a host.
   *
   * A visitor rather than an accessor because the alternative hands out a reference whose validity
   * ends at `shutdown()` and hopes the caller noticed. The call also refuses rather than visiting
   * when either repository is absent, which is not hypothetical: `activity_repository` is
   * constructed in a later initialization phase than `workflow_repository`, so the window exists.
   *
   * @param visitor Invoked at most once with both live repositories.
   * @return `true` when the visitor ran, `false` when this runtime has no live repositories to show.
   */
  [[nodiscard]] auto observe_durable(const durable_evidence_visitor& visitor) const -> bool;
};

} // namespace centurion::daemon
