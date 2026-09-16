/**
 * @file
 * @brief Declares the composed host lifecycle: the gate, the liveness registry, the force-deadline
 *        watchdog, and the loop that drives them (ADR-0053, task 6740).
 *
 * M4 built every mechanism this composes and ADR-0049, ADR-0050 and ADR-0051 reviewed them. What
 * was missing was an edge. `centurion::host` appeared in no `target_link_libraries` outside
 * `tests/`, the daemon supplied no `service::admission_probe`, and because an empty
 * `std::function` probe permits everything by definition the shipped `centuriond` was uniformly
 * ungated rather than subtly wrong: it never drained, never retired, and never armed a force
 * deadline. This module is that edge and nothing more -- it re-derives no gate, drain, hold,
 * retirement or shutdown semantics (Planar decision 1093).
 *
 * **It lives under `src/cmd/daemon` because ADR-0053 put it there.** The force-deadline watchdog
 * ends the *process*, and `acquire_host` takes a kernel `flock` and publishes a record naming this
 * pid; both are authorities a library may not seize from the consumer that linked it.
 * `docs/library-consumption.md` states the boundary directly -- "Embedded consumers must supply
 * equivalent process supervision if they require a hard bound" -- so `centurion::runtime` composes
 * none of this and acquires no link edge to `centurion::host`. An embedded consumer that configures
 * nothing gets exactly the runtime it gets today.
 *
 * It is a separate target rather than code inside `main.cpp` for one reason: nothing can link an
 * executable's translation unit, so a composition written there could be evidenced only by spawning
 * a process. The target is still beneath `src/cmd/daemon`, so ADR-0010's directory rule treats it
 * exactly as it treats `centuriond` itself.
 *
 * @see docs/adr/0053-daemon-composed-host-lifecycle.md
 * @see docs/adr/0050-host-retirement-and-admission-drain-serialization.md
 * @see docs/adr/0051-bounded-shutdown-and-the-independent-force-deadline.md
 */
export module centurion.daemon.lifecycle;

import centurion.config;
import centurion.daemon;
import centurion.host;
import std;

