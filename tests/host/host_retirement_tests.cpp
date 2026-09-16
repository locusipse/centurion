/**
 * @file
 * @brief Verifies host retirement: admission serialized against draining, integration liveness
 *        holds, the idle-retirement decision, and the retirement sequence's ordering (ADR-0050).
 *
 * Three claims here are the ones a suite can most easily *look* like it is making without making
 * them, so each carries a control that fails when the mechanism is removed.
 *
 * The first is that admission is serialized against draining rather than merely flagged. A racing
 * harness that never observes a submission commit into a drained host proves nothing unless the
 * same harness can observe one, so the race runs twice over 32 threads: once through
 * `admission_gate`, where every admitted submission is required to have committed before
 * `begin_drain` returned, and once through a deliberately unserialized gate that reads a plain
 * `draining` flag, where a commit *after* the drain completed is **required** to occur. If the
 * second run were quiet, the first would be measuring thread timing rather than the lock.
 *
 * The second is that a liveness hold defers idle retirement while an explicit shutdown still
 * proceeds. Those are asserted differentially against one identical evidence value -- only the hold
 * count changes, then only the shutdown flag -- so an implementation that ignored either input
 * would fail one of the pair.
 *
 * The third is that the retirement sequence retracts before it releases ownership. That is asserted
 * on the recorded step order rather than on the end state, because the end state of the correct and
 * the reversed order is identical: record gone, lock free. Only the order distinguishes them, and
 * the reverse is the `indeterminate_owner` window ADR-0049 names.
 *
 * @see docs/adr/0050-host-retirement-and-admission-drain-serialization.md
 * @see docs/adr/0049-on-demand-shared-host-ownership.md
 */
#include <catch2/catch_test_macros.hpp>

import centurion.config;
import centurion.host;
import centurion.runtime.policy;
import centurion.store;
import std;

