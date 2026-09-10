/**
 * @file
 * @brief Implements host retirement: admission serialized against draining, integration liveness
 *        holds, and the idle-retirement decision (ADR-0050, task 6475).
 * @see retirement.cppm
 */
module centurion.host;

import centurion.store;
import std;

namespace centurion::host {

auto lifecycle_state_name(lifecycle_state state) -> std::string_view {
  switch (state) {
  case lifecycle_state::starting:
    return "starting";
  case lifecycle_state::accepting:
    return "accepting";
  case lifecycle_state::draining:
    return "draining";
  case lifecycle_state::stopped:
    return "stopped";
  }
  return "starting";
}

// ---------------------------------------------------------------------------
// Liveness holds
// ---------------------------------------------------------------------------

liveness_hold::liveness_hold(liveness_registry& registry, std::string name) : _registry(&registry), _name(std::move(name)) {
}

liveness_hold::~liveness_hold() {
  release();
}

liveness_hold::liveness_hold(liveness_hold&& other) noexcept
    : _registry(std::exchange(other._registry, nullptr)), _name(std::move(other._name)) {
  other._name.clear();
}

auto liveness_hold::operator=(liveness_hold&& other) noexcept -> liveness_hold& {
  if (this != &other) {
    release();
    _registry = std::exchange(other._registry, nullptr);
    _name     = std::move(other._name);
    other._name.clear();
  }
  return *this;
}

void liveness_hold::release() {
  if (_registry == nullptr) {
    return;
  }
  // The registry pointer is cleared *before* the count is dropped so a re-entrant release through a
  // moved-from copy cannot decrement twice.
  auto* registry = std::exchange(_registry, nullptr);
  registry->release(_name);
  _name.clear();
}

auto liveness_registry::acquire(std::string name) -> liveness_hold {
  {
    const std::lock_guard lock(_mutex);
    ++_holds[name];
  }
  return liveness_hold(*this, std::move(name));
}

void liveness_registry::release(std::string_view name) {
  const std::lock_guard lock(_mutex);
  const auto            entry = _holds.find(std::string(name));
  if (entry == _holds.end()) {
    return;
  }
  if (--entry->second == 0) {
    _holds.erase(entry);
  }
}

auto liveness_registry::count() const -> std::size_t {
  const std::lock_guard lock(_mutex);
  std::size_t           total = 0;
  for (const auto& [name, held] : _holds) {
    total += held;
  }
  return total;
}

auto liveness_registry::holds(std::string_view name) const -> bool {
  const std::lock_guard lock(_mutex);
  return _holds.contains(std::string(name));
}

auto liveness_registry::held_names() const -> std::vector<std::string> {
  const std::lock_guard    lock(_mutex);
  std::vector<std::string> names;
  names.reserve(_holds.size());
  for (const auto& [name, held] : _holds) {
    names.push_back(name);
  }
  return names;
}

// ---------------------------------------------------------------------------
// Admission gate
// ---------------------------------------------------------------------------

admission_gate::admission_gate(std::vector<std::string> required_holds) : _required_holds(std::move(required_holds)) {
  std::ranges::sort(_required_holds);
  const auto duplicates = std::ranges::unique(_required_holds);
  _required_holds.erase(duplicates.begin(), duplicates.end());
}

auto admission_gate::open(const liveness_registry& registry) -> std::expected<void, std::string> {
  // The hold check happens before the state moves, so a gate that is missing a required hold stays
  // in `starting` and admits nothing. A caller cannot re-order its hold re-establishment after this.
  std::vector<std::string> missing;
  for (const auto& required : _required_holds) {
    if (!registry.holds(required)) {
      missing.push_back(required);
    }
  }
  if (!missing.empty()) {
    std::string detail = "required liveness holds are not established:";
    for (const auto& name : missing) {
      detail += ' ';
      detail += name;
    }
    return std::unexpected(std::move(detail));
  }

  const std::lock_guard lock(_state->mutex_);
  if (_state->state_ != lifecycle_state::starting) {
    return std::unexpected(std::format("admission cannot open from {}", lifecycle_state_name(_state->state_)));
  }
  _state->state_ = lifecycle_state::accepting;
  return {};
}

auto admission_gate::state() const -> lifecycle_state {
  const std::lock_guard lock(_state->mutex_);
  return _state->state_;
}

auto admission_gate::admit() -> admission_lease {
  const std::lock_guard lock(_state->mutex_);
  if (_state->state_ != lifecycle_state::accepting) {
    return nullptr;
  }
  ++_state->in_flight_;
  // The lease is what `begin_drain` waits on. Two things about this deleter are load-bearing.
  //
  // It captures a `std::shared_ptr` to the state block rather than a pointer to the gate, so the
  // mutex, counter and condition variable it touches are alive for the whole of its own execution
  // no matter what happens to the gate. The alternative -- reaching back through the gate -- is a
  // use-after-free the moment two deleters overlap: the one that decrements 2 -> 1 can be preempted
  // mid-body while the one that decrements 1 -> 0 releases the drainer, whose owner then destroys
  // the gate out from under the first. The captured reference is dropped only when the lease's
  // control block is destroyed, which is strictly after this body returns.
  //
  // And `notify_all` runs *under* the lock. It is safe outside it now that the block is shared, but
  // keeping it inside leaves no version of this that depends on that reasoning, and drain is a
  // once-per-host operation so the woken waiter's extra hand-off costs nothing.
  //
  // Erasing the type is deliberate: the admission path in `run_service` holds one of these without
  // linking this library.
  return admission_lease(static_cast<void*>(_state.get()), [state = _state](void*) {
    const std::lock_guard released(state->mutex_);
    --state->in_flight_;
    state->quiesced_.notify_all();
  });
}

auto admission_gate::enter_write() -> quiescence_lease {
  const std::lock_guard lock(_state->mutex_);
  if (_state->state_ != lifecycle_state::accepting) {
    return nullptr;
  }
  ++_state->writes_in_flight_;
  // The same shared-state capture as `admit`, for the same reason: the deleter must not reach back
  // through a gate whose owner may already have destroyed it after the drainer it released returned.
  return quiescence_lease(static_cast<void*>(_state.get()), [state = _state](void*) {
    const std::lock_guard released(state->mutex_);
    --state->writes_in_flight_;
    state->quiesced_.notify_all();
  });
}

auto drain_outcome_name(drain_outcome outcome) -> std::string_view {
  switch (outcome) {
  case drain_outcome::quiesced:
    return "quiesced";
  case drain_outcome::timed_out:
    return "timed_out";
  }
  return "timed_out";
}

auto admission_gate::drain_for(std::chrono::milliseconds bound) -> drain_result {
  std::unique_lock lock(_state->mutex_);
  if (_state->state_ != lifecycle_state::stopped) {
    // Identical to `begin_drain` up to this line: the state moves under the same lock that issues
    // leases, so admission is totally ordered against the transition whether the wait that follows
    // is bounded or not. Only the *waiting* differs.
    _state->state_ = lifecycle_state::draining;
  }
  const auto quiet = [state = _state.get()] { return state->in_flight_ == 0 && state->writes_in_flight_ == 0; };
  // `wait_for` with a predicate re-checks the predicate once more after the bound elapses, so a
  // lease released in the final scheduling window still reports `quiesced` rather than being lost to
  // a spurious timeout. A non-positive bound therefore reports what is in flight *now* without
  // waiting, which is what makes a zero graceful deadline a legal, meaningful policy.
  if (_state->quiesced_.wait_for(lock, bound, quiet)) {
    return drain_result{.outcome_ = drain_outcome::quiesced, .submissions_ = 0, .writes_ = 0};
  }
  // Read under the same lock the wait released, so the counts reported are the ones that were true
  // at the moment this gave up rather than a second, racier observation afterwards. Nothing is
  // stopped, cleared, or destroyed here: the leases are still outstanding and the gate is still
  // `draining`, so a caller may wait again and the work itself is untouched.
  return drain_result{
      .outcome_     = drain_outcome::timed_out,
      .submissions_ = _state->in_flight_,
      .writes_      = _state->writes_in_flight_,
  };
}

void admission_gate::begin_drain() {
  std::unique_lock lock(_state->mutex_);
  if (_state->state_ == lifecycle_state::stopped) {
    return;
  }
  // Moving the state and observing the in-flight count happen under one lock, so every submission is
  // decided against this transition rather than racing it: a lease already issued is counted here
  // and waited for, and a submission that has not yet taken one cannot take one after this line.
  _state->state_ = lifecycle_state::draining;
  _state->quiesced_.wait(lock, [state = _state.get()] { return state->in_flight_ == 0 && state->writes_in_flight_ == 0; });
}

void admission_gate::stop() {
  const std::lock_guard lock(_state->mutex_);
  _state->state_ = lifecycle_state::stopped;
}

auto admission_gate::in_flight() const -> std::size_t {
  const std::lock_guard lock(_state->mutex_);
  return _state->in_flight_;
}

auto admission_gate::writes_in_flight() const -> std::size_t {
  const std::lock_guard lock(_state->mutex_);
  return _state->writes_in_flight_;
}

// ---------------------------------------------------------------------------
// Idle retirement decision
// ---------------------------------------------------------------------------

auto retirement_decision_name(retirement_decision decision) -> std::string_view {
  switch (decision) {
  case retirement_decision::retire:
    return "retire";
  case retirement_decision::active_work:
    return "active_work";
  case retirement_decision::armed_timer:
    return "armed_timer";
  case retirement_decision::liveness_held:
    return "liveness_held";
  case retirement_decision::within_grace:
    return "within_grace";
  }
  return "retire";
}

auto classify_retirement(const retirement_evidence& evidence) -> retirement_decision {
  // An explicit shutdown proceeds through every hold. A hold that could veto one would let a single
  // integration strand a host that its operator has asked to stop.
  if (evidence.shutdown_requested_) {
    return retirement_decision::retire;
  }
  if (evidence.runnable_work_ || evidence.reconciliation_pending_) {
    return retirement_decision::active_work;
  }
  if (evidence.armed_timer_) {
    return retirement_decision::armed_timer;
  }
  if (evidence.liveness_holds_ > 0) {
    return retirement_decision::liveness_held;
  }
  // Last, never first. A zero grace therefore still passes through every conjunct above, which is
  // what makes "zero idle grace retires only after safe idle" structural.
  if (evidence.idle_for_ < evidence.idle_grace_) {
    return retirement_decision::within_grace;
  }
  // `parked_interactions_` is deliberately never consulted: durably parked work with no liveness
  // hold survives retirement and a later answer resumes it on whichever host is running then.
  return retirement_decision::retire;
}

auto classify_run_retention(store::run_status status) -> std::optional<run_retention> {
  switch (status) {
  case store::run_status::pending:
  case store::run_status::runnable:
  case store::run_status::running:
  case store::run_status::waiting_activity:
  case store::run_status::suspended:
    return run_retention::active;
  case store::run_status::waiting_retry:
    return run_retention::timer;
  case store::run_status::waiting_user:
  case store::run_status::paused:
    return run_retention::parked;
  case store::run_status::completed:
  case store::run_status::failed:
  case store::run_status::cancelled:
  case store::run_status::nondeterministic:
    return std::nullopt;
  }
  return std::nullopt;
}

auto observe_retirement_evidence(const store::workflow_repository& repository, const store::activity_repository& activities,
                                 const retirement_evidence& volatile_evidence)
    -> std::expected<retirement_evidence, std::string> {
  auto evidence                    = volatile_evidence;
  evidence.runnable_work_          = false;
  evidence.armed_timer_            = false;
  evidence.parked_interactions_    = false;
  evidence.reconciliation_pending_ = false;

  // Only non-terminal runs are read. Completed history is never presented to the decision, so it
  // cannot retain a host even if the decision were wrong about what retains one.
  const auto outstanding = repository.non_terminal_runs();
  if (!outstanding) {
    return std::unexpected(std::string(outstanding.error().message()));
  }
  for (const auto& run : *outstanding) {
    const auto retention = classify_run_retention(run.status_);
    if (!retention) {
      continue;
    }
    switch (*retention) {
    case run_retention::active:
      evidence.runnable_work_ = true;
      break;
    case run_retention::timer:
      evidence.armed_timer_ = true;
      break;
    case run_retention::parked:
      evidence.parked_interactions_ = true;
      break;
    }
  }

  const auto reconciling = activities.activities_requiring_reconciliation(1);
  if (!reconciling) {
    return std::unexpected(std::string(reconciling.error().message()));
  }
  evidence.reconciliation_pending_ = !reconciling->empty();
  return evidence;
}

// ---------------------------------------------------------------------------
// Retirement sequence (declared in host.cppm; it needs `host_session`)
// ---------------------------------------------------------------------------

auto retire_host(admission_gate& gate, host_session session, const std::filesystem::path& endpoint_path,
                 const retirement_hooks& hooks) -> retirement_report {
  retirement_report report;

  // Diagnostics are collected and joined at the end rather than written first-writer-wins. The
  // optional steps below fail independently, and keeping only the first hid the second behind it: a
  // retirement whose retraction failed *and* whose composition supplied no stop-serving hook said
  // nothing at all about a socket that is still answering, which is the one fact an operator most
  // needs.
  std::vector<std::string> diagnostics;
  const auto               note = [&diagnostics](std::string diagnostic) { diagnostics.push_back(std::move(diagnostic)); };

  // 1. Stop admitting and wait for every already-admitted submission to finish. Returning from this
  //    is what makes the retraction below safe: no *admitted submission* is still in flight behind
  //    it. Deliberately not "no durable write": leases are taken on the new-submission path only,
  //    so resumes, interaction answers, run control, console starts and bundle installs are not
  //    waited for here (task 6476 owns bounding those).
  gate.begin_drain();
  report.steps_.push_back(retirement_step::drained);

  // 2. Retract before releasing ownership (ADR-0049). The reverse order leaves a record naming a
  //    live process against a free lock, which is the `indeterminate_owner` state that refuses to
  //    resolve itself.
  //
  //    `steps_` is documented as the steps that were *performed*, so each optional step is recorded
  //    only where it actually ran -- matching `terminated` below, which was already conditional.
  //    A report that listed a retraction which failed is worse than no report: shutdown reporting
  //    built on it (task 6476) would read a clean sequence off a host that never retracted.
  if (auto retracted = retract_endpoint_record(endpoint_path); retracted) {
    report.retracted_ = true;
    report.steps_.push_back(retirement_step::retracted);
  } else {
    note(std::move(retracted.error()));
  }

  // 3. Unbind the socket while the lock is still held, so the identity is never free at a moment
  //    when this host is still answering on the path a replacement will bind.
  if (hooks.stop_serving_) {
    hooks.stop_serving_();
    report.stopped_serving_ = true;
    report.steps_.push_back(retirement_step::stopped_serving);
  } else {
    note("retirement had no stop-serving hook; the socket may still answer");
  }

  gate.stop();

  // 4. Release the identity. The session is held by value, so this happens here and cannot be
  //    reordered ahead of the retraction by anything a caller writes.
  session.ownership_.release();
  report.ownership_released_ = true;
  report.steps_.push_back(retirement_step::released_ownership);

  // 5. End the process. A host that stops serving and does not exit is the failure ADR-0049 names;
  //    ownership is already released above so the identity is not stranded either way, but a
  //    composition that supplied no terminator is reported rather than tolerated silently.
  if (hooks.terminate_) {
    hooks.terminate_();
    report.terminated_ = true;
    report.steps_.push_back(retirement_step::terminated);
  } else {
    note("retirement had no terminate hook; the process did not exit");
  }

  // The byte cap is shared evenly across whatever failed, not spent first-come. A retraction
  // failure names a filesystem path whose length is not this library's to bound, and letting it
  // consume the whole budget truncated away the fixed-size "the socket may still answer" warning --
  // reintroducing, one level down, exactly the masking the accumulation above removes. Every
  // diagnostic therefore gets a guaranteed share, and the total still cannot be grown by its input.
  if (!diagnostics.empty()) {
    constexpr std::size_t separator = 2;
    const auto            share     = (max_diagnostic_bytes - separator * (diagnostics.size() - 1)) / diagnostics.size();
    for (auto& diagnostic : diagnostics) {
      // A retraction failure names a filesystem path, which is not required to be ASCII, so the
      // cut must never split a UTF-8 sequence -- `bounded` is shared with `host.cpp` for exactly
      // this.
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
