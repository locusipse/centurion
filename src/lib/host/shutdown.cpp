/**
 * @file
 * @brief Implements bounded shutdown: a graceful deadline the shutting-down thread enforces, a
 *        process deadline an independent watchdog enforces, and a report that claims nothing the
 *        sequence did not achieve (ADR-0051, task 6476).
 * @see host.cppm
 * @see docs/adr/0051-bounded-shutdown-and-the-independent-force-deadline.md
 */
module centurion.host;

import centurion.store;
import std;

namespace centurion::host {

// ---------------------------------------------------------------------------
// Durable work left behind
// ---------------------------------------------------------------------------

auto observe_unresolved_work(const store::workflow_repository& repository, const store::activity_repository& activities)
    -> std::expected<unresolved_work, std::string> {
  unresolved_work remaining;

  // Only non-terminal runs are read, exactly as the retirement decision reads them: a completed run
  // is not something a stopping host is leaving behind, and history must not inflate the report a
  // reader uses to decide what needs reconciling.
  const auto outstanding = repository.non_terminal_runs();
  if (!outstanding) {
    return std::unexpected(bounded(std::string(outstanding.error().message()), max_diagnostic_bytes));
  }

  // A descendant is not a separate kind of thing that needs a separate query -- it is a run, and it
  // is in this list. Collecting the distinct roots is what lets a reader see the *shape* of what was
  // interrupted (one tree half-finished, or five unrelated runs) without trusting any live process's
  // account of its own children, which is precisely the account a forced exit destroys.
  std::set<std::string> roots;
  for (const auto& run : *outstanding) {
    ++remaining.non_terminal_runs_;
    if (const auto retention = classify_run_retention(run.status_); retention && *retention == run_retention::parked) {
      ++remaining.parked_runs_;
    }
    roots.insert(run.root_run_id_.empty() ? run.id_ : run.root_run_id_);
  }
  for (const auto& root : roots) {
    if (remaining.root_run_ids_.size() >= max_reported_roots) {
      break;
    }
    remaining.root_run_ids_.push_back(root);
  }

  // `max_reported_roots + 1` rather than the cap: asking for one more than can be reported is what
  // makes a truncated list distinguishable from an exact one, and reconciliation counts are read
  // from the durable table rather than inferred from run status.
  const auto reconciling = activities.activities_requiring_reconciliation(max_reported_roots + 1U);
  if (!reconciling) {
    return std::unexpected(bounded(std::string(reconciling.error().message()), max_diagnostic_bytes));
  }
  remaining.reconciliation_required_ = reconciling->size();

  remaining.observed_ = true;
  return remaining;
}

// ---------------------------------------------------------------------------
// The independent process deadline
// ---------------------------------------------------------------------------

force_deadline_watchdog::~force_deadline_watchdog() {
  disarm();
  if (_thread.joinable()) {
    _thread.join();
  }
}

auto force_deadline_watchdog::arm(std::chrono::milliseconds after, std::function<void()> force_terminate)
    -> std::expected<void, std::string> {
  if (_state) {
    return std::unexpected("the force deadline is already armed");
  }
  if (!force_terminate) {
    // Reported rather than defaulted. A watchdog with no way to end the process bounds nothing, and
    // a composition that forgot one must see that in its report instead of believing it is covered.
    return std::unexpected("shutdown supplied no force-terminate action; the process deadline is not enforced");
  }

  auto state              = std::make_shared<shared_state>();
  state->deadline_        = std::chrono::steady_clock::now() + after;
  state->force_terminate_ = std::move(force_terminate);

  // The thread captures the state block by value, so nothing it touches can be destroyed under it --
  // the same ownership argument `admission_gate` uses for its leases, for the same reason. It
  // captures no `this`, so the watchdog object itself is not reachable from the running deadline.
  _thread = std::thread([state] {
    std::function<void()> fire;
    {
      std::unique_lock lock(state->mutex_);
      // The predicate wakes only on an explicit disarm. A spurious wake re-waits against the same
      // absolute deadline, so the bound is a point in time rather than a duration that a scheduling
      // hiccup can extend.
      if (state->wake_.wait_until(lock, state->deadline_, [&state] { return state->disarmed_; })) {
        return; // disarmed before the deadline
      }
      if (state->disarmed_) {
        return;
      }
      state->fired_ = true;
      // The action is copied out and invoked with the lock *released*. Holding it across a call that
      // never returns -- which `_exit` does not -- would leave `fired()` and `disarm()` blocked
      // forever on a process that is already ending, turning a diagnostic into a hang.
      fire = state->force_terminate_;
    }
    if (fire) {
      fire();
    }
  });
  _state  = std::move(state);
  return {};
}

void force_deadline_watchdog::disarm() {
  if (!_state) {
    return;
  }
  {
    const std::lock_guard lock(_state->mutex_);
    _state->disarmed_ = true;
  }
  _state->wake_.notify_all();
}

auto force_deadline_watchdog::pending() const -> bool {
  if (!_state) {
    return false;
  }
  const std::lock_guard lock(_state->mutex_);
  return !_state->disarmed_ && !_state->fired_;
}

auto force_deadline_watchdog::fired() const -> bool {
  if (!_state) {
    return false;
  }
  const std::lock_guard lock(_state->mutex_);
  return _state->fired_;
}

auto force_deadline_watchdog::wait_for_fire(std::chrono::milliseconds bound) const -> bool {
  if (!_state) {
    return false;
  }
  const auto until = std::chrono::steady_clock::now() + bound;
  // Polling rather than sharing the watchdog's own condition variable: the thread signals nothing on
  // the firing path (it is about to end the process), and giving it a post-fire notify solely for a
  // test seam would add a wake to production's most delicate moment to serve nobody.
  while (std::chrono::steady_clock::now() < until) {
    if (fired()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return fired();
}

// ---------------------------------------------------------------------------
// The bounded sequence
// ---------------------------------------------------------------------------

auto shutdown_outcome_name(shutdown_outcome outcome) -> std::string_view {
  switch (outcome) {
  case shutdown_outcome::drained:
    return "drained";
  case shutdown_outcome::forced:
    return "forced";
  }
  return "forced";
}

auto shutdown_host(admission_gate& gate, host_session session, const std::filesystem::path& endpoint_path,
                   const shutdown_hooks& hooks, const shutdown_policy& policy, force_deadline_watchdog& watchdog)
    -> shutdown_report {
  shutdown_report report;

  // Accumulated and joined at the end with an even share of the cap, exactly as `retire_host` does:
  // a failure to arm the watchdog must not be able to hide a failure to retract behind it.
  std::vector<std::string> diagnostics;
  const auto               note = [&diagnostics](std::string diagnostic) { diagnostics.push_back(std::move(diagnostic)); };

  // 1. Arm the process deadline first. Every step below -- including the caller's own stop request,
  //    which may call straight into a handler that never returns -- is inside it. A watchdog armed
  //    after the drain would not be armed at all in the one case it exists for.
  if (auto armed = watchdog.arm(policy.graceful_ + policy.force_grace_, hooks.force_terminate_); armed) {
    report.watchdog_armed_ = true;
  } else {
    note(std::move(armed.error()));
  }

  // 2. Ask. Cancellation of a native in-process handler is cooperative; this moves the durable fence
  //    that stops a late handler from starting anything *new* -- a cancelled activity refuses a
  //    fresh intent or checkpoint on ADR-0046's terminal-status test while still committing the
  //    terminal evidence of what already ran -- and it is the only thing that gives the drain below
  //    a reason to end. It moves neither generation, so that late record publishes `admitted`, not
  //    `documentary`; see ADR-0051 and `shutdown_hooks::request_stop_`.
  if (hooks.request_stop_) {
    hooks.request_stop_();
    report.stop_requested_ = true;
  } else {
    note("shutdown requested no cooperative stop; the graceful deadline waits on nothing");
  }

  // 3. Wait, bounded.
  report.drain_ = gate.drain_for(policy.graceful_);
  // Derived, never assigned from anywhere else: this is the single line that makes "bounded
  // termination does not claim success" structural rather than remembered.
  report.outcome_ = report.drain_.outcome_ == drain_outcome::quiesced ? shutdown_outcome::drained : shutdown_outcome::forced;

  // 4. Re-observe what is being left behind. Read after the drain rather than before it, so the
  //    window ADR-0050 leaves between the retirement decision and the drain is *reported* even
  //    though, for an explicit shutdown, it cannot be reversed.
  if (hooks.observe_unresolved_) {
    if (auto remaining = hooks.observe_unresolved_(); remaining) {
      report.unresolved_ = std::move(*remaining);
    } else {
      report.unresolved_.detail_ = bounded(std::move(remaining.error()), max_diagnostic_bytes);
      note("shutdown could not re-observe durable work; what remains is unknown");
    }
  } else {
    note("shutdown had no durable observation hook; what remains is unknown");
  }

  if (report.outcome_ == shutdown_outcome::drained) {
    // 5a. Nothing this host admitted is still running, so the audited ordering is safe to run in
    //     full. `retire_host` begins with its own unbounded drain, which is a no-op here: the gate
    //     is already `draining` with nothing in flight.
    report.retirement_ = retire_host(gate, std::move(session), endpoint_path,
                                     retirement_hooks{.stop_serving_ = hooks.stop_serving_, .terminate_ = hooks.terminate_});
    report.retracted_  = report.retirement_.retracted_;
    if (!report.retirement_.detail_.empty()) {
      note(report.retirement_.detail_);
    }
    // The process is ending on this path through the caller's own terminator, so the deadline has
    // nothing left to bound. Disarm before returning so a successful shutdown leaves no thread.
    watchdog.disarm();
    report.watchdog_armed_ = false;
  } else {
    // 5b. A handler is still executing. Retract -- which touches only the filesystem -- so no
    //     further caller joins a host that is about to die, and then stop.
    if (auto retracted = retract_endpoint_record(endpoint_path); retracted) {
      report.retracted_ = true;
    } else {
      note(std::move(retracted.error()));
    }
    note(std::format("shutdown did not drain within {}ms; {} submissions and {} durable writes were still in flight",
                     policy.graceful_.count(), report.drain_.submissions_, report.drain_.writes_));

    // The session is deliberately retained rather than released. Taking it by value is what makes
    // `retire_host`'s ordering unreversible, and here that same by-value ownership is the hazard:
    // returning from this function would run `~startup_lock` and free the claim while the socket is
    // still bound, publishing a free identity against a host that is still answering -- ADR-0049's
    // `indeterminate` state, which refuses to resolve itself. So the claim is handed past every
    // destructor this call would otherwise run, and the kernel frees it together with the socket
    // when the watchdog ends the process.
    //
    // Retained in a reachable static rather than through a discarded `new`. The effect on the claim
    // is identical, but an unreachable allocation is a genuine leak that LeakSanitizer is right to
    // report, and a sanitizer finding that must be explained away every time is a finding nobody
    // reads. This one is reachable, so it is not reported, and the static's own destructor releases
    // the claim if -- and only if -- the process ever *does* unwind normally, which is the correct
    // answer in that case too.
    //
    // `stop_serving_` and `terminate_` are not run for the same reason in the other direction: both
    // unwind objects an in-flight call may still be executing inside.
    static std::mutex                retained_mutex;
    static std::vector<host_session> retained_sessions;
    const std::lock_guard            retained(retained_mutex);
    retained_sessions.push_back(std::move(session));
  }

  if (!diagnostics.empty()) {
    constexpr std::size_t separator = 2;
    const auto            share     = (max_diagnostic_bytes - separator * (diagnostics.size() - 1)) / diagnostics.size();
    for (auto& diagnostic : diagnostics) {
      diagnostic = bounded(std::move(diagnostic), share);
      if (!report.detail_.empty()) {
        report.detail_ += "; ";
      }
      report.detail_ += diagnostic;
    }
  }
  report.detail_ = bounded(std::move(report.detail_), max_diagnostic_bytes);
  return report;
}

} // namespace centurion::host