namespace {

namespace ch = centurion::host;

using centurion::store::run_status;

/** A temporary directory removed with the test. */
class retirement_workspace {
  std::filesystem::path _path;

public:
  explicit retirement_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-retire-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~retirement_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  retirement_workspace(const retirement_workspace&)                    = delete;
  auto operator=(const retirement_workspace&) -> retirement_workspace& = delete;
  retirement_workspace(retirement_workspace&&)                         = delete;
  auto operator=(retirement_workspace&&) -> retirement_workspace&      = delete;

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

auto test_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp{std::chrono::milliseconds{1'700'000'000'000 + offset}};
}

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto migrate(centurion::store::database& connection) -> void {
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

auto sample_definition() -> centurion::store::workflow_definition {
  return centurion::store::workflow_definition{
      .id_                    = "01980000-0000-7000-8000-000000000001",
      .name_                  = "coding-loop",
      .version_               = 1,
      .source_                = "return workflow.complete({ ok = true })\n",
      .source_sha256_         = std::string(64, 'a'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = R"json({"activities":["fake"]})json",
      .default_policy_json_   = R"json({"auto_resume":true})json",
      .origin_                = centurion::store::workflow_origin::file,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = test_time(),
  };
}

auto sample_run() -> centurion::store::new_workflow_run {
  return centurion::store::new_workflow_run{
      .id_                    = "01980000-0000-7000-8000-000000000010",
      .definition_id_         = "01980000-0000-7000-8000-000000000001",
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = R"json({"goal":"retire"})json",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = "01980000-0000-7000-8000-000000000011",
      .correlation_id_        = "01980000-0000-7000-8000-000000000012",
      .started_payload_json_  = R"json({"schema_version":1})json",
      .created_at_            = test_time(1),
  };
}

auto transition_to(run_status expected_status, std::uint64_t expected_sequence, run_status target_status, std::string event_id,
                   std::string event_type, std::int64_t offset) -> centurion::store::run_transition {
  return centurion::store::run_transition{
      .run_id_            = "01980000-0000-7000-8000-000000000010",
      .expected_status_   = expected_status,
      .expected_sequence_ = expected_sequence,
      .target_status_     = target_status,
      .result_json_ =
          target_status == run_status::completed ? std::optional<std::string>(R"json({"ok":true})json") : std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = std::move(event_id),
      .event_type_         = std::move(event_type),
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = "01980000-0000-7000-8000-000000000012",
      .payload_json_       = R"json({"schema_version":1})json",
      .created_at_         = test_time(offset),
  };
}

/** Evidence for a host with absolutely nothing outstanding and its grace already elapsed. */
auto idle_evidence() -> ch::retirement_evidence {
  return ch::retirement_evidence{
      .runnable_work_          = false,
      .reconciliation_pending_ = false,
      .armed_timer_            = false,
      .parked_interactions_    = false,
      .liveness_holds_         = 0,
      .idle_for_               = std::chrono::milliseconds{90'000},
      .idle_grace_             = std::chrono::milliseconds{60'000},
      .shutdown_requested_     = false,
  };
}

/** Index of one step in a retirement report, or `npos` when it never ran. */
auto step_index(const ch::retirement_report& report, ch::retirement_step step) -> std::size_t {
  const auto found = std::ranges::find(report.steps_, step);
  return found == report.steps_.end() ? std::string::npos : static_cast<std::size_t>(std::distance(report.steps_.begin(), found));
}

} // namespace

// ---------------------------------------------------------------------------
// The idle-retirement decision (SCN-2670, SCN-2672, SCN-2688)
// ---------------------------------------------------------------------------

TEST_CASE("an idle host with nothing outstanding retires after its grace elapses", "[host][retirement][SCN-2670]") {
  // Scenario 2670: the final runnable activity completes, no timer or reconciliation work remains,
  // and after the configured grace the host may stop accepting and exit.
  CHECK(ch::classify_retirement(idle_evidence()) == ch::retirement_decision::retire);

  // Before the grace elapses the same host stays. This is the differential that fails if the grace
  // is dropped from the conjunction: without it, both of these answer `retire`.
  auto early      = idle_evidence();
  early.idle_for_ = std::chrono::milliseconds{59'999};
  CHECK(ch::classify_retirement(early) == ch::retirement_decision::within_grace);

  // And a host whose last activity has not finished does not retire however long it has waited.
  auto working           = idle_evidence();
  working.runnable_work_ = true;
  CHECK(ch::classify_retirement(working) == ch::retirement_decision::active_work);

  auto reconciling                    = idle_evidence();
  reconciling.reconciliation_pending_ = true;
  CHECK(ch::classify_retirement(reconciling) == ch::retirement_decision::active_work);
}

TEST_CASE("a pending retry timer retains the host and a parked interaction does not", "[host][retirement][SCN-2672]") {
  // Scenario 2672, first half: a pending retry timer retains the initial host until it is due.
  auto armed         = idle_evidence();
  armed.armed_timer_ = true;
  CHECK(ch::classify_retirement(armed) == ch::retirement_decision::armed_timer);

  // Second half: a durably parked interaction *without* a liveness hold survives retirement, so it
  // must not retain the host. Asserted as an invariance rather than a single answer -- flipping the
  // field changes nothing anywhere in the truth table -- because a "parked does not retain"
  // implementation is indistinguishable from one that simply never reads the field, and only the
  // invariance shows that the fact was carried and deliberately not acted on.
  for (const bool runnable : {false, true}) {
    for (const bool timer : {false, true}) {
      for (const std::size_t holds : {std::size_t{0}, std::size_t{1}}) {
        for (const bool shutdown : {false, true}) {
          for (const std::chrono::milliseconds idle : {std::chrono::milliseconds{0}, std::chrono::milliseconds{90'000}}) {
            auto without                = idle_evidence();
            without.runnable_work_      = runnable;
            without.armed_timer_        = timer;
            without.liveness_holds_     = holds;
            without.shutdown_requested_ = shutdown;
            without.idle_for_           = idle;
            auto with                   = without;
            with.parked_interactions_   = true;
            INFO(
                std::format("runnable={} timer={} holds={} shutdown={} idle={}", runnable, timer, holds, shutdown, idle.count()));
            CHECK(ch::classify_retirement(with) == ch::classify_retirement(without));
          }
        }
      }
    }
  }

  // A host that is parked and nothing else retires, which is what lets a later answer resume the
  // interaction on whichever host is running then.
  auto parked                 = idle_evidence();
  parked.parked_interactions_ = true;
  CHECK(ch::classify_retirement(parked) == ch::retirement_decision::retire);
}

TEST_CASE("a zero idle grace still retires only after safe idle", "[host][retirement][SCN-2672]") {
  // Scenario 2672, third half. The interesting configuration is the one an operator reaches for when
  // they want a host gone immediately: it must not become a way to abandon live work.
  auto immediate        = idle_evidence();
  immediate.idle_grace_ = std::chrono::milliseconds{0};
  immediate.idle_for_   = std::chrono::milliseconds{0};
  CHECK(ch::classify_retirement(immediate) == ch::retirement_decision::retire);

  auto busy           = immediate;
  busy.runnable_work_ = true;
  CHECK(ch::classify_retirement(busy) == ch::retirement_decision::active_work);

  auto timed         = immediate;
  timed.armed_timer_ = true;
  CHECK(ch::classify_retirement(timed) == ch::retirement_decision::armed_timer);

  auto held            = immediate;
  held.liveness_holds_ = 1;
  CHECK(ch::classify_retirement(held) == ch::retirement_decision::liveness_held);
}

TEST_CASE("a liveness hold defers idle retirement while an explicit shutdown still proceeds", "[host][retirement][SCN-2688]") {
  // Scenario 2688. Both halves are asserted against one identical evidence value so that only the
  // input under test differs: an implementation that ignored the hold would fail the first, and one
  // that let a hold veto a shutdown would fail the second.
  auto held            = idle_evidence();
  held.liveness_holds_ = 1;
  CHECK(ch::classify_retirement(held) == ch::retirement_decision::liveness_held);

  auto released            = held;
  released.liveness_holds_ = 0;
  CHECK(ch::classify_retirement(released) == ch::retirement_decision::retire);

  auto shutdown                = held;
  shutdown.shutdown_requested_ = true;
  CHECK(ch::classify_retirement(shutdown) == ch::retirement_decision::retire);

  // An explicit shutdown proceeds through every deferral, not only through holds: an operator that
  // asked a host to stop must not be overruled by a timer either.
  auto everything                    = idle_evidence();
  everything.runnable_work_          = true;
  everything.reconciliation_pending_ = true;
  everything.armed_timer_            = true;
  everything.liveness_holds_         = 4;
  everything.idle_for_               = std::chrono::milliseconds{0};
  everything.shutdown_requested_     = true;
  CHECK(ch::classify_retirement(everything) == ch::retirement_decision::retire);
}

TEST_CASE("liveness holds are counted per integration and released only by their own holder", "[host][retirement][SCN-2688]") {
  ch::liveness_registry registry;
  CHECK(registry.count() == 0);
  CHECK_FALSE(registry.holds("fixture"));

  {
    auto first = registry.acquire("fixture");
    CHECK(first.held());
    CHECK(registry.holds("fixture"));
    CHECK(registry.count() == 1);

    // Two fixtures of one integration each hold their own claim, so the first to finish must not
    // release the second's. A registry that deduplicated by name would drop the host under the
    // survivor's feet.
    {
      auto second = registry.acquire("fixture");
      CHECK(registry.count() == 2);
    }
    CHECK(registry.count() == 1);
    CHECK(registry.holds("fixture"));

    auto other = registry.acquire("watcher");
    CHECK(registry.count() == 2);
    CHECK(registry.held_names() == std::vector<std::string>{"fixture", "watcher"});

    // A moved-from hold releases nothing, so a hold that travels out of a factory is not
    // double-counted on the way.
    auto moved = std::move(first);
    CHECK(moved.held());
    CHECK_FALSE(first.held()); // NOLINT(bugprone-use-after-move) -- the moved-from state is the assertion
    CHECK(registry.count() == 2);
  }

  CHECK(registry.count() == 0);
  CHECK(registry.held_names().empty());
}

// ---------------------------------------------------------------------------
// Evidence read from durable state (SCN-2667, SCN-2670)
// ---------------------------------------------------------------------------

TEST_CASE("a host that finds no runs is not kept alive by history", "[host][retirement][SCN-2667]") {
  // Scenario 2667: an inspection against a valid new profile starts a host as required and returns
  // no runs. With no work the host must retire after its idle policy rather than staying up for the
  // sake of history.
  retirement_workspace workspace("empty-null");
  auto                 connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::workflow_repository repository(connection);
  centurion::store::activity_repository activities(connection);

  auto empty = ch::observe_retirement_evidence(repository, activities, idle_evidence());
  INFO((empty.has_value() ? std::string_view{} : empty.error()));
  REQUIRE(empty.has_value());
  CHECK_FALSE(empty->runnable_work_);
  CHECK_FALSE(empty->armed_timer_);
  CHECK_FALSE(empty->parked_interactions_);
  CHECK_FALSE(empty->reconciliation_pending_);
  CHECK(ch::classify_retirement(*empty) == ch::retirement_decision::retire);

  // Now give the database a *completed* run and re-read. History is not merely filtered out of the
  // decision, it is never presented to it: `non_terminal_runs` does not return a terminal row. A
  // host that read all runs and classified them would keep itself alive forever after its first
  // completed workflow, which is exactly what this scenario forbids.
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  REQUIRE(repository.create_run(sample_run()).has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::pending, 1, run_status::runnable, "01980000-0000-7000-8000-000000000020",
                                            "workflow.runnable", 2))
              .has_value());

  // While it is runnable the host is retained -- the control that shows the observer reads state at
  // all, so the assertion after it is not vacuous.
  auto running = ch::observe_retirement_evidence(repository, activities, idle_evidence());
  REQUIRE(running.has_value());
  CHECK(running->runnable_work_);
  CHECK(ch::classify_retirement(*running) == ch::retirement_decision::active_work);

  REQUIRE(repository
              .transition_run(transition_to(run_status::runnable, 2, run_status::running, "01980000-0000-7000-8000-000000000021",
                                            "workflow.running", 3))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::running, 3, run_status::completed, "01980000-0000-7000-8000-000000000022",
                                            "workflow.completed", 4))
              .has_value());

  // Scenario 2670: the final runnable activity has completed, and the host retires.
  auto settled = ch::observe_retirement_evidence(repository, activities, idle_evidence());
  REQUIRE(settled.has_value());
  CHECK_FALSE(settled->runnable_work_);
  CHECK(ch::classify_retirement(*settled) == ch::retirement_decision::retire);
}

TEST_CASE("a configured zero idle grace retires only once a real run reaches a terminal state",
          "[host][retirement][configuration][SCN-2914]") {
  // Scenario 2914. The grace here is not a literal: it is resolved from the
  // closed configuration tiers by the same `resolve_configuration` the daemon
  // edge now feeds, so this asserts what an operator who writes
  // `{"idle_grace":"0ms"}` actually gets. Two distinct things have to hold, and
  // a test that constructed `milliseconds::zero()` directly would establish
  // neither.
  //
  // First, that zero survives configuration at all. `parse_unsigned` rejects a
  // zero count, and `idle_grace` is the only key parsed with `allow_zero` -- so
  // "0ms" reaching the resolver as a value rather than as a refusal is a
  // property of that one flag, and deleting it fails the REQUIRE below.
  const auto configured = centurion::runtime_policy::resolve_configuration(
      std::array{centurion::runtime_policy::configuration_entry{.key_ = "idle_grace", .value_ = "0ms"}},
      std::span<const centurion::runtime_policy::configuration_entry>{});
  INFO((configured.has_value() ? std::string{} : configured.error()));
  REQUIRE(configured.has_value());
  REQUIRE(configured->idle_grace_ == std::chrono::milliseconds::zero());

  // And it is `profile`, not `defaults`: a configured zero is distinguishable
  // from an unconfigured host, which is what stops "retire immediately" from
  // being what every stock daemon silently asks for.
  CHECK(centurion::runtime_policy::configuration_provenance_of(*configured, "idle_grace") ==
        centurion::runtime_policy::configuration_source::profile);

  // Second, that a zero grace is still the *last* conjunct. The evidence is read
  // from real durable state rather than constructed, because the conjunct that
  // must veto here -- `runnable_work_` -- is one an observer has to actually
  // look for.
  retirement_workspace workspace("configured-zero-grace");
  auto                 connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::workflow_repository repository(connection);
  centurion::store::activity_repository activities(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  REQUIRE(repository.create_run(sample_run()).has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::pending, 1, run_status::runnable, "01980000-0000-7000-8000-000000000040",
                                            "workflow.runnable", 2))
              .has_value());

  auto evidence        = idle_evidence();
  evidence.idle_grace_ = configured->idle_grace_;
  evidence.idle_for_   = std::chrono::milliseconds::zero();

  auto executing = ch::observe_retirement_evidence(repository, activities, evidence);
  REQUIRE(executing.has_value());
  CHECK(executing->runnable_work_);
  CHECK(ch::classify_retirement(*executing) == ch::retirement_decision::active_work);

  // Once the run is terminal and nothing else retains the host, the zero grace
  // adds no further delay of its own.
  REQUIRE(repository
              .transition_run(transition_to(run_status::runnable, 2, run_status::running, "01980000-0000-7000-8000-000000000041",
                                            "workflow.running", 3))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::running, 3, run_status::completed, "01980000-0000-7000-8000-000000000042",
                                            "workflow.completed", 4))
              .has_value());

