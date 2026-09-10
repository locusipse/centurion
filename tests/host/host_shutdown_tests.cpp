/**
 * @file
 * @brief Verifies bounded shutdown: a graceful drain deadline the shutting-down thread enforces, a
 *        process deadline an independent watchdog enforces, and a report that claims nothing the
 *        sequence did not achieve (ADR-0051, task 6476).
 *
 * Three claims here are the ones this suite could most easily *look* like it is making without
 * making them, so each carries a negative control that fails when the mechanism is removed.
 *
 * The first is that bounded termination does not claim success. A report that says `forced` proves
 * nothing on its own -- a constant would say the same -- so the timeout arm asserts the drain was
 * genuinely still blocked at the moment the report was produced (the lease is released only by the
 * test thread, *after* the assertions), and the control arm runs the identical sequence with the
 * lease released in time and requires `drained`. A `forced` that could not also be `drained` would
 * be measuring nothing.
 *
 * The second is that the watchdog is independent of a blocked runtime executor. A watchdog that
 * fires in a quiet test proves only that a timer works. Here a stand-in executor thread is parked
 * inside a handler that never yields for the whole test, every shutdown step runs on top of that,
 * and the fire is asserted *while the executor is still blocked* -- the handler is released only
 * after. The control arm disarms the watchdog under the identical block and requires that it does
 * not fire within a bound several times the deadline.
 *
 * The third is that forced termination destroys no live handler object. That is asserted on a
 * sentinel whose destructor sets a flag, checked while the handler is still executing, because the
 * end state of "destroyed after the handler returned" and "never destroyed" is otherwise identical.
 *
 * @see docs/adr/0051-bounded-shutdown-and-the-independent-force-deadline.md
 * @see docs/adr/0050-host-retirement-and-admission-drain-serialization.md
 * @see docs/adr/0049-on-demand-shared-host-ownership.md
 */
#include <catch2/catch_test_macros.hpp>

import centurion.config;
import centurion.crypto;
import centurion.host;
import centurion.store;
import std;

namespace {

namespace ch = centurion::host;
namespace st = centurion::store;

/** A temporary directory removed with the test. */
class shutdown_workspace {
  std::filesystem::path _path;

public:
  explicit shutdown_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-shutdown-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~shutdown_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  shutdown_workspace(const shutdown_workspace&)                    = delete;
  auto operator=(const shutdown_workspace&) -> shutdown_workspace& = delete;
  shutdown_workspace(shutdown_workspace&&)                         = delete;
  auto operator=(shutdown_workspace&&) -> shutdown_workspace&      = delete;

  [[nodiscard]] auto path() const noexcept -> const std::filesystem::path& {
    return _path;
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }

