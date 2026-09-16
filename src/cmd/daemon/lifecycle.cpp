/**
 * @file
 * @brief Implements the composed host lifecycle (ADR-0053, task 6740).
 * @see lifecycle.cppm
 */
module centurion.daemon.lifecycle;

import centurion.config;
import centurion.daemon;
import centurion.host;
import etc.log;
import centurion.store;
import std;

namespace centurion::daemon {

namespace {

/** @brief Cap on a diagnostic this module composes itself; host diagnostics are already bounded. */
constexpr std::size_t max_detail_bytes = 240U;

auto truncated(std::string text) -> std::string {
  if (text.size() <= max_detail_bytes) {
    return text;
  }
  text.resize(max_detail_bytes);
  return text;
}

} // namespace

auto lifecycle_exit_name(lifecycle_exit exit) -> std::string_view {
  switch (exit) {
  case lifecycle_exit::stop_requested:
    return "stop-requested";
  case lifecycle_exit::supervisors_terminal:
    return "supervisors-terminal";
  case lifecycle_exit::idle_retirement:
    return "idle-retirement";
  }
  return "unknown";
}

/**
 * @brief Everything one composed lifecycle owns.
 *
 * The three lifecycle objects are held by `std::shared_ptr` rather than by value because each is
 * shared with something that may outlive this object: the registry with every issued hold and with
 * the runtime's liveness surface, the gate with every issued lease, and the watchdog with the
 * process deadline itself on the forced shutdown path.
 */
class host_lifecycle::state {
public:
  lifecycle_options                              options_;
  host::host_identity                            identity_;
  host::host_paths                               paths_;
  std::shared_ptr<host::liveness_registry>       registry_;
  std::shared_ptr<host::admission_gate>          gate_;
  std::shared_ptr<host::force_deadline_watchdog> watchdog_;
  std::shared_ptr<liveness_holds>                holds_;
  std::optional<liveness_hold_table>             derived_holds_;
  /**
   * @brief Per-run history cursor the reconcile scan last read, so an unchanged run is not re-read.
   *
   * `last_event_sequence_` is monotonic per run and appears in the projection `non_terminal_runs`
   * already returns, so this costs nothing to consult and saves a full `events()` read per parked
   * run per poll interval.
   */
  liveness_journal_cursors                             journal_cursors_;
  std::optional<host::host_session>                    session_;
  host::host_endpoint_record                           record_{};
  host::bootstrap_role                                 role_{host::bootstrap_role::owner};
  std::optional<std::chrono::steady_clock::time_point> idle_since_;
};

host_lifecycle::host_lifecycle(std::unique_ptr<state> composed) : _state(std::move(composed)) {
}

host_lifecycle::~host_lifecycle() = default;

auto host_lifecycle::create(lifecycle_options options) -> std::expected<std::unique_ptr<host_lifecycle>, std::string> {
  if (options.database_path_.empty()) {
    return std::unexpected("host lifecycle requires a database path to derive its identity from");
  }
  if (options.idle_grace_ < std::chrono::milliseconds::zero()) {
    return std::unexpected("host lifecycle idle grace must not be negative");
  }
  if (options.poll_interval_ <= std::chrono::milliseconds::zero()) {
    return std::unexpected("host lifecycle poll interval must be positive");
  }

  // Required-hold names are validated here, at the site that configures them, on exactly the
  // charset a composed key's components are validated against (task 6751). Two things follow. An
  // ill-formed name is refused where someone can fix it, rather than surfacing later as a hold the
  // gate waits forever for; and no required hold can contain the key separator, so it cannot be
  // reported under a run id that does not exist. The parse is independently hardened with a
  // structural marker, so neither half depends on the other being remembered.
  for (const auto& name : options.required_holds_) {
    if (auto checked = validate_liveness_component(name, "required hold", max_liveness_label_bytes); !checked) {
      return std::unexpected(std::move(checked.error()));
    }
  }

  auto composed       = std::make_unique<state>();
  composed->options_  = std::move(options);
  composed->identity_ = host::host_identity{.protocol_version_ = std::string(host::canonical_protocol_version),
                                            .state_digest_     = host::canonical_state_digest(composed->options_.database_path_),
                                            .profile_fingerprint_ = composed->options_.profile_fingerprint_};
  composed->paths_    = host::resolve_host_paths(composed->options_.layout_, composed->identity_);
  composed->registry_ = std::make_shared<host::liveness_registry>();
  composed->gate_     = std::make_shared<host::admission_gate>(composed->options_.required_holds_);
  composed->watchdog_ = std::make_shared<host::force_deadline_watchdog>();
  // The runtime consumes a *share* of the registry, never a reference to it (Planar decision 1094).
  // `liveness_holds`'s duck-typed constructor is what lets that share cross into
  // `centurion::runtime` without the runtime naming a host type or acquiring a link edge.
  composed->holds_ = std::make_shared<liveness_holds>(composed->registry_);
  composed->derived_holds_.emplace(composed->holds_);
  return std::unique_ptr<host_lifecycle>(new host_lifecycle(std::move(composed)));
}

auto host_lifecycle::holds() const -> const std::shared_ptr<liveness_holds>& {
  return _state->holds_;
}

auto host_lifecycle::admission() const -> admission_probe {
  // The closure captures a share of the gate, not the gate. A lease may legitimately outlive the
  // gate that issued it -- `admission_gate` guarantees that by having every lease share ownership of
  // its synchronization block -- and a probe that captured `this` would add a second, weaker
  // lifetime the listeners would have to respect.
  return [gate = _state->gate_] { return gate->admit(); };
}

auto host_lifecycle::quiescence() const -> quiescence_probe {
  return [gate = _state->gate_] { return gate->enter_write(); };
}

auto host_lifecycle::acquire_required(std::string name) -> std::expected<std::shared_ptr<void>, std::string> {
  if (auto checked = validate_liveness_component(name, "required hold", max_liveness_label_bytes); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  // Anchored exactly as the liveness surface anchors a composed hold: the erased token owns both
  // the hold and a share of the registry, so releasing it after every other share is gone releases
  // against a registry its own token is still keeping alive.
  struct anchored {
    std::shared_ptr<host::liveness_registry> registry_;
    host::liveness_hold                      hold_;
  };
  return std::make_shared<anchored>(_state->registry_, _state->registry_->acquire(std::move(name)));
}

auto host_lifecycle::acquire(const host::host_launcher& launcher) -> std::expected<void, host::bootstrap_error> {
  const auto options = host::bootstrap_options{
      .layout_             = _state->options_.layout_,
      .requirement_        = host::host_requirement{.identity_ = _state->identity_, .catalog_digest_ = std::nullopt},
      .readiness_deadline_ = _state->options_.readiness_deadline_,
      // Published *and* applied. `applied_idle_grace` reads the value back off the record, so the
      // two cannot drift apart the way they did while `acquire_host` ignored this field entirely.
      .idle_retirement_ms_ = _state->options_.idle_grace_.count(),
  };
  auto session = host::acquire_host(options, launcher);
  if (!session) {
    return std::unexpected(std::move(session.error()));
  }
  _state->role_    = session->role_;
  _state->record_  = session->record_;
  _state->session_ = std::move(*session);
  return {};
}

auto host_lifecycle::role() const -> host::bootstrap_role {
  return _state->role_;
}

auto host_lifecycle::record() const -> const host::host_endpoint_record& {
  return _state->record_;
}

auto host_lifecycle::applied_idle_grace() const -> std::chrono::milliseconds {
  if (!_state->session_) {
    return _state->options_.idle_grace_;
  }
  return std::chrono::milliseconds(_state->record_.idle_retirement_ms_);
}

auto host_lifecycle::open_admission() -> std::expected<void, std::string> {
  return _state->gate_->open(*_state->registry_);
}

auto host_lifecycle::open_admission(const runtime& engine) -> std::expected<void, std::string> {
  // Re-established first, and deliberately not gated on: a reconcile failure is reported and
  // admission opens anyway (Planar decision 1098). Refusing to open would turn a journal this host
  // could not read into a daemon that admits nothing, which is the failure mode "derived, not
  // required" exists to rule out.
  if (auto reconciled = reconcile_liveness(engine); !reconciled) {
    etc::log::warn("Could not re-establish Lua liveness holds before opening admission: {}", reconciled.error());
  } else if (*reconciled != 0U) {
    etc::log::info("Re-established {} Lua liveness hold(s) from durable history before opening admission", *reconciled);
  }
  return open_admission();
}

auto host_lifecycle::reconcile_liveness(const runtime& engine) -> std::expected<std::size_t, std::string> {
  std::expected<std::size_t, std::string> outcome =
      std::unexpected(std::string("runtime has no durable repositories to observe"));
  // The scan itself lives in `centurion.daemon` so that the tests exercising it run the shipped loop
  // rather than a copy. All this composition adds is the visitor that reaches the repositories.
  const auto visited =
      engine.observe_durable([&](const store::workflow_repository& workflows, const store::activity_repository&) {
        outcome = reconcile_liveness_from_history(workflows, *_state->derived_holds_, _state->journal_cursors_);
      });
  if (!visited) {
    return std::unexpected(std::string("runtime has no durable repositories to observe"));
  }
  return outcome;
}

auto host_lifecycle::derived_holds(std::string_view run_id) const -> std::vector<std::string> {
  return _state->derived_holds_ ? _state->derived_holds_->labels(run_id) : std::vector<std::string>{};
}

auto host_lifecycle::socket_target() const -> std::string {
  if (_state->options_.socket_path_.empty()) {
    return {};
  }
  return std::format("unix:{}", _state->options_.socket_path_.string());
}

auto host_lifecycle::poll_interval() const -> std::chrono::milliseconds {
  return _state->options_.poll_interval_;
}

auto host_lifecycle::state_now() const -> host::lifecycle_state {
  return _state->gate_->state();
}

auto host_lifecycle::classify(const runtime& engine, std::chrono::steady_clock::time_point now)
    -> std::expected<host::retirement_decision, std::string> {
  // Re-derived immediately before the count is read, so the hold a run took is in the registry by
  // the time the question "is anything holding this host" is asked. There is no window: the
  // reconcile and the read happen in this call, in this order, on this thread.
  if (auto reconciled = reconcile_liveness(engine); !reconciled) {
    return std::unexpected(std::move(reconciled.error()));
  }
  const auto volatile_evidence = host::retirement_evidence{
      .liveness_holds_     = _state->registry_->count(),
      .idle_grace_         = applied_idle_grace(),
      .shutdown_requested_ = false,
  };

  std::expected<host::retirement_evidence, std::string> observed =
      std::unexpected(std::string("runtime has no durable repositories to observe"));
  const auto visited =
      engine.observe_durable([&](const store::workflow_repository& workflows, const store::activity_repository& activities) {
        observed = host::observe_retirement_evidence(workflows, activities, volatile_evidence);
      });
  if (!visited) {
    return std::unexpected(std::string("runtime has no durable repositories to observe"));
  }
  if (!observed) {
    return std::unexpected(truncated(std::move(observed.error())));
  }

  // Ask twice, and let `classify_retirement` answer both times. With the grace erased the question
  // is "is this host safely idle at all", which is what the idle clock must be started and stopped
  // by; with the real grace it is the actual decision. Reimplementing the first question as a
  // hand-written conjunction here is precisely the rebuild Planar decision 1093 forbids, and it
  // would drift the day a conjunct is added.
  auto probe        = *observed;
  probe.idle_grace_ = std::chrono::milliseconds::zero();
  probe.idle_for_   = std::chrono::milliseconds::zero();
  if (host::classify_retirement(probe) != host::retirement_decision::retire) {
    _state->idle_since_.reset();
  } else if (!_state->idle_since_) {
    _state->idle_since_ = now;
  }

  auto evidence      = *observed;
  evidence.idle_for_ = _state->idle_since_ ? std::chrono::duration_cast<std::chrono::milliseconds>(now - *_state->idle_since_)
                                           : std::chrono::milliseconds::zero();
  return host::classify_retirement(evidence);
}

auto host_lifecycle::observe_unresolved(const runtime& engine) -> std::expected<host::unresolved_work, std::string> {
  std::expected<host::unresolved_work, std::string> observed =
      std::unexpected(std::string("runtime has no durable repositories to observe"));
  const auto visited =
      engine.observe_durable([&](const store::workflow_repository& workflows, const store::activity_repository& activities) {
        observed = host::observe_unresolved_work(workflows, activities);
      });
  if (!visited) {
    return std::unexpected(std::string("runtime has no durable repositories to observe"));
  }
  return observed;
}

auto host_lifecycle::shutdown(const host::shutdown_hooks& hooks) -> host::shutdown_report {
  if (!_state->session_) {
    return host::shutdown_report{.detail_ = "shutdown ran with no acquired host session"};
  }
  auto session = std::move(*_state->session_);
  _state->session_.reset();

  const auto policy =
      host::shutdown_policy{.graceful_ = _state->options_.graceful_, .force_grace_ = _state->options_.force_grace_};
  auto report =
      host::shutdown_host(*_state->gate_, std::move(session), _state->paths_.endpoint_, hooks, policy, *_state->watchdog_);

  if (report.outcome_ == host::shutdown_outcome::forced) {
    // `shutdown_host` leaves the deadline armed on this path deliberately: a handler is still
    // executing and the watchdog is the only thing that will end the process. Destroying this
    // object -- which unwinding `main` does -- would run `~force_deadline_watchdog`, which disarms
    // and joins, cancelling exactly the bound that was the point.
    //
    // Retained in a reachable static rather than through a discarded `new`, for the same reason
    // `shutdown_host` retains the session that way: an unreachable allocation is a genuine leak
    // that LeakSanitizer is right to report, and a finding that must be explained away every time
    // is a finding nobody reads.
    static std::mutex                                                  retained_mutex;
    static std::vector<std::shared_ptr<host::force_deadline_watchdog>> retained_watchdogs;
    const std::lock_guard                                              retained(retained_mutex);
    retained_watchdogs.push_back(_state->watchdog_);
  }
  return report;
}

} // namespace centurion::daemon