export namespace centurion::daemon {

/** @brief Why the composed lifecycle loop returned. */
enum class lifecycle_exit {
  stop_requested,       /**< The process edge asked to stop: a signal, or an embedded caller's stop request. */
  supervisors_terminal, /**< Every continuous supervisor committed a terminal outcome. */
  idle_retirement,      /**< `host::classify_retirement` answered `retire`. */
};

/**
 * @brief Render a lifecycle exit as its stable lower-case name.
 * @param exit Exit reason to name.
 * @return Stable diagnostic name.
 */
[[nodiscard]] auto lifecycle_exit_name(lifecycle_exit exit) -> std::string_view;

/** @brief Everything the composition root needs to build one host lifecycle. */
struct lifecycle_options {
  config::paths         layout_{};        /**< Resolved `~/.centurion` layout; supplies the lock and record paths. */
  std::filesystem::path database_path_{}; /**< Durable-state path; digested into the host identity. */
  /**
   * @brief Owner-only local socket this host will serve on.
   *
   * Read by `socket_target`, which composes the canonical `unix:` target the published record
   * carries. The composition root hands the path here rather than composing the target itself, so
   * the record's target and this option cannot name two different sockets.
   */
  std::filesystem::path socket_path_{};
  std::string profile_fingerprint_{}; /**< `runtime_policy::effective_configuration::fingerprint_`; a compatibility check. */
  /**
   * @brief Integration holds that must be re-established before admission opens.
   *
   * Plain integration names, never run-keyed: a run id changes across restarts, so a run-keyed hold
   * can never satisfy a barrier that outlives the run (Planar decision 1097 meeting ADR-0050). Every
   * name is validated against `is_permitted_liveness_byte` at construction, so an ill-formed one is
   * refused where it is configured rather than misreported later (task 6751).
   */
  std::vector<std::string>  required_holds_{};
  std::chrono::milliseconds idle_grace_{host::default_idle_retirement}; /**< Policy to publish *and* apply. */
  std::chrono::milliseconds graceful_{30'000};                          /**< Cooperative drain deadline. */
  std::chrono::milliseconds force_grace_{5'000};                        /**< Extra grace before the watchdog ends the process. */
  /**
   * @brief How often the lifecycle loop re-takes the idle-retirement decision.
   *
   * Read by `poll_interval`, which is what the loop waits on. It is a real cost rather than a
   * tuning knob nobody feels: every pass reads `workflow_repository::non_terminal_runs` and
   * `activity_repository::activities_requiring_reconciliation`, so a fully idle host that used to
   * issue no queries at all now issues two per interval, one of them scaling with the number of
   * live runs. One second is the default because the decision it drives is gated behind an idle
   * grace measured in tens of seconds, so a faster cadence buys nothing a host can act on.
   *
   * An explicit stop does **not** wait for this: the process edge's stop token wakes the same
   * condition variable the loop blocks on, so a signal is observed immediately whatever this is.
   */
  std::chrono::milliseconds poll_interval_{1'000};
  std::chrono::milliseconds readiness_deadline_{30'000}; /**< Bound on waiting for another caller's host. */
};

/**
 * @brief The composed host lifecycle: owns the gate, the registry and the watchdog.
 *
 * Ownership follows Planar decision 1094 exactly as ADR-0052 fixed it for `extension::registry`:
 * this object owns the lifecycle objects and the runtime receives a **share**, never a borrowed
 * reference. The shape is forced by two facts that hold at any composition site -- an issued lease
 * may outlive the gate that issued it, and the watchdog must outlive the call that armed it.
 */
class host_lifecycle {
  class state;
  std::unique_ptr<state> _state;

public:
  /**
   * @brief Compose one host lifecycle, validating what cannot be corrected later.
   * @param options Layout, identity inputs, required holds and deadlines.
   * @return The composed lifecycle, or the first refusal.
   */
  [[nodiscard]] static auto create(lifecycle_options options) -> std::expected<std::unique_ptr<host_lifecycle>, std::string>;

  /** @brief Release the lifecycle; a watchdog still bounding the process is deliberately retained. */
  ~host_lifecycle();

  host_lifecycle(const host_lifecycle&)                    = delete;
  auto operator=(const host_lifecycle&) -> host_lifecycle& = delete;
  host_lifecycle(host_lifecycle&&)                         = delete;
  auto operator=(host_lifecycle&&) -> host_lifecycle&      = delete;

  /**
   * @brief The liveness surface to hand the runtime through `runtime_configuration::liveness_holds_`.
   * @return A share of the surface bound to this lifecycle's registry.
   */
  [[nodiscard]] auto holds() const -> const std::shared_ptr<liveness_holds>&;

  /**
   * @brief The admission probe to hand the runtime; it shares the gate's state, not the gate.
   * @return A probe that returns an engaged lease while accepting.
   */
  [[nodiscard]] auto admission() const -> admission_probe;

  /**
   * @brief The durable-write probe to hand the runtime.
   * @return A probe that returns an engaged lease while accepting.
   */
  [[nodiscard]] auto quiescence() const -> quiescence_probe;

  /**
   * @brief Take a counted hold under a plain integration name, for re-establishing a required hold.
   * @param name Integration name; validated on the same terms as a required hold.
   * @return An erased hold whose release drops exactly this claim, or a refusal.
   */
  [[nodiscard]] auto acquire_required(std::string name) -> std::expected<std::shared_ptr<void>, std::string>;

  /**
   * @brief Win or join this identity, running `launcher` only in the owner role.
   * @param launcher Starts the runtime and reports the target it serves.
   * @return Empty once a session is held, or the classified bootstrap failure.
   */
  [[nodiscard]] auto acquire(const host::host_launcher& launcher) -> std::expected<void, host::bootstrap_error>;

  /** @brief Whether this process owns the identity or joined another host. @return The role, after `acquire`. */
  [[nodiscard]] auto role() const -> host::bootstrap_role;

  /** @brief The verified endpoint record. @return The record, empty-valued before `acquire`. */
  [[nodiscard]] auto record() const -> const host::host_endpoint_record&;

  /**
   * @brief The idle grace this host applies, read back from the record it published.
   *
   * Not the configured value re-read from `lifecycle_options`, and the difference is the whole
   * point of scenario 2912. Taking the applied policy from the *record* makes "published equals
   * applied" a structural property of where the number comes from, rather than an invariant two
   * call sites have to keep agreeing about. Before task 6740 they did not agree: `acquire_host`
   * never read `bootstrap_options::idle_retirement_ms_` at all.
   *
   * @return The published policy, or the configured one before `acquire` has run.
   */
  [[nodiscard]] auto applied_idle_grace() const -> std::chrono::milliseconds;

  /**
   * @brief Open admission, refusing while any required hold is still missing.
   * @return Empty once accepting, or the names still missing.
   */
  [[nodiscard]] auto open_admission() -> std::expected<void, std::string>;

  /**
   * @brief Re-establish surviving Lua holds from durable history, then open admission.
   *
   * The ordering is the contract, not a convenience. A run that held the host when the previous
   * process died is still non-terminal, and if admission opened before its hold was re-established
   * there would be a window in which the host looked idle and could retire out from under work it
   * had already committed to. Reconciling first closes that window by construction, and because a
   * submission attempted before admission opens is refused *transiently*, the ordering is
   * observable at the process edge rather than merely asserted to have happened (scenario 2926).
   *
   * Re-established holds are **derived, never required** (Planar decision 1098). A required hold
   * that could not be re-established would keep the gate in `starting` and the daemon would admit
   * nothing at all; a derived hold that is wrongly re-established only defers retirement, which is
   * observable and recoverable. Recovery therefore never adds to the required-holds barrier.
   *
   * A reconcile failure does **not** block admission: it is reported and admission opens anyway,
   * for the same asymmetry. The count of re-established holds is lost, not the daemon.
   *
   * @param engine Runtime whose durable history the surviving holds are derived from.
   * @return Empty once accepting, or the names still missing from the required-holds barrier.
   */
  [[nodiscard]] auto open_admission(const runtime& engine) -> std::expected<void, std::string>;

  /**
   * @brief Re-derive every non-terminal run's Lua holds from durable history.
   *
   * The same computation in the steady state and after a restart, which is why recovery needs no
   * separate path: holds are a *fold over committed history*, so a host that has been running for an
   * hour and a host that started a second ago derive the same answer from the same journal.
   *
   * Reconciliation is by difference. The registry counts rather than deduplicates, so a scan that
   * re-acquired everything history reports would add one count per pass and the host would never
   * retire; `liveness_hold_table` holds exactly one hold per (run, label) and touches the registry
   * only when the derived set actually changes. Runs that have left the non-terminal set release
   * their holds here, which is where "released automatically at run termination" actually happens --
   * by completion, failure, cancellation or nondeterminism alike, without the workflow having run a
   * release statement and without this call knowing which path it was.
   *
   * History is re-read only for runs whose `last_event_sequence_` has moved since the previous pass,
   * so an idle host with parked runs pays one `non_terminal_runs` query per interval and nothing
   * more.
   *
   * @param engine Runtime whose durable history is read.
   * @return The number of holds this host now derives, or a redacted reason it could not be read.
   */
  [[nodiscard]] auto reconcile_liveness(const runtime& engine) -> std::expected<std::size_t, std::string>;

  /**
   * @brief The labels this host currently derives for one run.
   * @param run_id Run to report on.
   * @return The labels held, in sorted order; empty when the run holds nothing.
   */
  [[nodiscard]] auto derived_holds(std::string_view run_id) const -> std::vector<std::string>;

  /**
   * @brief The canonical `unix:` gRPC target this host publishes, composed from `socket_path_`.
   * @return The target text, empty when no socket path was configured.
   */
  [[nodiscard]] auto socket_target() const -> std::string;

  /**
   * @brief How long the lifecycle loop waits between retirement decisions.
   * @return The configured interval; every pass costs two durable queries.
   */
  [[nodiscard]] auto poll_interval() const -> std::chrono::milliseconds;

  /** @brief Current gate state. @return The lifecycle state as of this call. */
  [[nodiscard]] auto state_now() const -> host::lifecycle_state;

  /**
   * @brief Take the idle-retirement decision once, over durable evidence this runtime supplies.
   *
   * Composed end to end: the durable half comes from `host::observe_retirement_evidence` through
   * `runtime::observe_durable`, the hold count from the registry this object owns, and the answer
   * from `host::classify_retirement`. Nothing here re-derives what retains a host.
   *
   * Continuous safe-idle is measured rather than assumed. The decision is taken twice -- once with
   * the grace erased, to ask "is this host safely idle *at all*", and once with the real grace --
   * so the idle clock restarts the moment anything retains the host and `idle_for_` is a genuine
   * duration rather than an age since startup. Asking the question with `classify_retirement` both
   * times is what keeps the conjunction in one place.
   *
   * @param engine Runtime whose durable evidence is read.
   * @param now Monotonic instant this decision is taken at.
   * @return The decision, or a redacted reason the evidence could not be observed.
   */
  [[nodiscard]] auto classify(const runtime& engine, std::chrono::steady_clock::time_point now)
      -> std::expected<host::retirement_decision, std::string>;

  /**
   * @brief Shut this host down under the configured deadlines, claiming nothing it did not achieve.
   *
   * Delegates wholly to `host::shutdown_host`. What this adds is the one thing a composition must
   * get right and a library cannot: on the forced path the watchdog is **retained past this call**,
   * in a reachable static, so unwinding the composing scope cannot disarm the deadline that is
   * about to end the process. A watchdog destroyed on the way out of `main` would join its thread
   * and cancel exactly the bound it exists to enforce.
   *
   * @param hooks Embedding-host actions: cooperative stop, stop serving, terminate, force terminate.
   * @return What was done and what was left.
   */
  [[nodiscard]] auto shutdown(const host::shutdown_hooks& hooks) -> host::shutdown_report;

  /**
   * @brief Re-read the durable work a stopping host leaves behind, for `shutdown_hooks::observe_unresolved_`.
   * @param engine Runtime whose durable evidence is read.
   * @return What remains, or a redacted reason it is unknown.
   */
  [[nodiscard]] static auto observe_unresolved(const runtime& engine) -> std::expected<host::unresolved_work, std::string>;

private:
  explicit host_lifecycle(std::unique_ptr<state> composed);
};

} // namespace centurion::daemon