  auto settled = ch::observe_retirement_evidence(repository, activities, evidence);
  REQUIRE(settled.has_value());
  CHECK_FALSE(settled->runnable_work_);
  CHECK(ch::classify_retirement(*settled) == ch::retirement_decision::retire);
}

TEST_CASE("a run parked on an operator is observed as parked rather than as work", "[host][retirement][SCN-2672]") {
  retirement_workspace workspace("parked");
  auto                 connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::workflow_repository repository(connection);
  centurion::store::activity_repository activities(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  REQUIRE(repository.create_run(sample_run()).has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::pending, 1, run_status::runnable, "01980000-0000-7000-8000-000000000030",
                                            "workflow.runnable", 2))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::runnable, 2, run_status::running, "01980000-0000-7000-8000-000000000031",
                                            "workflow.running", 3))
              .has_value());

  // First park the run on a pending retry. Scenario 2672 says a pending retry timer retains the
  // initial host until it is due, and this is the status the engine actually reaches when it does:
  // retry timers are per *activity* (`durable_timers.timer_type` is constrained to
  // `activity_retry`), and scheduling one moves the activity while the run sits in
  // `waiting_activity`. So the retention this scenario is about is observed through the `active`
  // conjunct, not through `armed_timer`.
  REQUIRE(repository
              .transition_run(transition_to(run_status::running, 3, run_status::waiting_activity,
                                            "01980000-0000-7000-8000-000000000032", "workflow.waiting_activity", 4))
              .has_value());
  auto retrying = ch::observe_retirement_evidence(repository, activities, idle_evidence());
  INFO((retrying.has_value() ? std::string_view{} : retrying.error()));
  REQUIRE(retrying.has_value());
  CHECK(retrying->runnable_work_);
  CHECK_FALSE(retrying->armed_timer_);
  CHECK_FALSE(retrying->parked_interactions_);
  CHECK(ch::classify_retirement(*retrying) == ch::retirement_decision::active_work);

  // `waiting_retry` on a *run* is a separate matter, and this leg is honest about what it covers:
  // no production path writes it -- every other occurrence in the tree is a name mapping or a
  // display switch -- so this exercises `classify_run_retention`'s mapping for a status the engine
  // does not currently produce, and nothing more. It is asserted rather than deleted because the
  // exhaustive switch must keep guarding the status, and because a reader who finds `armed_timer`
  // in the evidence should be able to find here exactly what does and does not reach it.
  REQUIRE(repository
              .transition_run(transition_to(run_status::waiting_activity, 4, run_status::runnable,
                                            "01980000-0000-7000-8000-00000000003a", "workflow.runnable", 5))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::runnable, 5, run_status::running, "01980000-0000-7000-8000-00000000003b",
                                            "workflow.running", 6))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::running, 6, run_status::waiting_retry,
                                            "01980000-0000-7000-8000-00000000003c", "workflow.waiting_retry", 7))
              .has_value());
  auto timed = ch::observe_retirement_evidence(repository, activities, idle_evidence());
  INFO((timed.has_value() ? std::string_view{} : timed.error()));
  REQUIRE(timed.has_value());
  CHECK(timed->armed_timer_);
  CHECK_FALSE(timed->parked_interactions_);
  CHECK(ch::classify_retirement(*timed) == ch::retirement_decision::armed_timer);

  // Then park it on an operator instead. The same non-terminal run now reads as parked, and the two
  // readings differ only because the durable status differs -- an observer that lumped every
  // non-terminal run together would answer identically for both and fail one of them.
  REQUIRE(repository
              .transition_run(transition_to(run_status::waiting_retry, 7, run_status::runnable,
                                            "01980000-0000-7000-8000-000000000033", "workflow.runnable", 8))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::runnable, 8, run_status::running, "01980000-0000-7000-8000-000000000034",
                                            "workflow.running", 9))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::running, 9, run_status::waiting_user,
                                            "01980000-0000-7000-8000-000000000035", "workflow.waiting_user", 10))
              .has_value());

  auto parked = ch::observe_retirement_evidence(repository, activities, idle_evidence());
  INFO((parked.has_value() ? std::string_view{} : parked.error()));
  REQUIRE(parked.has_value());
  CHECK(parked->parked_interactions_);
  CHECK_FALSE(parked->runnable_work_);
  // The run is still there and still non-terminal, and the host still retires. That is what lets a
  // later answer start or connect to a new host and resume it.
  CHECK(ch::classify_retirement(*parked) == ch::retirement_decision::retire);

  // With a fixture holding liveness over the same parked work, retirement defers instead.
  ch::liveness_registry registry;
  auto                  fixture = registry.acquire("fixture");
  auto                  held    = *parked;
  held.liveness_holds_          = registry.count();
  CHECK(ch::classify_retirement(held) == ch::retirement_decision::liveness_held);
}

