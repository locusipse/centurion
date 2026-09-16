/**
 * @file
 * @brief Declares host retirement: admission serialized against draining, integration liveness
 *        holds, and the idle-retirement decision (ADR-0050, task 6475).
 *
 * ADR-0049 (`docs/adr/0049-on-demand-shared-host-ownership.md`) answered *who owns a host*.
 * This partition answers *when it may stop*, and three properties carry the whole design.
 *
 * **Draining is decided once, under a lock, against leases rather than against a flag.**
 * `admission_gate::admit` hands back a lease and `begin_drain` refuses to return until every lease
 * taken before the transition has been released. A submission is therefore on exactly one side of
 * the boundary: it either holds a lease and commits durably while drain waits for it, or it never
 * got one and is refused transiently. A `draining` *flag* that callers merely read would leave the
 * window between the read and the durable write open, and an acknowledged submission could commit
 * into a host that had already declared itself quiesced.
 *
 * **Retirement is a conjunction, so a zero grace is still safe.** `classify_retirement` retires only
 * when nothing is runnable, no timer is armed, no hold is held, *and* the grace has elapsed. The
 * grace is the last of those, never a substitute for the others, so configuring it to zero retires
 * on safe idle rather than immediately.
 *
 * **History cannot retain a host.** Evidence is read from `store::workflow_repository::non_terminal_runs`,
 * so a completed, failed, or cancelled run is not merely filtered out of the decision -- it is never
 * presented to it. An inspection that finds no runs holds nothing alive.
 *
 * Two things this partition deliberately does *not* treat as retention, because scenario 2672 says
 * they must not be: a durably parked interaction with no liveness hold, and a passive watcher.
 * Parked work is carried in `retirement_evidence` explicitly and gates nothing, so the decision is
 * auditable rather than silent; watchers never reach the evidence at all, because a follow stream
 * writes no non-terminal run.
 *
 * @see docs/adr/0050-host-retirement-and-admission-drain-serialization.md
 * @see docs/adr/0049-on-demand-shared-host-ownership.md
 * @see retirement.cpp
 */
export module centurion.host:retirement;

import centurion.store;
import std;