  [[nodiscard]] auto layout() const -> centurion::config::paths {
    const auto resolved = centurion::config::resolve_paths(_path);
    REQUIRE(resolved.has_value());
    return *resolved;
  }
};

constexpr auto at(std::int64_t offset) -> st::timestamp {
  return st::timestamp(std::chrono::milliseconds(1'793'000'000'000 + offset));
}

auto uuid(std::uint64_t value) -> std::string {
  return std::format("019f2000-0000-7000-8000-{:012x}", value);
}

auto open_migrated(const std::filesystem::path& path) -> st::database {
  auto connection = st::database::open(st::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  auto migrations = st::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(*connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  return std::move(*connection);
}

/** @brief Drive a definition and a run to `running` so an activity can be scheduled against it. */
auto prepare_run(st::workflow_repository& workflows, std::uint64_t seed, std::optional<std::string> parent) -> std::string {
  const auto run_id = uuid(seed);
  // Definition insertion is per-workspace rather than per-root: a scenario that needs several
  // unrelated root runs in one database reuses the first root's definition instead of failing on
  // its identity.
  auto existing = workflows.definition(uuid(0x40));
  REQUIRE(existing.has_value());
  if (!parent && !existing->has_value()) {
    REQUIRE(workflows
                .insert_definition(st::workflow_definition{
                    .id_                    = uuid(0x40),
                    .name_                  = "host-shutdown-tests",
                    .version_               = 1,
                    .source_                = "return activity.run()\n",
                    .source_sha256_         = std::string(64, 'c'),
                    .lua_version_           = "5.5",
                    .engine_version_        = "1",
                    .capabilities_json_     = "{}",
                    .default_policy_json_   = "{}",
                    .origin_                = st::workflow_origin::builtin,
                    .created_by_session_id_ = std::nullopt,
                    .created_at_            = at(0),
                })
                .has_value());
  }
  auto created = workflows.create_run(st::new_workflow_run{
      .id_                    = run_id,
      .definition_id_         = uuid(0x40),
      .parent_run_id_         = parent,
      .root_run_id_           = parent,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = parent ? std::optional<std::string>("child-command") : std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = uuid(seed + 1),
      .correlation_id_        = run_id,
      .started_payload_json_  = "{}",
      .created_at_            = at(1),
  });
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
  const auto advance = [&](st::run_status from, st::run_status to, std::uint64_t sequence, std::uint64_t event) {
    REQUIRE(workflows
                .transition_run(st::run_transition{
                    .run_id_             = run_id,
                    .expected_status_    = from,
                    .expected_sequence_  = sequence,
                    .target_status_      = to,
                    .result_json_        = std::nullopt,
                    .error_json_         = std::nullopt,
                    .event_id_           = uuid(event),
                    .event_type_         = "workflow.status_changed",
                    .command_key_        = std::nullopt,
                    .activity_id_        = std::nullopt,
                    .causation_event_id_ = std::nullopt,
                    .correlation_id_     = run_id,
                    .payload_json_       = "{}",
                    .created_at_         = at(2),
                })
                .has_value());
  };
  advance(st::run_status::pending, st::run_status::runnable, 1, seed + 2);
  advance(st::run_status::runnable, st::run_status::running, 2, seed + 3);
  return run_id;
}

auto schedule_effectful(st::activity_repository& activities, const std::string& run_id, std::uint64_t seed) -> st::activity {
  auto scheduled = activities.schedule(st::schedule_activity_request{
      .id_                         = uuid(seed),
      .run_id_                     = run_id,
      .command_key_                = "command-1",
      .activity_type_              = "acme.spawn",
      .effect_                     = st::activity_effect::at_most_once,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = R"json({"value":1})json",
      .input_sha256_               = std::string(64, 'd'),
      .retry_policy_json_          = R"json({"max_attempts":3})json",
      .timeout_at_                 = std::nullopt,
      .expected_run_status_        = st::run_status::running,
      .expected_run_sequence_      = 3,
      .event_id_                   = uuid(seed + 1),
      .correlation_id_             = run_id,
      .event_payload_json_         = R"json({"schema_version":1})json",
      .created_at_                 = at(3),
      .contract_id_                = std::nullopt,
  });
  INFO((scheduled.has_value() ? std::string_view{} : scheduled.error().message()));
  REQUIRE(scheduled.has_value());
  return std::move(*scheduled);
}

auto claim_attempt(st::activity_repository& activities, std::uint64_t attempt_seed) -> st::activity_claim {
  auto claimed = activities.claim_next(st::claim_activity_request{
      .worker_id_        = "shutdown-worker",
      .attempt_id_       = uuid(attempt_seed),
      .now_              = at(10),
      .lease_expires_at_ = at(600'000),
  });
  INFO((claimed.has_value() ? std::string_view{} : claimed.error().message()));
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  return std::move(**claimed);
}

/** @brief A publication carrying the fence its publisher believed it held. */
auto publication(std::uint64_t record_id, const st::activity_claim& claim, std::string operation_key, st::effect_record_kind kind,
                 std::string content_json, bool terminal, std::int64_t at_offset) -> st::publish_effect_record_request {
  return st::publish_effect_record_request{
      .id_                               = uuid(record_id),
      .activity_id_                      = claim.activity_.id_,
      .attempt_id_                       = claim.attempt_.id_,
      .operation_key_                    = std::move(operation_key),
      .kind_                             = kind,
      .content_json_                     = content_json,
      .content_sha256_                   = centurion::crypto::sha256_hex(content_json),
      .expected_cancellation_generation_ = claim.activity_.cancellation_generation_,
      .expected_lease_generation_        = claim.attempt_.lease_generation_,
      .terminal_                         = terminal,
      .process_identity_                 = std::nullopt,
      .staged_object_key_                = std::nullopt,
      .published_at_                     = at(at_offset),
  };
}

/** @brief An opened, published host identity with its startup lock held. */
struct owned_host {
  ch::host_identity        identity_;
  ch::host_paths           paths_;
  ch::host_endpoint_record record_;
  ch::host_session         session_;
};

auto own_host(const centurion::config::paths& layout, std::string_view instance) -> owned_host {
  std::filesystem::create_directories(layout.runtime_);
  const auto identity = ch::host_identity{.protocol_version_    = std::string(ch::canonical_protocol_version),
                                          .state_digest_        = std::string(64, 'd'),
                                          .profile_fingerprint_ = "fingerprint"};
  const auto paths    = ch::resolve_host_paths(layout, identity);

  auto lock = ch::acquire_startup_lock(paths.lock_);
  INFO((lock.has_value() ? std::string_view{} : lock.error()));
  REQUIRE(lock.has_value());
  REQUIRE(lock->has_value());

  ch::host_endpoint_record record;
  record.instance_id_    = std::string(instance);
  record.identity_       = identity;
  record.socket_target_  = "unix:/tmp/centurion-shutdown.sock";
  record.pid_            = 4242;
  record.catalog_digest_ = std::string(64, 'e');
  record.ready_at_ms_    = 1'700'000'000'000;
  REQUIRE(ch::publish_endpoint_record(paths.endpoint_, record).has_value());

  return owned_host{
      .identity_ = identity,
      .paths_    = paths,
      .record_   = record,
      .session_  = ch::host_session{.role_ = ch::bootstrap_role::owner, .record_ = record, .ownership_ = std::move(**lock)},
  };
}

/**
 * @brief A stand-in for a native handler that never yields, and for the runtime executor it blocks.
 *
 * Deliberately not a stop-token-aware sleeper: the whole premise of scenario 2677 is a handler that
 * *cannot* be made to return, so the only thing that releases this is the test itself, after the
 * assertions that depend on it still being blocked.
 */
class non_yielding_handler {
  std::mutex              _mutex;
  std::condition_variable _wake;
  bool                    _released{};
  bool                    _entered{};
  std::atomic_bool*       _destroyed{};
  std::thread             _executor;

public:
  explicit non_yielding_handler(std::atomic_bool* destroyed) : _destroyed(destroyed) {
    _executor = std::thread([this] {
      {
        const std::lock_guard lock(_mutex);
        _entered = true;
      }
      _wake.notify_all();
      std::unique_lock lock(_mutex);
      _wake.wait(lock, [this] { return _released; });
    });
    // Do not return until the executor is genuinely inside the handler, so a test that asserts
    // "the executor is blocked" is never asserting it before the block began.
    std::unique_lock lock(_mutex);
    _wake.wait(lock, [this] { return _entered; });
  }

  ~non_yielding_handler() {
    release();
    if (_executor.joinable()) {
      _executor.join();
    }
    if (_destroyed != nullptr) {
      _destroyed->store(true);
    }
  }

  non_yielding_handler(const non_yielding_handler&)                    = delete;
  auto operator=(const non_yielding_handler&) -> non_yielding_handler& = delete;
  non_yielding_handler(non_yielding_handler&&)                         = delete;
  auto operator=(non_yielding_handler&&) -> non_yielding_handler&      = delete;

  /** @brief Whether the stand-in executor thread is still parked inside the handler. */
  [[nodiscard]] auto executor_blocked() -> bool {
    const std::lock_guard lock(_mutex);
    return _entered && !_released;
  }

  void release() {
    {
      const std::lock_guard lock(_mutex);
      _released = true;
    }
    _wake.notify_all();
  }
};

} // namespace

// ---------------------------------------------------------------------------
// The bounded drain (SCN-2673)
// ---------------------------------------------------------------------------

TEST_CASE("a bounded drain reports what it could not wait out instead of waiting forever", "[host][shutdown][SCN-2673]") {
  ch::liveness_registry registry;
  ch::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  auto submission = gate.admit();
  REQUIRE(submission != nullptr);
  auto write = gate.enter_write();
  REQUIRE(write != nullptr);

  const auto refused = gate.drain_for(std::chrono::milliseconds{20});
  CHECK(refused.outcome_ == ch::drain_outcome::timed_out);
  // The counts are the host's own account of what it could not wait out, not a placeholder.
  CHECK(refused.submissions_ == 1U);
  CHECK(refused.writes_ == 1U);
  // Nothing was stopped, cleared, or assumed finished: both leases are still outstanding and the
  // gate is still draining, so the work itself is untouched.
  CHECK(gate.state() == ch::lifecycle_state::draining);
  CHECK(gate.in_flight() == 1U);
  CHECK(gate.writes_in_flight() == 1U);

  // Draining refuses both lease classes, which is what makes a second wait meaningful.
  CHECK(gate.admit() == nullptr);
  CHECK(gate.enter_write() == nullptr);

  submission.reset();
  const auto still_writing = gate.drain_for(std::chrono::milliseconds{20});
  CHECK(still_writing.outcome_ == ch::drain_outcome::timed_out);
  // The submission half quiesced and the durable-write half did not. If `begin_drain`'s scope had
  // merely been *read* more strongly rather than actually extended by a second lease class, this
  // would report `quiesced` and a shutdown would terminate on top of a write it never waited for.
  CHECK(still_writing.submissions_ == 0U);
  CHECK(still_writing.writes_ == 1U);

  write.reset();
  const auto quiet = gate.drain_for(std::chrono::milliseconds{2'000});
  CHECK(quiet.outcome_ == ch::drain_outcome::quiesced);
  CHECK(quiet.submissions_ == 0U);
  CHECK(quiet.writes_ == 0U);
}

TEST_CASE("a durable write in flight at shutdown is waited for rather than refused after it started",
          "[host][shutdown][SCN-2673]") {
  ch::liveness_registry registry;
  ch::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  // The shape of an in-flight `resume_run`: it took its lease while the host was accepting, so the
  // drain waits for it, and it commits durably before the host can consider itself quiesced.
  std::atomic_bool committed{false};
  auto             lease = gate.enter_write();
  REQUIRE(lease != nullptr);

  std::thread writer([&committed, lease = std::move(lease)]() mutable {
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    committed.store(true);
    lease.reset();
  });

  const auto drained = gate.drain_for(std::chrono::milliseconds{5'000});
  CHECK(drained.outcome_ == ch::drain_outcome::quiesced);
  // The assertion that fails if the write lease is removed from the drain's wait: the drain would
  // return immediately, before the write committed.
  CHECK(committed.load());
  writer.join();
}

TEST_CASE("bounded termination does not claim success and accounts for what it leaves behind", "[host][shutdown][SCN-2673]") {
  shutdown_workspace workspace("forced");
  const auto         layout = workspace.layout();

  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);

  // A parent run with a child, so "descendants are accounted for" is asserted on real lineage
  // rather than on a count that a single run would also satisfy.
  const auto parent_id = prepare_run(workflows, 0x50, std::nullopt);
  const auto child_id  = prepare_run(workflows, 0x60, parent_id);

  auto host = own_host(layout, "019f2000-0000-7000-8000-0000000000aa");

  ch::liveness_registry registry;
  ch::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  // A child that does not drain within shutdown policy. Released only by this thread, after the
  // assertions below, so the timeout is deterministic rather than a race with a sleep.
  auto stuck = gate.admit();
  REQUIRE(stuck != nullptr);

  bool stopped_serving = false;
  bool terminated      = false;
  bool forced          = false;
  bool stop_requested  = false;

  ch::force_deadline_watchdog watchdog;
  const auto                  report = ch::shutdown_host(
      gate, std::move(host.session_), host.paths_.endpoint_,
      ch::shutdown_hooks{
          .request_stop_       = [&] { stop_requested = true; },
          .stop_serving_       = [&] { stopped_serving = true; },
          .terminate_          = [&] { terminated = true; },
          .force_terminate_    = [&] { forced = true; },
          .observe_unresolved_ = [&] { return ch::observe_unresolved_work(workflows, activities); },
      },
      ch::shutdown_policy{.graceful_ = std::chrono::milliseconds{25}, .force_grace_ = std::chrono::milliseconds{60'000}},
      watchdog);

  // The drain was genuinely still blocked when the report was produced. Without this the `forced`
  // below could be a constant: a report that says `forced` on a gate that had already quiesced
  // would be measuring nothing.
  CHECK(gate.in_flight() == 1U);

  // Bounded termination claims no success.
  CHECK(report.outcome_ == ch::shutdown_outcome::forced);
  CHECK(report.drain_.outcome_ == ch::drain_outcome::timed_out);
  CHECK(report.drain_.submissions_ == 1U);
  CHECK(report.stop_requested_);
  CHECK_FALSE(report.detail_.empty());

  // And it claims no *step* it did not perform. `retire_host`'s sequence never ran, so nothing --
  // not even the drain it begins with -- is recorded.
  CHECK(report.retirement_.steps_.empty());
  CHECK_FALSE(report.retirement_.stopped_serving_);
  CHECK_FALSE(report.retirement_.ownership_released_);
  CHECK_FALSE(report.retirement_.terminated_);
  CHECK_FALSE(stopped_serving);
  CHECK_FALSE(terminated);

  // Reopening shows incomplete effects, and descendants are accounted for: the child is in the set
  // and is attributed to its parent's tree rather than counted as an unrelated run.
  REQUIRE(report.unresolved_.observed_);
  CHECK(report.unresolved_.non_terminal_runs_ == 2U);
  CHECK(report.unresolved_.root_run_ids_.size() == 1U);
  CHECK(report.unresolved_.root_run_ids_.front() == parent_id);
  CHECK(child_id != parent_id);

  // No caller joins a host that is about to die, but the socket is still bound so the claim is
  // *not* released here: releasing it would publish a free identity against a live process, which
  // is ADR-0049's `indeterminate` state. The kernel releases it when the watchdog ends the process.
  CHECK(report.retracted_);
  CHECK_FALSE(std::filesystem::exists(host.paths_.endpoint_));
  auto contender = ch::acquire_startup_lock(host.paths_.lock_);
  REQUIRE(contender.has_value());
  CHECK_FALSE(contender->has_value());

  // The process deadline is still running, because the process still has to end.
  CHECK(report.watchdog_armed_);
  CHECK(watchdog.pending());
  CHECK_FALSE(forced);

  stuck.reset();
}

TEST_CASE("the same sequence that refuses to claim success reports it when the drain completes", "[host][shutdown][SCN-2673]") {
  // The negative control for the case above: identical wiring, nothing stuck. If `forced` were a
  // constant, or if `outcome_` were assigned rather than derived from the drain, this would fail.
  shutdown_workspace workspace("drained");
  const auto         layout = workspace.layout();

  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);

  auto host = own_host(layout, "019f2000-0000-7000-8000-0000000000bb");

  ch::liveness_registry registry;
  ch::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  bool stopped_serving = false;
  bool terminated      = false;
  bool forced          = false;

  ch::force_deadline_watchdog watchdog;
  const auto                  report = ch::shutdown_host(
      gate, std::move(host.session_), host.paths_.endpoint_,
      ch::shutdown_hooks{
          .request_stop_       = [] {},
          .stop_serving_       = [&] { stopped_serving = true; },
          .terminate_          = [&] { terminated = true; },
          .force_terminate_    = [&] { forced = true; },
          .observe_unresolved_ = [&] { return ch::observe_unresolved_work(workflows, activities); },
      },
      ch::shutdown_policy{.graceful_ = std::chrono::milliseconds{5'000}, .force_grace_ = std::chrono::milliseconds{60'000}},
      watchdog);

  CHECK(report.outcome_ == ch::shutdown_outcome::drained);
  CHECK(report.drain_.outcome_ == ch::drain_outcome::quiesced);
  CHECK(report.retracted_);
  CHECK(stopped_serving);
  CHECK(terminated);
  CHECK(report.retirement_.ownership_released_);
  CHECK(report.detail_.empty());

  // The ordered retirement really ran, so the identity is free for the next startup owner.
  auto successor = ch::acquire_startup_lock(host.paths_.lock_);
  REQUIRE(successor.has_value());
  CHECK(successor->has_value());

  // A shutdown that succeeded leaves no deadline and no thread behind, and never forced anything.
  CHECK_FALSE(report.watchdog_armed_);
  CHECK_FALSE(watchdog.pending());
  CHECK_FALSE(forced);
}

// ---------------------------------------------------------------------------
// The independent process deadline (SCN-2677)
// ---------------------------------------------------------------------------

TEST_CASE("the host watchdog enforces the process deadline while a native handler blocks the executor",
          "[host][shutdown][SCN-2677]") {
  shutdown_workspace workspace("watchdog");
  const auto         layout = workspace.layout();

  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);

  // Unrelated unfinished work, which must not be reported successful either.
  const auto unrelated = prepare_run(workflows, 0x50, std::nullopt);

  auto host = own_host(layout, "019f2000-0000-7000-8000-0000000000cc");

  ch::liveness_registry registry;
  ch::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  // One native handler blocks the runtime executor for the whole of this test.
  std::atomic_bool     handler_destroyed{false};
  non_yielding_handler handler(&handler_destroyed);
  REQUIRE(handler.executor_blocked());

  // The blocked handler holds a lease, which is what makes the drain unable to complete.
  auto held = gate.admit();
  REQUIRE(held != nullptr);

  std::atomic_bool             forced{false};
  std::atomic<std::thread::id> forcing_thread{};
  ch::force_deadline_watchdog  watchdog;

  const auto shutting_down_thread = std::this_thread::get_id();
  const auto report               = ch::shutdown_host(
      gate, std::move(host.session_), host.paths_.endpoint_,
      ch::shutdown_hooks{
          .request_stop_ =
              [&] {
                // Cooperative cancellation is *requested* on the executor's behalf and does not return
                // it: the handler is still inside its method and stays there.
                CHECK(handler.executor_blocked());
              },
          .stop_serving_ = [] { FAIL("a forced shutdown must not close the listener under a live handler"); },
          .terminate_    = [] { FAIL("a forced shutdown must not run a graceful terminator"); },
          .force_terminate_ =
              [&] {
                forcing_thread.store(std::this_thread::get_id());
                forced.store(true);
              },
          .observe_unresolved_ = [&] { return ch::observe_unresolved_work(workflows, activities); },
      },
      ch::shutdown_policy{.graceful_ = std::chrono::milliseconds{25}, .force_grace_ = std::chrono::milliseconds{25}}, watchdog);

  CHECK(report.outcome_ == ch::shutdown_outcome::forced);
  CHECK(report.watchdog_armed_);

  // The deadline fires even though the executor never became available. This is the assertion that
  // fails if the watchdog is moved onto the runtime executor, or made to wait on anything a handler
  // can hold: it would never run at all.
  CHECK(watchdog.wait_for_fire(std::chrono::seconds{10}));
  CHECK(forced.load());

  // Independence, asserted rather than assumed. The executor is *still* blocked at the moment the
  // deadline fired, and the deadline ran on neither the executor thread nor the shutting-down
  // thread -- it ran on a thread of its own.
  CHECK(handler.executor_blocked());
  CHECK(forcing_thread.load() != shutting_down_thread);
  CHECK(forcing_thread.load() != std::thread::id{});

  // And it destroyed no live handler object. Checked while the handler is still executing, because
  // "destroyed after it returned" and "never destroyed" have the same end state.
  CHECK_FALSE(handler_destroyed.load());

  // Unrelated unfinished work is not reported successful; it is reported as still needing a host.
  REQUIRE(report.unresolved_.observed_);
  CHECK(report.unresolved_.non_terminal_runs_ == 1U);
  CHECK(report.unresolved_.root_run_ids_.front() == unrelated);
  CHECK(report.retirement_.steps_.empty());

  held.reset();
  handler.release();
}

TEST_CASE("a disarmed deadline does not fire under the identical blocked executor", "[host][shutdown][SCN-2677]") {
  // The negative control for the case above. Same blocked executor, same deadline, disarmed: if the
  // watchdog fired regardless of its own state, or fired on a timer nothing could cancel, the wait
  // below -- many times the deadline -- would observe it.
  std::atomic_bool     handler_destroyed{false};
  non_yielding_handler handler(&handler_destroyed);
  REQUIRE(handler.executor_blocked());

  std::atomic_bool            forced{false};
  ch::force_deadline_watchdog watchdog;
  REQUIRE(watchdog.arm(std::chrono::milliseconds{25}, [&] { forced.store(true); }).has_value());
  CHECK(watchdog.pending());

  watchdog.disarm();
  CHECK_FALSE(watchdog.wait_for_fire(std::chrono::milliseconds{500}));
  CHECK_FALSE(forced.load());
  CHECK_FALSE(watchdog.fired());
  CHECK(handler.executor_blocked());
  CHECK_FALSE(handler_destroyed.load());

  handler.release();
}

TEST_CASE("a watchdog with no way to end the process reports that rather than pretending to bound one",
          "[host][shutdown][SCN-2677]") {
  ch::force_deadline_watchdog watchdog;
  const auto                  armed = watchdog.arm(std::chrono::milliseconds{10}, {});
  REQUIRE_FALSE(armed.has_value());
  CHECK_FALSE(watchdog.pending());

  // And a second arm of a live deadline is refused rather than silently replacing the first.
  std::atomic_bool fired{false};
  REQUIRE(watchdog.arm(std::chrono::milliseconds{5'000}, [&] { fired.store(true); }).has_value());
  CHECK_FALSE(watchdog.arm(std::chrono::milliseconds{10}, [&] { fired.store(true); }).has_value());
  watchdog.disarm();
  CHECK_FALSE(fired.load());
}

// ---------------------------------------------------------------------------
// Cancellation against a late effect, through the shutdown path (SCN-2661)
// ---------------------------------------------------------------------------

TEST_CASE("a shutdown-time cancellation defeats a late result and leaves the effect visible for reconciliation",
          "[host][shutdown][SCN-2661]") {
  shutdown_workspace workspace("cancellation");
  const auto         layout = workspace.layout();

  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);

  const auto run_id    = prepare_run(workflows, 0x50, std::nullopt);
  const auto scheduled = schedule_effectful(activities, run_id, 0x10);
  const auto claim     = claim_attempt(activities, 0x70);

  // The effect started: its intent committed under the live fence, which is the only thing that
  // makes its later absence provable and its later presence uncertain rather than assumed.
  auto intent = activities.publish_effect_record(
      publication(0x80, claim, "spawn:build", st::effect_record_kind::intent, R"json({"argv":["build"]})json", false, 20));
  INFO((intent.has_value() ? std::string_view{} : intent.error().message()));
  REQUIRE(intent.has_value());
  REQUIRE(intent->record_.disposition_ == st::effect_record_disposition::admitted);

  auto host = own_host(layout, "019f2000-0000-7000-8000-0000000000dd");

  ch::liveness_registry registry;
  ch::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  // The effect is still finishing, so it holds a durable-write lease and the drain cannot complete.
  auto in_flight = gate.enter_write();
  REQUIRE(in_flight != nullptr);

  std::atomic_bool            forced{false};
  ch::force_deadline_watchdog watchdog;
  // The ordering claim -- that cancellation is requested *before* the graceful wait, not after it --
  // is witnessed by the still-running effect itself, which is the only observer whose viewpoint can
  // distinguish the two. It waits a short bounded window for the fence to move and records whether
  // it saw it. The graceful deadline below is an order of magnitude longer than that window, so a
  // shutdown that cancelled *after* draining could not possibly be seen in time, and this records
  // `false`. Nothing hangs either way: the wait is bounded and the lease is released by the test.
  std::mutex              fence_mutex;
  std::condition_variable fence_moved;
  bool                    fence_has_moved = false;
  std::atomic_bool        effect_saw_the_fence_move{false};
  std::thread             still_finishing([&] {
    std::unique_lock lock(fence_mutex);
    effect_saw_the_fence_move.store(fence_moved.wait_for(lock, std::chrono::milliseconds{200}, [&] { return fence_has_moved; }));
    // Deliberately does not release the lease: the drain must time out, because a handler that
    // observes cancellation is still not a handler that has returned.
  });

  std::optional<st::activity_status> status_when_the_drain_gave_up;
  const auto                         report = ch::shutdown_host(
      gate, std::move(host.session_), host.paths_.endpoint_,
      ch::shutdown_hooks{
          // Shutdown moves the authoritative fence. Everything after this is a late response.
          .request_stop_ =
              [&] {
                auto cancelled = activities.cancel(st::cancel_activity_request{
                    .activity_id_        = scheduled.id_,
                    .reason_             = "host is shutting down",
                    .event_id_           = uuid(0x90),
                    .correlation_id_     = run_id,
                    .event_payload_json_ = R"json({"schema_version":1})json",
                    .cancelled_at_       = at(50),
                });
                INFO((cancelled.has_value() ? std::string_view{} : cancelled.error().message()));
                REQUIRE(cancelled.has_value());
                {
                  const std::lock_guard moved(fence_mutex);
                  fence_has_moved = true;
                }
                fence_moved.notify_all();
              },
          .stop_serving_    = [] { FAIL("a forced shutdown must not close the listener under a live effect"); },
          .terminate_       = [] { FAIL("a forced shutdown must not run a graceful terminator"); },
          .force_terminate_ = [&] { forced.store(true); },
          .observe_unresolved_ =
              [&] {
                if (auto observed = activities.find(scheduled.id_); observed && observed->has_value()) {
                  status_when_the_drain_gave_up = (**observed).status_;
                }
                return ch::observe_unresolved_work(workflows, activities);
              },
      },
      ch::shutdown_policy{.graceful_ = std::chrono::milliseconds{2'000}, .force_grace_ = std::chrono::milliseconds{60'000}},
      watchdog);

  still_finishing.join();

  CHECK(report.outcome_ == ch::shutdown_outcome::forced);
  CHECK(report.stop_requested_);

  // The effect that was still running saw the fence move while the host was still draining. This is
  // the assertion that fails if `request_stop_` is reordered after `drain_for`: the cancel would
  // then land a full graceful deadline later than the window this observation closes in.
  CHECK(effect_saw_the_fence_move.load());

  // And the fence had moved by the time the drain gave up, observed from durable status rather than
  // from a refusal code -- several unrelated rules in `publish_effect_record` also answer
  // `conflict`, so no refusal could distinguish the two orderings.
  REQUIRE(status_when_the_drain_gave_up.has_value());
  CHECK(*status_when_the_drain_gave_up == st::activity_status::cancelled);

  // No new effect may start. Deliberately *not* offered as proof that the fence moved: ADR-0046's
  // one-operation-per-attempt rule refuses a second operation key anyway, and both refusals answer
  // `conflict`, so this assertion alone could not tell the two apart. The ordering is established
  // above on durable status; this records the consequence.
  auto fresh = activities.publish_effect_record(
      publication(0x82, claim, "spawn:retry", st::effect_record_kind::intent, R"json({"argv":["retry"]})json", false, 55));
  REQUIRE_FALSE(fresh.has_value());
  CHECK(fresh.error().code() == st::error_code::conflict);

  // But the effect that had *already started* still reports what really happened, and recording it
  // is deliberate: an uncertain surviving effect must stay visible for reconciliation rather than
  // vanish with the host that observed it. ADR-0046 is explicit that a terminal activity refuses an
  // intent or a checkpoint and still commits evidence, and that asymmetry is the whole design --
  // publishing proof of what ran and being *allowed to act on it* are two different fences.
  auto late = activities.publish_effect_record(
      publication(0x81, claim, "spawn:build/exit", st::effect_record_kind::evidence, R"json({"exit_code":0})json", true, 60));
  INFO((late.has_value() ? std::string_view{} : late.error().message()));
  REQUIRE(late.has_value());
  CHECK(late->record_.terminal_);

  // The single field the whole mechanism turns on: the late record is **`admitted`**, not
  // `documentary`. `cancel` moves neither the lease nor the cancellation generation, so the fence
  // the publisher remembers still matches and the disposition is computed from a comparison that
  // still holds; a `documentary` disposition would mean a generation genuinely moved, which is a
  // different mechanism (a re-leased attempt after recovery) and not this one. Asserting the
  // enumerator rather than the prose is what stops the corrected claim from drifting back.
  CHECK(late->record_.disposition_ == st::effect_record_disposition::admitted);

  // The late response resurrects nothing and overwrites nothing.
  auto durable = activities.find(scheduled.id_);
  REQUIRE(durable.has_value());
  REQUIRE(durable->has_value());
  CHECK((**durable).status_ == st::activity_status::cancelled);
  CHECK_FALSE((**durable).result_json_.has_value());

  // Asked directly, acceptance refuses. This is the fence that actually defeats the late response,
  // and it is separate from publication on purpose: proving what happened never changes what the
  // run may do, and it refuses whoever presents the proof.
  auto forced_acceptance = activities.accept_reconciled_outcome(st::accept_reconciled_outcome_request{
      .activity_id_        = scheduled.id_,
      .attempt_id_         = claim.attempt_.id_,
      .result_json_        = R"json({"exit_code":0})json",
      .evidence_json_      = "0",
      .event_id_           = uuid(0x91),
      .correlation_id_     = run_id,
      .event_payload_json_ = R"json({"schema_version":1})json",
      .accepted_at_        = at(70),
  });
  REQUIRE_FALSE(forced_acceptance.has_value());

  // And the uncertain surviving effect stays visible: the evidence is on the record for a
  // reconciler to read rather than discarded with the host that observed it.
  auto records = activities.attempt_effect_records(claim.attempt_.id_);
  REQUIRE(records.has_value());
  CHECK(records->size() == 2U); // the admitted intent and the late terminal evidence; the refused intent wrote nothing

  // And this cancel created no *reconciliation requirement*, which is a distinction worth pinning
  // rather than inferring. `reconciliation_required_` is read from the durable `activities.status`
  // column, and `cancel` moves the activity to `cancelled`; only an unresolved attempt failure or a
  // lease recovery reaches `reconciliation_required`. The uncertain surviving effect above is
  // therefore visible as an effect record, not as a parked activity -- see SCN-2673 for the
  // fixture where that count is non-zero.
  REQUIRE(report.unresolved_.observed_);
  CHECK(report.unresolved_.reconciliation_required_ == 0U);
  CHECK(report.unresolved_.non_terminal_runs_ == 1U);
  CHECK(report.unresolved_.parked_runs_ == 0U);

  // The shutdown itself recorded no outcome of its own for any of this.
  CHECK(report.retirement_.steps_.empty());
  CHECK_FALSE(forced.load());

  in_flight.reset();
}

// ---------------------------------------------------------------------------
// What the report says is being left behind (SCN-2673)
// ---------------------------------------------------------------------------

// Scenario 2673 asks that reopening shows incomplete effects *and reconciliation
// requirements*. Every field `unresolved_work` carries is asserted here against a
// fixture built to make each one non-trivial and non-equal to the others: 18
// unrelated roots (over `max_reported_roots`), exactly one of them parked, and
// exactly one activity parked for reconciliation. Equal counts would let a report
// that filled every field from one query still pass.
TEST_CASE("the shutdown report counts parked runs and outstanding reconciliation and truncates the forest",
          "[host][shutdown][SCN-2673]") {
  shutdown_workspace workspace("unresolved");
  const auto         layout = workspace.layout();

  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);

  constexpr std::size_t    roots = 18U; // deliberately above `max_reported_roots`
  std::vector<std::string> run_ids;
  run_ids.reserve(roots);
  for (std::size_t index = 0; index < roots; ++index) {
    run_ids.push_back(prepare_run(workflows, 0x100 + 4 * index, std::nullopt));
  }

  // One activity genuinely parked for reconciliation: an at-most-once effect whose handler admitted
  // an intent and then failed with the outcome unobserved. This is the shape that reaches
  // `reconciliation_required`; a shutdown-time `cancel` does not, which is why SCN-2661 asserts zero.
  const auto scheduled = schedule_effectful(activities, run_ids.front(), 0x200);
  const auto claim     = claim_attempt(activities, 0x270);
  REQUIRE(activities
              .publish_effect_record(publication(0x280, claim, "spawn:build", st::effect_record_kind::intent,
                                                 R"json({"argv":["build"]})json", false, 20))
              .has_value());
  auto parked_activity = activities.fail(st::fail_activity_request{
      .activity_id_        = scheduled.id_,
      .attempt_id_         = claim.attempt_.id_,
      .worker_id_          = "shutdown-worker",
      .lease_generation_   = claim.attempt_.lease_generation_,
      .error_class_        = "handler.crashed",
      .error_message_      = "the handler died with an effect in flight",
      .error_json_         = R"json({"class":"handler.crashed"})json",
      .timer_id_           = std::nullopt,
      .retry_at_           = std::nullopt,
      .event_id_           = uuid(0x290),
      .correlation_id_     = run_ids.front(),
      .event_payload_json_ = R"json({"schema_version":1})json",
      .failed_at_          = at(30),
      .unresolved_         = true,
  });
  INFO((parked_activity.has_value() ? std::string_view{} : parked_activity.error().message()));
  REQUIRE(parked_activity.has_value());
  REQUIRE(parked_activity->status_ == st::activity_status::reconciliation_required);

  // Exactly one *run* is parked, and it is not the run above: `parked_runs_` counts runs durably
  // awaiting an operator, which is a different question from an activity awaiting reconciliation.
  REQUIRE(workflows
              .transition_run(st::run_transition{
                  .run_id_             = run_ids.back(),
                  .expected_status_    = st::run_status::running,
                  .expected_sequence_  = 3,
                  .target_status_      = st::run_status::paused,
                  .result_json_        = std::nullopt,
                  .error_json_         = std::nullopt,
                  .event_id_           = uuid(0x2a0),
                  .event_type_         = "workflow.status_changed",
                  .command_key_        = std::nullopt,
                  .activity_id_        = std::nullopt,
                  .causation_event_id_ = std::nullopt,
                  .correlation_id_     = run_ids.back(),
                  .payload_json_       = "{}",
                  .created_at_         = at(40),
              })
              .has_value());

  // Read through a real shutdown rather than by calling the observer directly: the field a reader
  // sees is `report.unresolved_`, and a hook wired to the wrong observer would still pass a direct
  // call. Nothing holds a lease, so this is the drained path.
  auto host = own_host(layout, "019f2000-0000-7000-8000-0000000000de");

  ch::liveness_registry registry;
  ch::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  std::atomic_bool            stopped_serving{false};
  std::atomic_bool            terminated{false};
  ch::force_deadline_watchdog watchdog;
  const auto                  report = ch::shutdown_host(
      gate, std::move(host.session_), host.paths_.endpoint_,
      ch::shutdown_hooks{
          .request_stop_       = [] {},
          .stop_serving_       = [&] { stopped_serving.store(true); },
          .terminate_          = [&] { terminated.store(true); },
          .force_terminate_    = [] { FAIL("a drained shutdown must not force-terminate"); },
          .observe_unresolved_ = [&] { return ch::observe_unresolved_work(workflows, activities); },
      },
      ch::shutdown_policy{.graceful_ = std::chrono::milliseconds{2'000}, .force_grace_ = std::chrono::milliseconds{60'000}},
      watchdog);

  REQUIRE(report.outcome_ == ch::shutdown_outcome::drained);
  CHECK(stopped_serving.load());
  CHECK(terminated.load());

  REQUIRE(report.unresolved_.observed_);
  CHECK(report.unresolved_.detail_.empty());
  CHECK(report.unresolved_.non_terminal_runs_ == roots);
  CHECK(report.unresolved_.parked_runs_ == 1U);
  CHECK(report.unresolved_.reconciliation_required_ == 1U);

  // The forest is truncated rather than grown by its input, and what it does report is real: a
  // sorted prefix of the distinct roots, with no duplicates invented by the truncation.
  CHECK(report.unresolved_.root_run_ids_.size() == ch::max_reported_roots);
  CHECK(std::ranges::is_sorted(report.unresolved_.root_run_ids_));
  CHECK(std::ranges::adjacent_find(report.unresolved_.root_run_ids_) == report.unresolved_.root_run_ids_.end());
  for (const auto& reported : report.unresolved_.root_run_ids_) {
    INFO(reported);
    CHECK(std::ranges::find(run_ids, reported) != run_ids.end());
  }

  // A drained shutdown that leaves durable work behind still records its ordered retirement: the
  // "claims nothing it did not do" rule is about the *forced* path, not about staying silent here.
  CHECK_FALSE(report.retirement_.steps_.empty());
}