TEST_CASE("every non-terminal run status is deliberately classified for retention", "[host][retirement][SCN-2672]") {
  // The switch behind this has no default case, so a newly added run status is a compile error
  // rather than a run silently defaulting into "retains nothing" and being abandoned by a retiring
  // host, or into "retains everything" and pinning one forever.
  CHECK(ch::classify_run_retention(run_status::pending) == ch::run_retention::active);
  CHECK(ch::classify_run_retention(run_status::runnable) == ch::run_retention::active);
  CHECK(ch::classify_run_retention(run_status::running) == ch::run_retention::active);
  CHECK(ch::classify_run_retention(run_status::waiting_activity) == ch::run_retention::active);
  CHECK(ch::classify_run_retention(run_status::suspended) == ch::run_retention::active);
  CHECK(ch::classify_run_retention(run_status::waiting_retry) == ch::run_retention::timer);
  CHECK(ch::classify_run_retention(run_status::waiting_user) == ch::run_retention::parked);
  CHECK(ch::classify_run_retention(run_status::paused) == ch::run_retention::parked);
  CHECK_FALSE(ch::classify_run_retention(run_status::completed).has_value());
  CHECK_FALSE(ch::classify_run_retention(run_status::failed).has_value());
  CHECK_FALSE(ch::classify_run_retention(run_status::cancelled).has_value());
  CHECK_FALSE(ch::classify_run_retention(run_status::nondeterministic).has_value());
}