export namespace centurion::host {

/** @brief Default idle grace before an otherwise safely idle host retires (`docs/library-consumption.md`). */
inline constexpr std::chrono::milliseconds default_idle_retirement{60'000};

/**
 * @brief The lifecycle a host moves through (`docs/library-consumption.md`, "On-demand lifecycle").
 *
 * Held by `admission_gate`, which is the only thing entitled to advance it. The transitions are
 * one-way and skip nothing: `starting` -> `accepting` -> `draining` -> `stopped`.
 *
 * ADR-0048's positional rule binds every refusal that reads this state: it must sit *after*
 * `bundle_repository::replay_start`, or be supplied through `create_run`'s `deterministic_failure`
 * parameter, which is consulted after the replay inside the same `BEGIN IMMEDIATE`. A mutable-state
 * refusal placed ahead of the replay answers `unavailable` to a caller whose start already
 * committed, instead of returning the run id the ledger exists to give back.
 */
enum class lifecycle_state {
  starting,  /**< Initializing; not yet published, and no caller may join. */
  accepting, /**< Ready and published; joins and submissions are admitted. */
  draining,  /**< Retracted; leases taken before the transition finish, but no new one is issued. */
  stopped,   /**< Released; the identity is free for the next startup owner. */
};

/**
 * @brief Render a lifecycle state as its stable lower-case name.
 * @param state State to name.
 * @return Stable diagnostic name.
 */
[[nodiscard]] auto lifecycle_state_name(lifecycle_state state) -> std::string_view;

class liveness_registry;

/**
 * @brief An integration's RAII claim that the host must stay alive.
 *
 * Move-only, and released by destruction or `release()`. A hold defers *idle* retirement only:
 * `classify_retirement` consults holds strictly after `shutdown_requested_`, so an explicit shutdown
 * proceeds through every hold, which is what scenario 2688 requires. A hold that could veto an
 * explicit shutdown would let one integration strand a host forever.
 */
class liveness_hold {
  liveness_registry* _registry{};
  std::string        _name;

public:
  /** @brief Construct an unheld claim. */
  liveness_hold() = default;

  /**
   * @brief Adopt a hold already counted by a registry.
   * @param registry Registry that counted this hold and will be decremented on release.
   * @param name Integration name the hold was taken under.
   */
  liveness_hold(liveness_registry& registry, std::string name);

  /** @brief Release the hold if still held. */
  ~liveness_hold();

  liveness_hold(const liveness_hold&)                    = delete;
  auto operator=(const liveness_hold&) -> liveness_hold& = delete;

  /**
   * @brief Transfer a held claim.
   * @param other Hold to move from; left unheld.
   */
  liveness_hold(liveness_hold&& other) noexcept;

  /**
   * @brief Transfer a held claim.
   * @param other Hold to move from; left unheld.
   * @return This hold.
   */
  auto operator=(liveness_hold&& other) noexcept -> liveness_hold&;

  /** @brief Whether this object still holds its claim. @return `true` while held. */
  [[nodiscard]] auto held() const -> bool {
    return _registry != nullptr;
  }

  /** @brief Integration name this hold was taken under. @return The name, empty when unheld. */
  [[nodiscard]] auto name() const -> const std::string& {
    return _name;
  }

  /** @brief Release the claim, allowing idle retirement to proceed once nothing else defers it. */
  void release();
};

/**
 * @brief The set of integration liveness holds currently deferring idle retirement.
 *
 * Holds are counted per name rather than deduplicated, so two independent fixtures of one
 * integration each release only their own claim. The registry is safe to use from several threads.
 */
class liveness_registry {
  friend class liveness_hold;

  mutable std::mutex                 _mutex;
  std::map<std::string, std::size_t> _holds;

  /**
   * @brief Drop one counted hold for a name.
   * @param name Integration name whose hold is being released.
   */
  void release(std::string_view name);

public:
  /** @brief Construct an empty registry. */
  liveness_registry() = default;

  liveness_registry(const liveness_registry&)                    = delete;
  auto operator=(const liveness_registry&) -> liveness_registry& = delete;
  liveness_registry(liveness_registry&&)                         = delete;
  auto operator=(liveness_registry&&) -> liveness_registry&      = delete;

  /**
   * @brief Take a liveness hold for one integration.
   * @param name Integration name; the same name may be held more than once.
   * @return An RAII hold whose destruction releases exactly this claim.
   */
  [[nodiscard]] auto acquire(std::string name) -> liveness_hold;

  /** @brief Total number of holds currently taken. @return Count across every name. */
  [[nodiscard]] auto count() const -> std::size_t;

  /**
   * @brief Whether one integration currently holds the host alive.
   * @param name Integration name to test.
   * @return `true` when at least one hold is taken under that name.
   */
  [[nodiscard]] auto holds(std::string_view name) const -> bool;

  /** @brief Names currently holding the host alive. @return Sorted distinct names. */
  [[nodiscard]] auto held_names() const -> std::vector<std::string>;
};

/**
 * @brief An opaque lease proving the host still admitted new work when it was taken.
 *
 * Type-erased so the admission path can hold one without depending on this library: `run_service`
 * declares the same `std::shared_ptr<void>` alias and never learns what is behind it.
 *
 * A lease may be released at any time, including after the gate that issued it has been destroyed.
 * That is a guarantee rather than a convention: the lease shares ownership of `admission_gate`'s
 * synchronization state, so a deleter still mid-execution when a drainer returns and its owner tears
 * the gate down touches only state the lease is itself keeping alive.
 */
using admission_lease = std::shared_ptr<void>;

/**
 * @brief An opaque lease proving a durable write against *existing* state was in flight.
 *
 * The same erased type as `admission_lease`, and released the same way, but it answers a different
 * question and is taken in a different place. An admission lease is a *decision*: it must be issued
 * under the very mutex that moves the lifecycle state, because refusing one is how a submission is
 * kept out. A quiescence lease is a *wait*: it exists only so `drain_for` knows the write has not
 * finished, so it may be taken anywhere that strictly encloses the write rather than at the durable
 * boundary itself.
 *
 * ADR-0050's `begin_drain` proves "no admitted **submission** is in flight", which is narrower than
 * "no durable write": `resume_run`, interaction answers, run control, console starts and bundle
 * installs take no admission lease. A shutdown that *terminates* needs the stronger property, and
 * ADR-0051 supplies it by taking more leases rather than by reading the existing one more
 * strongly.
 *
 * Coverage is per transport and is still partial. The owner-only Unix listener leases the five
 * mutating methods it serves, and `tcp_listener` leases the seventeen it serves -- including run
 * pause/resume and interaction answers, which no other transport serves. `tls_listener` and
 * `inprocess_server` take no probe of either class yet (task 6743), and bundle installation is a
 * host-side call (ADR-0047) no transport probe can reach. Those are named gaps in ADR-0051, not
 * promises this type keeps.
 */
using quiescence_lease = std::shared_ptr<void>;

/** @brief Why a bounded drain returned. */
enum class drain_outcome {
  quiesced,  /**< Every lease outstanding at the transition was released; nothing this host admitted is still running. */
  timed_out, /**< The bound elapsed with work still in flight. Nothing about that work is known to have finished. */
};

/**
 * @brief Render a drain outcome as its stable lower-case name.
 * @param outcome Outcome to name.
 * @return Stable diagnostic name.
 */
[[nodiscard]] auto drain_outcome_name(drain_outcome outcome) -> std::string_view;

/**
 * @brief What a bounded drain observed when it returned.
 *
 * The two counts are read under the drain's own lock at the moment it gives up, so they are the
 * host's own account of what it could not wait out. On a `quiesced` outcome both are zero by
 * construction; on `timed_out` at least one is non-zero, which is what makes a shutdown report's
 * refusal to claim success a *derived* fact rather than a label someone remembered to set.
 */
struct drain_result {
  drain_outcome outcome_{};     /**< Whether the drain completed or the bound elapsed. */
  std::size_t   submissions_{}; /**< Admitted submissions still in flight when the drain returned. */
  std::size_t   writes_{};      /**< Durable writes against existing state still in flight when the drain returned. */
};

/**
 * @brief Serializes new submissions against the accepting-to-draining transition.
 *
 * This is the mechanism scenario 2671 is about, and its guarantee is positional rather than
 * advisory. `admit` issues a lease *under the same mutex* that `begin_drain` uses to move the state,
 * so the transition is totally ordered against every admission. `begin_drain` then blocks until
 * every lease issued before it is released.
 *
 * The two branches a submission can take are therefore exhaustive and neither loses work:
 * - It got a lease. Drain waits for the durable write to finish, so the submission is durably
 *   **committed** before the host can consider itself quiesced.
 * - It got no lease. Nothing durable was written, so the caller retries the identical request
 *   identity against the next host and is admitted exactly once there.
 *
 * There is no third branch in which a submission commits into a host that has finished draining,
 * because committing requires a lease and draining does not complete while one is outstanding.
 *
 * What the lease establishes is *committed*, not *retained*. The retirement decision is taken
 * before `begin_drain` and is never re-observed against it, so a submission admitted in between is
 * waited for, committed, and then left behind by a host that retires anyway. On-demand ownership
 * (ADR-0049) is what makes that safe rather than lossy -- the run is durable and runnable, and the
 * next submission or resume starts a host that picks it up -- but it is a self-healing property of
 * the ownership model, not a structural one of this gate. ADR-0050's Consequences records the gap
 * and hands closing it to task 6476, which owns the shutdown sequence the re-check belongs in.
 */
class admission_gate {
  /**
   * @brief Everything a lease's release touches, held apart from the gate object itself.
   *
   * The hazard this exists to remove is not that a lease outlives its gate -- it is that a lease's
   * *deleter*, having already decremented the count that lets `begin_drain` return, is still
   * executing when the drainer returns and the gate's owner destroys it. Two deleters running
   * concurrently is enough: the one that decrements 2 -> 1 can be preempted mid-body while the one
   * that decrements 1 -> 0 releases the drainer, and the gate is then a free object under the first
   * deleter's feet. Reasoning about that window is what an implementation must not have to do.
   *
   * Holding the mutex, condition variable, state and counter here and having every issued lease
   * capture a `std::shared_ptr` to the block makes the state outlive every deleter
   * **unconditionally**, by ownership rather than by an argument about scheduling. The gate's own
   * destruction is then just one more reference going away.
   */
  struct shared_state {
    mutable std::mutex      mutex_;
    std::condition_variable quiesced_;
    lifecycle_state         state_{lifecycle_state::starting};
    std::size_t             in_flight_{};
    std::size_t             writes_in_flight_{};
  };

  std::shared_ptr<shared_state> _state{std::make_shared<shared_state>()};
  std::vector<std::string>      _required_holds;

public:
  /**
   * @brief Construct a gate that has not yet opened.
   * @param required_holds Integration holds that must be re-established before admission opens.
   */
  explicit admission_gate(std::vector<std::string> required_holds = {});

  admission_gate(const admission_gate&)                    = delete;
  auto operator=(const admission_gate&) -> admission_gate& = delete;
  admission_gate(admission_gate&&)                         = delete;
  auto operator=(admission_gate&&) -> admission_gate&      = delete;

  /**
   * @brief Open admission, but only once every required hold has been re-established.
   *
   * This is the structural half of scenario 2688's "restart re-establishes required holds before
   * admission". A restarted host that forgot a hold cannot reach `accepting` at all, so there is no
   * window in which it admits work it is not yet equipped to run. Ordering a hold re-establishment
   * after this call is not a policy a caller may choose.
   *
   * @param registry Registry the required holds must already be present in.
   * @return Empty once accepting, or the names still missing.
   */
  [[nodiscard]] auto open(const liveness_registry& registry) -> std::expected<void, std::string>;

  /** @brief Current lifecycle state. @return The state as of this call. */
  [[nodiscard]] auto state() const -> lifecycle_state;

  /**
   * @brief Take a lease if the host still admits new work.
   * @return An engaged lease while `accepting`, or `nullptr` in every other state.
   */
  [[nodiscard]] auto admit() -> admission_lease;

  /**
   * @brief Take a lease for one durable write against state this host already owns.
   *
   * Refused in exactly the states `admit` is refused in, and for the same reason: a refusal here
   * commits nothing, so the caller retries the identical operation against the next host and the
   * durable outcome is unchanged. What separates this from `admit` is not the refusal, it is what
   * the caller is refused *from* -- `admit` keeps new work out of a host that is leaving, while this
   * only declines to start one more write into it.
   *
   * ADR-0048's positional rule is satisfied trivially rather than by placement: this refusal writes
   * nothing to any ledger, so it can never answer a caller whose operation already committed with
   * anything but a retryable `unavailable`, which the next host resolves from the same durable
   * state.
   *
   * @return An engaged lease while `accepting`, or `nullptr` in every other state.
   */
  [[nodiscard]] auto enter_write() -> quiescence_lease;

  /**
   * @brief Stop admitting and wait, up to a bound, for every lease taken before the transition.
   *
   * The bound is the whole point. `begin_drain` waits forever, which is correct for an idle
   * retirement -- it retires only because nothing was running -- and wrong for an explicit shutdown,
   * where a native handler that never yields would otherwise strand the sequence indefinitely.
   * Cancellation of a native in-process handler is cooperative and a library cannot make a method
   * return, so the *only* honest thing a bounded drain can do when the bound elapses is say so.
   *
   * On `timed_out` the gate is left `draining` with its leases still outstanding and its counters
   * intact, so nothing is destroyed and nothing is assumed finished; the caller may call again.
   * Advancing to `stopped` stays the caller's separate decision.
   *
   * @param bound How long to wait after closing admission. A zero bound closes admission and reports
   *              whatever is in flight without waiting.
   * @return The outcome and, on a timeout, what was still running.
   */
  [[nodiscard]] auto drain_for(std::chrono::milliseconds bound) -> drain_result;

  /**
   * @brief Stop admitting and wait for every already-admitted submission to finish.
   *
   * Returns only once no lease is outstanding, so a caller that has returned from this may retract
   * its endpoint record and release ownership knowing **no admitted submission** is still in
   * flight. That is the precise scope, and it is narrower than "no durable write": leases are taken
   * on the new-submission path only, so `resume_run`, interaction answers, run control, console
   * starts and bundle installation all commit without one and are *not* waited for here. Scenario
   * 2671 is about submissions at the accepting-to-draining boundary; bounding the rest is task
   * 6476's, and reading this as the stronger promise would let a shutdown terminate on top of a
   * durable write it never waited for.
   *
   * Since ADR-0051 this also waits for every outstanding `enter_write` lease, so a composition that
   * takes them gets the stronger "no durable write is in flight" property from the same call. A
   * composition that takes none is unaffected: the added counter is zero and the wait is exactly
   * what it was. Unbounded either way -- an explicit shutdown must use `drain_for`.
   *
   * Idempotent, and a no-op once `stopped`.
   */
  void begin_drain();

  /** @brief Move a drained gate to `stopped`. */
  void stop();

  /** @brief Admission leases currently outstanding. @return In-flight admission count. */
  [[nodiscard]] auto in_flight() const -> std::size_t;

  /** @brief Quiescence leases currently outstanding. @return In-flight durable-write count. */
  [[nodiscard]] auto writes_in_flight() const -> std::size_t;
};

/**
 * @brief Everything the idle-retirement decision is allowed to consider.
 *
 * Assembled by `observe_retirement_evidence` from durable state, or constructed directly by a test
 * so the decision can be exercised across its whole truth table with no database and no processes,
 * in the same spirit as ADR-0049's `classify_stale_endpoint`.
 */
struct retirement_evidence {
  bool runnable_work_{};          /**< A run is pending, runnable, running, waiting on an activity, or suspended. */
  bool reconciliation_pending_{}; /**< An activity still requires reconciliation. */
  bool armed_timer_{};            /**< A run's own status says it waits on a durable retry timer. Currently unreachable; see
                                     `classify_run_retention`. */
  bool                      parked_interactions_{}; /**< A run is durably parked on an operator. Deliberately not a retention. */
  std::size_t               liveness_holds_{};      /**< Integration holds currently deferring idle retirement. */
  std::chrono::milliseconds idle_for_{};            /**< How long the host has been continuously safe-idle. */
  std::chrono::milliseconds idle_grace_{default_idle_retirement}; /**< Configured grace; zero retires on safe idle. */
  bool                      shutdown_requested_{};                /**< An explicit shutdown, which proceeds through every hold. */
};

/** @brief Why a host may or may not retire right now. */
enum class retirement_decision {
  retire,        /**< Nothing retains this host; it may stop accepting, release ownership, and exit. */
  active_work,   /**< Runnable or reconciliation work remains. */
  armed_timer,   /**< A run's status says a durable retry timer retains this host until due. Currently unreachable. */
  liveness_held, /**< An integration is holding the host alive. */
  within_grace,  /**< Safely idle, but the configured grace has not yet elapsed. */
};

/**
 * @brief Render a retirement decision as its stable lower-case name.
 * @param decision Decision to name.
 * @return Stable diagnostic name.
 */
[[nodiscard]] auto retirement_decision_name(retirement_decision decision) -> std::string_view;

/**
 * @brief Decide whether a host may retire, as a pure function of its evidence.
 *
 * Retiring is a conjunction of four independent facts and the order below only chooses which
 * blocking reason is *reported*; it never lets one fact stand in for another. Two consequences are
 * load-bearing and are asserted directly:
 *
 * - An `idle_grace_` of zero does not retire a busy host. The grace is the last conjunct, so
 *   "zero grace retires only after safe idle" (scenario 2672) is structural rather than a special
 *   case someone has to remember to write.
 * - `parked_interactions_` appears in the evidence and changes no answer. Scenario 2672 requires
 *   that durably parked work with no hold survives retirement and resumes later, so parking must
 *   not retain a host. Carrying the fact and ignoring it makes that decision auditable -- flipping
 *   the field must leave every answer unchanged -- rather than invisible.
 *
 * `shutdown_requested_` is checked first and answers `retire` unconditionally. An explicit shutdown
 * proceeds through liveness holds (scenario 2688); what happens to work still in flight when it
 * does is the drain sequence's problem, not this decision's.
 *
 * @param evidence Facts observed about the host.
 * @return `retire`, or the first fact that defers it.
 */
[[nodiscard]] auto classify_retirement(const retirement_evidence& evidence) -> retirement_decision;

/** @brief What one non-terminal run's status means for retention. */
enum class run_retention {
  active, /**< The run can make progress on this host and retains it. */
  timer,  /**< The run's own status says it waits on a durable retry timer. No status production writes reaches this. */
  parked, /**< The run awaits an operator or an explicit resume and retains nothing. */
};

/**
 * @brief Classify what one run status means for host retention.
 *
 * Written as an exhaustive switch with no default, so adding a run status is a compile error here
 * rather than a run silently defaulting into "retains nothing" and being abandoned by a retiring
 * host, or into "retains everything" and pinning one forever.
 *
 * **`run_retention::timer` is currently unreachable, and that is a fact about the engine rather
 * than about this function.** Retry timers are per *activity*, not per run: `durable_timers`
 * constrains `timer_type` to `activity_retry` (`migrations/0003_durable_timers.up.sql`) and firing
 * one moves the activity, never the run. A run whose activity is waiting to be retried therefore
 * sits in `store::run_status::waiting_activity`, and `store::run_status::waiting_retry` is written
 * by no production path at all -- it survives only in name mappings and display switches. Scenario
 * 2672's "a pending retry timer retains the initial host until due" is consequently observed
 * through `waiting_activity`, which this function classifies `active`. The safety outcome is
 * unchanged, but it is reached by a different conjunct than the one `armed_timer` names.
 *
 * The mapping is kept rather than deleted because it is the correct answer for the status if the
 * engine ever writes it, and deleting it would make the exhaustive switch stop guarding that
 * status. What a retirement decision must *not* do is treat `armed_timer_` as the mechanism that
 * covers retrying work. Reading `durable_timers` directly, so the pending set is observed rather
 * than inferred from run status, is handed to task 6476 with the shutdown sequence.
 *
 * @param status Durable status of a non-terminal run.
 * @return What that status retains, or empty for a terminal status, which retains nothing.
 */
[[nodiscard]] auto classify_run_retention(store::run_status status) -> std::optional<run_retention>;

/**
 * @brief Read the durable half of the retirement evidence.
 *
 * Only non-terminal runs are read, so completed history is never presented to the decision at all.
 * That is what scenario 2667 asks for: an inspection that starts a host, finds no runs, and leaves
 * behind nothing but terminal rows must not keep the host alive for history's sake.
 *
 * The caller supplies the volatile half -- holds, idle duration, grace, and shutdown intent --
 * because those are process state rather than durable state.
 *
 * @param repository Durable workflow repository.
 * @param activities Durable activity repository consulted for outstanding reconciliation.
 * @param volatile_evidence Process-state fields to carry through onto the result.
 * @return Completed evidence, or a redacted store failure.
 */
[[nodiscard]] auto observe_retirement_evidence(const store::workflow_repository& repository,
                                               const store::activity_repository& activities,
                                               const retirement_evidence&        volatile_evidence)
    -> std::expected<retirement_evidence, std::string>;

} // namespace centurion::host