// ---------------------------------------------------------------------------
// Admission serialized against draining (SCN-2671)
// ---------------------------------------------------------------------------

TEST_CASE("admission opens only once every required liveness hold is re-established", "[host][retirement][SCN-2688]") {
  // Scenario 2688: "restart re-establishes required holds before admission". This is structural
  // rather than a policy a composition may order for itself -- a restarted host that forgot a hold
  // cannot reach `accepting` at all, so there is no window in which it admits work it is not yet
  // equipped to run.
  ch::liveness_registry registry;
  ch::admission_gate    gate(std::vector<std::string>{"fixture", "workspace"});

  CHECK(gate.state() == ch::lifecycle_state::starting);
  auto premature = gate.open(registry);
  REQUIRE_FALSE(premature.has_value());
  CHECK(premature.error().contains("fixture"));
  CHECK(premature.error().contains("workspace"));
  // The refusal is not advisory: nothing is admitted while the gate stayed shut.
  CHECK(gate.state() == ch::lifecycle_state::starting);
  CHECK(gate.admit() == nullptr);

  auto fixture = registry.acquire("fixture");
  auto partial = gate.open(registry);
  REQUIRE_FALSE(partial.has_value());
  CHECK(partial.error().contains("workspace"));
  CHECK_FALSE(partial.error().contains("fixture"));
  CHECK(gate.admit() == nullptr);

  auto workspace = registry.acquire("workspace");
  auto opened    = gate.open(registry);
  INFO((opened.has_value() ? std::string_view{} : opened.error()));
  REQUIRE(opened.has_value());
  CHECK(gate.state() == ch::lifecycle_state::accepting);
  CHECK(gate.admit() != nullptr);
}

TEST_CASE("a submission at the accepting-to-draining boundary is either admitted or refused, never lost",
          "[host][retirement][SCN-2671]") {
  ch::liveness_registry registry;
  ch::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  // A lease taken before the transition keeps the drain waiting. This is the property that makes the
  // "durably accepted and retained" branch of scenario 2671 true: a submission holding a lease
  // commits before the host can consider itself quiesced.
  auto lease = gate.admit();
  REQUIRE(lease != nullptr);
  CHECK(gate.in_flight() == 1);

  std::atomic<bool> drained{false};
  std::jthread      drain([&] {
    gate.begin_drain();
    drained.store(true, std::memory_order_release);
  });

  // The drain cannot complete while the lease is outstanding. Sampled rather than slept on: a fixed
  // sleep would make this pass on a machine where the drain simply had not been scheduled yet.
  for (int attempt = 0; attempt < 50 && !drained.load(std::memory_order_acquire); ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds{2});
  }
  CHECK_FALSE(drained.load(std::memory_order_acquire));

  // Meanwhile a *fresh* submission is refused, because the state moved as soon as the drain began.
  for (int attempt = 0; attempt < 200 && gate.state() != ch::lifecycle_state::draining; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  REQUIRE(gate.state() == ch::lifecycle_state::draining);
  CHECK(gate.admit() == nullptr);

  lease.reset();
  drain.join();
  CHECK(drained.load(std::memory_order_acquire));
  CHECK(gate.in_flight() == 0);
  CHECK(gate.admit() == nullptr);
}

TEST_CASE("no submission commits into a host that has finished draining", "[host][retirement][concurrency][SCN-2671]") {
  // The claim is that admission and draining are *serialized*, not that a flag is consulted. A run
  // that observes no late commit proves nothing on its own, so the same harness runs twice: once
  // through the gate, where a late commit must never happen, and once through an unserialized flag,
  // where one is **required** to happen. Raised to 32 submitters because a control that only
  // intermittently detects the failure it exists to detect proves nothing either.
  //
  // Both sections share one interleaving, held by latches rather than by sleeps: every submitter
  // that gets past admission parks inside its "durable write" until the test releases it, and the
  // test declares the host quiesced in between. The only difference between the sections is whether
  // the thing that declares quiescence is able to wait for those writes. A sleep-based version of
  // this would flake in both directions and prove neither.
  constexpr int submitters = 32;

  std::atomic<int>  admitted{0};
  std::atomic<int>  refused{0};
  std::atomic<int>  committed_after_drain{0};
  std::atomic<int>  inside_write{0};
  std::atomic<bool> start{false};
  std::atomic<bool> may_commit{false};
  std::atomic<bool> quiesced{false};

  // The body of one submission once it has been admitted: it is inside its durable write, and it
  // must not still be there after the host reports itself drained.
  const auto commit = [&] {
    inside_write.fetch_add(1, std::memory_order_release);
    while (!may_commit.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    if (quiesced.load(std::memory_order_acquire)) {
      committed_after_drain.fetch_add(1, std::memory_order_relaxed);
    }
    admitted.fetch_add(1, std::memory_order_relaxed);
  };

  // `submit` is taken by value and then captured by copy into each thread's closure: the
  // caller passes a temporary lambda that would otherwise be destroyed at the end of the full
  // `race(...)` expression, while the threads referencing it keep running until `start` flips.
  // A reference here (`const auto&`) dangles the instant that temporary dies -- confirmed by
  // ASan (`ctest --preset asan -R host`), which reports the resulting stack-use-after-scope.
  const auto race = [&](auto submit) {
    std::vector<std::jthread> threads;
    threads.reserve(submitters);
    for (int index = 0; index < submitters; ++index) {
      threads.emplace_back([&, submit] {
        while (!start.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        submit();
      });
    }
    return threads;
  };

  // Block until enough submitters are demonstrably *past* admission and inside their write.
  const auto await_writers_in_flight = [&] {
    while (inside_write.load(std::memory_order_acquire) < submitters / 2) {
      std::this_thread::yield();
    }
  };

  SECTION("through the admission gate, no submission commits late") {
    ch::liveness_registry registry;
    ch::admission_gate    gate;
    REQUIRE(gate.open(registry).has_value());

    auto threads = race([&] {
      auto lease = gate.admit();
      if (!lease) {
        refused.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      commit();
      // The lease is released here, by `lease` going out of scope -- after the write, never before.
    });

    start.store(true, std::memory_order_release);
    await_writers_in_flight();

    // The drain must wait for those writes, so it runs on its own thread and only then declares
    // quiescence.
    std::jthread drainer([&] {
      gate.begin_drain();
      quiesced.store(true, std::memory_order_release);
    });

    may_commit.store(true, std::memory_order_release);
    threads.clear();
    drainer.join();

    CHECK(admitted.load() + refused.load() == submitters);
    // The whole point: no acknowledged submission committed into a drained host.
    CHECK(committed_after_drain.load() == 0);
    CHECK(gate.in_flight() == 0);
    CHECK(gate.state() == ch::lifecycle_state::draining);
  }

  SECTION("through an unserialized draining flag, submissions do commit late") {
    // The positive control: the implementation the gate replaces, a plain flag read and then acted
    // on. It cannot wait for work already past its check, so it declares quiescence while those
    // writes are still in flight. If this section were quiet, the one above would be measuring
    // thread timing rather than the serialization.
    std::atomic<bool> draining{false};

    auto threads = race([&] {
      if (draining.load(std::memory_order_acquire)) {
        refused.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      commit();
    });

    start.store(true, std::memory_order_release);
    await_writers_in_flight();

    draining.store(true, std::memory_order_release);
    // Nothing here knows about the writes already past the check, so "drained" is a guess -- and
    // it is wrong, which is exactly the loss the gate exists to prevent.
    quiesced.store(true, std::memory_order_release);

    may_commit.store(true, std::memory_order_release);
    threads.clear();

    CHECK(admitted.load() + refused.load() == submitters);
    // Required, not merely permitted: without this the section above is not a control.
    CHECK(committed_after_drain.load() >= submitters / 2);
  }
}

// ---------------------------------------------------------------------------
// A lease's release is safe against the gate's destruction (SCN-2671)
// ---------------------------------------------------------------------------

TEST_CASE("a lease released after its gate is destroyed touches only state the lease keeps alive",
          "[host][retirement][SCN-2671]") {
  // The two concurrency tests above both join every submitter before the drainer, which closes the
  // deleter/destructor window by construction: no lease can still be releasing once they return.
  // This is the window they leave open, reduced to its deterministic core.
  //
  // The hazard is not the lease outliving the gate as a *value*; it is the lease's deleter still
  // *executing* when the gate is destroyed. That happens with two concurrent releases: the deleter
  // that takes the count 2 -> 1 can be preempted before it finishes while the one that takes it
  // 1 -> 0 releases `begin_drain`, whose caller then tears the gate down. Asserting that shape
  // directly needs a scheduler hook inside the deleter, so this asserts the property that makes it
  // impossible instead, and asserts it in its strongest form: the gate is destroyed *entirely*, and
  // only then is the lease released. A deleter that reached back through the gate would be reading
  // and writing freed heap here, deterministically and on one thread -- ASan reports it, with no
  // dependence on whether libc++'s condition-variable internals happen to be instrumented.
  ch::liveness_registry registry;
  auto                  gate = std::make_unique<ch::admission_gate>();
  REQUIRE(gate->open(registry).has_value());

  auto lease = gate->admit();
  REQUIRE(lease != nullptr);
  CHECK(gate->in_flight() == 1);

  gate.reset();
  lease.reset();
  CHECK(lease == nullptr);
}

TEST_CASE("a gate destroyed the instant its drain returns does not race a lease still being released",
          "[host][retirement][concurrency][SCN-2671]") {
  // The same property under the real interleaving rather than its reduction: several leases are
  // released concurrently, and the gate is destroyed by the drainer itself the moment `begin_drain`
  // reports quiescence -- the narrowest window a composition can produce, and the one task 6476
  // will produce for real when it wires an owner that retires on drain.
  //
  // Be clear about what this does and does not prove, because a test that cannot fail proves
  // nothing. It is a **regression net, not a control.** Restoring the pre-fix deleter -- reaching
  // back through the gate, with the notify after the unlock -- was measured under both the asan
  // and the tsan preset, three runs each, and it passes every time under both: the window between
  // one deleter's unlock and its next instruction is too narrow for the drainer to wake, return,
  // and destroy the gate inside it often enough to catch. The tsan result is the more interesting
  // one -- its happens-before engine does not need asan's narrow instrumentation window to flag a
  // deleter/destructor race, and still does not catch this one. The test above is the one that
  // kills that mutant, deterministically and on one thread. What this adds is coverage of
  // concurrent deleters and a destruction racing them, which the reduction cannot exercise at all
  // -- exercised here under both asan and tsan, neither of which turns it into a control.
  constexpr int iterations           = 100;
  constexpr int leases_per_iteration = 4;

  for (int iteration = 0; iteration < iterations; ++iteration) {
    ch::liveness_registry registry;
    auto                  gate = std::make_unique<ch::admission_gate>();
    REQUIRE(gate->open(registry).has_value());

    std::vector<ch::admission_lease> leases;
    leases.reserve(leases_per_iteration);
    for (int index = 0; index < leases_per_iteration; ++index) {
      auto lease = gate->admit();
      REQUIRE(lease != nullptr);
      leases.push_back(std::move(lease));
    }

    std::atomic<bool>         release{false};
    std::vector<std::jthread> releasers;
    releasers.reserve(leases_per_iteration);
    for (auto& lease : leases) {
      releasers.emplace_back([&release, held = std::move(lease)]() mutable {
        while (!release.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        // Every releaser drops its lease as close to simultaneously as the scheduler allows, so the
        // deleters genuinely overlap rather than running in a queue.
        held.reset();
      });
    }
    leases.clear();

    std::jthread drainer([&gate, &release] {
      release.store(true, std::memory_order_release);
      gate->begin_drain();
      // The owner destroys the gate the instant it is told the host is quiesced. Nothing
      // synchronizes this against the deleters that have not finished; nothing needs to.
      gate.reset();
    });
    drainer.join();
    releasers.clear();

    CHECK(gate == nullptr);
  }
}

// ---------------------------------------------------------------------------
// The retirement sequence (SCN-2670, SCN-2688)
// ---------------------------------------------------------------------------

TEST_CASE("retirement retracts the endpoint record before it releases ownership", "[host][retirement][SCN-2670]") {
  retirement_workspace workspace("sequence");
  const auto           layout = workspace.layout();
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
  record.instance_id_    = "01980000-0000-7000-8000-0000000000aa";
  record.identity_       = identity;
  record.socket_target_  = "unix:/tmp/centurion-retire.sock";
  record.pid_            = 4242;
  record.catalog_digest_ = std::string(64, 'e');
  record.ready_at_ms_    = 1'700'000'000'000;
  REQUIRE(ch::publish_endpoint_record(paths.endpoint_, record).has_value());

  ch::liveness_registry registry;
  ch::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  // Observed from inside the hooks, so the assertions are about the order things actually happened
  // in rather than about the end state -- which is identical whichever order runs.
  bool record_present_at_stop_serving = true;
  bool lock_free_at_stop_serving      = false;

  auto session = ch::host_session{.role_ = ch::bootstrap_role::owner, .record_ = record, .ownership_ = std::move(**lock)};

  bool terminated = false;
  auto report     = ch::retire_host(gate, std::move(session), paths.endpoint_,
                                    ch::retirement_hooks{.stop_serving_ =
                                                             [&] {
                                                           record_present_at_stop_serving =
                                                               std::filesystem::exists(paths.endpoint_);
                                                           // A second exclusive acquisition succeeds only if the
                                                           // owner's lock is already gone.
                                                           auto probe                = ch::acquire_startup_lock(paths.lock_);
                                                           lock_free_at_stop_serving = probe.has_value() && probe->has_value();
                                                             },
                                                         .terminate_ = [&] { terminated = true; }});

  CHECK(report.detail_.empty());
  CHECK(report.retracted_);
  CHECK(report.stopped_serving_);
  CHECK(report.ownership_released_);
  CHECK(report.terminated_);
  CHECK(terminated);

  // The ordering rule from ADR-0049: retract, *then* release. The reverse leaves a published record
  // naming a live process against a free lock, which `classify_stale_endpoint` reports as
  // `indeterminate` and refuses to reclaim -- a host that cannot be recovered by anything.
  const auto drained   = step_index(report, ch::retirement_step::drained);
  const auto retracted = step_index(report, ch::retirement_step::retracted);
  const auto serving   = step_index(report, ch::retirement_step::stopped_serving);
  const auto released  = step_index(report, ch::retirement_step::released_ownership);
  const auto ended     = step_index(report, ch::retirement_step::terminated);
  REQUIRE(released != std::string::npos);
  CHECK(drained < retracted);
  CHECK(retracted < serving);
  CHECK(serving < released);
  CHECK(released < ended);

  // Corroborated against the filesystem from inside the sequence, so a report that merely *said*
  // the right order while doing another would still fail here.
  CHECK_FALSE(record_present_at_stop_serving);
  CHECK_FALSE(lock_free_at_stop_serving);

  CHECK_FALSE(std::filesystem::exists(paths.endpoint_));
  CHECK(gate.state() == ch::lifecycle_state::stopped);
  CHECK(gate.admit() == nullptr);

  // The identity is genuinely free afterwards, so the next startup owner can take it.
  auto successor = ch::acquire_startup_lock(paths.lock_);
  REQUIRE(successor.has_value());
  CHECK(successor->has_value());
}

TEST_CASE("a retirement with no terminate hook still frees the identity and reports the omission",
          "[host][retirement][SCN-2670]") {
  // ADR-0049's first constraint: a host that stops serving but does not exit still holds its
  // `flock`, so the identity stays claimed against a host that no longer serves. Ownership is
  // therefore released before the terminator runs, and a composition that supplied no terminator is
  // reported rather than silently becoming a host that serves nothing.
  retirement_workspace workspace("no-terminate");
  const auto           layout = workspace.layout();
  std::filesystem::create_directories(layout.runtime_);
  const auto identity = ch::host_identity{.protocol_version_    = std::string(ch::canonical_protocol_version),
                                          .state_digest_        = std::string(64, 'f'),
                                          .profile_fingerprint_ = "fingerprint"};
  const auto paths    = ch::resolve_host_paths(layout, identity);

  auto lock = ch::acquire_startup_lock(paths.lock_);
  REQUIRE(lock.has_value());
  REQUIRE(lock->has_value());

  ch::liveness_registry registry;
  ch::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  auto session = ch::host_session{
      .role_ = ch::bootstrap_role::owner, .record_ = ch::host_endpoint_record{}, .ownership_ = std::move(**lock)};
  auto report =
      ch::retire_host(gate, std::move(session), paths.endpoint_, ch::retirement_hooks{.stop_serving_ = [] {}, .terminate_ = {}});

  CHECK_FALSE(report.terminated_);
  CHECK(report.ownership_released_);
  CHECK(report.detail_.contains("did not exit"));
  CHECK(report.detail_.size() <= ch::max_diagnostic_bytes);
  // The step that did not happen is not listed, which was already true of `terminated` and is now
  // true of every optional step.
  CHECK(step_index(report, ch::retirement_step::terminated) == std::string::npos);
  CHECK(step_index(report, ch::retirement_step::stopped_serving) != std::string::npos);

  // Freed regardless, so the identity is never stranded against a host that no longer serves.
  auto successor = ch::acquire_startup_lock(paths.lock_);
  REQUIRE(successor.has_value());
  CHECK(successor->has_value());
}

TEST_CASE("a retirement reports every failure and records only the steps that happened", "[host][retirement][SCN-2670]") {
  // Two independent omissions at once, which is the combination the report used to lose entirely:
  // retraction fails *and* the composition supplied no stop-serving hook, so the socket is still
  // answering on a path whose record could not be removed. Under a first-writer-wins `detail_` the
  // retraction error arrived first and the socket warning was silently dropped -- and unlike
  // `terminated_` there was no flag to fall back on, so the report both said nothing about the
  // listener and *claimed in `steps_`* that a retraction and a stop-serving had both run. Task 6476
  // builds shutdown reporting on exactly this structure.
  retirement_workspace workspace("partial-failure");
  const auto           layout = workspace.layout();
  std::filesystem::create_directories(layout.runtime_);
  const auto identity = ch::host_identity{.protocol_version_    = std::string(ch::canonical_protocol_version),
                                          .state_digest_        = std::string(64, '9'),
                                          .profile_fingerprint_ = "fingerprint"};
  const auto paths    = ch::resolve_host_paths(layout, identity);

  auto lock = ch::acquire_startup_lock(paths.lock_);
  REQUIRE(lock.has_value());
  REQUIRE(lock->has_value());

  // A non-empty directory where the record belongs: `retract_endpoint_record` removes a path, and
  // this is one it cannot remove, so the failure is the real code path rather than an injected one.
  std::filesystem::create_directories(paths.endpoint_);
  {
    std::ofstream occupant(paths.endpoint_ / "occupant");
  }
  REQUIRE(std::filesystem::exists(paths.endpoint_ / "occupant"));

  ch::liveness_registry registry;
  ch::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  bool terminated = false;
  auto session    = ch::host_session{
      .role_ = ch::bootstrap_role::owner, .record_ = ch::host_endpoint_record{}, .ownership_ = std::move(**lock)};
  auto report = ch::retire_host(gate, std::move(session), paths.endpoint_,
                                ch::retirement_hooks{.stop_serving_ = {}, .terminate_ = [&] { terminated = true; }});

  // Neither optional step ran, and neither is claimed.
  CHECK_FALSE(report.retracted_);
  CHECK_FALSE(report.stopped_serving_);
  CHECK(step_index(report, ch::retirement_step::retracted) == std::string::npos);
  CHECK(step_index(report, ch::retirement_step::stopped_serving) == std::string::npos);

  // The steps that did run are still there, still in order.
  const auto drained  = step_index(report, ch::retirement_step::drained);
  const auto released = step_index(report, ch::retirement_step::released_ownership);
  const auto ended    = step_index(report, ch::retirement_step::terminated);
  REQUIRE(drained != std::string::npos);
  REQUIRE(released != std::string::npos);
  REQUIRE(ended != std::string::npos);
  CHECK(drained < released);
  CHECK(released < ended);

  // Both diagnostics survive. The second one is the operationally important one, and it is the one
  // a first-writer-wins detail used to discard.
  CHECK(report.detail_.contains("failed to retract"));
  CHECK(report.detail_.contains("may still answer"));
  CHECK(report.detail_.size() <= ch::max_diagnostic_bytes);

  // The rest of the sequence still ran: the identity is freed and the process ended, because a
  // report that hid these failures would at least have had to stop hiding them, not stop working.
  CHECK(report.ownership_released_);
  CHECK(report.terminated_);
  CHECK(terminated);
  auto successor = ch::acquire_startup_lock(paths.lock_);
  REQUIRE(successor.has_value());
  CHECK(successor->has_value());
}
