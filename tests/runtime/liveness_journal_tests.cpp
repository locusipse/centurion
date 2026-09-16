/**
 * @file
 * @brief Durable controls for the journaled Lua liveness hold (task 6739, ADR-0054).
 *
 * `tests/lua/lua_tests.cpp` covers what the evaluator decides. This file covers what survives: that a
 * hold decision reaches durable history and occupies an ordinal in it, that a real
 * `host::liveness_registry` ends up counting **exactly one** hold for a run that suspended and
 * resumed three times, that a divergent journal fails the run as nondeterministic, that a terminal
 * run releases by every path, and that a scan of durable history re-establishes exactly the holds
 * that survive and nothing for the runs that do not.
 *
 * Two deliberate choices about what is exercised rather than reimplemented. The reconcile scan is
 * the shipped `daemon::reconcile_liveness_from_history`, not a copy of its loop written here -- a
 * copy would evidence the copy. And the registry is the real `host::liveness_registry`, which counts
 * rather than deduplicates, because that counting *is* the hazard: every assertion below is on the
 * registry's own count, never on whether an acquire call returned success. A counted-not-deduplicated
 * registry fails these cases while every individual call succeeds, which is exactly why scenario 2920
 * names the count as the thing to assert.
 *
 * @see docs/adr/0054-journaled-lua-liveness-holds.md
 * @see tests/lua/lua_tests.cpp
 */
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.async;
import centurion.crypto;
import centurion.daemon;
import centurion.host;
import centurion.lua;
import centurion.runtime.policy;
import centurion.store;
import centurion.workflow;
import std;

namespace cd = centurion::daemon;
namespace ch = centurion::host;
namespace cs = centurion::store;
namespace cw = centurion::workflow;

namespace {

/** @brief Owner-scoped temporary directory for one case's database. */
class journal_workspace {
  std::filesystem::path _path;

public:
  journal_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-liveness-journal-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~journal_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  journal_workspace(const journal_workspace&)                    = delete;
  auto operator=(const journal_workspace&) -> journal_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto journal_time(std::int64_t offset = 0) -> cs::timestamp {
  return cs::timestamp(std::chrono::milliseconds(1'790'000'000'000 + offset));
}

auto open_database(const std::filesystem::path& path) -> cs::database {
  auto database = cs::database::open(cs::options{.path_ = path});
  INFO((database.has_value() ? std::string_view{} : database.error().message()));
  REQUIRE(database.has_value());
  auto migrations = cs::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  REQUIRE(migrations->run(*database).has_value());
  return std::move(*database);
}

auto admission_snapshots() -> std::pair<std::string, std::string> {
  const auto configuration = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

constexpr std::string_view console_session = "019d0000-0000-7000-8000-000000000080";

auto execute_sql(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? "" : message));
  sqlite3_free(message);
  REQUIRE(code == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

/**
 * @brief Link a run to an authorized console session so its interactions can be answered.
 *
 * The interaction answer path requires a console lineage and refuses without one. That is the
 * authorization it exists to enforce, so the link is established rather than bypassed.
 */
auto link_console(const std::filesystem::path& path, std::string_view run_id, std::string_view suffix) -> void {
  const auto entry_id = std::format("019d0000-0000-7000-8000-500000000{}", suffix);
  execute_sql(path, std::format(R"sql(
insert or ignore into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('{}', 'principal:test', 'open', 1, 1);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
values ('{}', '{}', (select coalesce(max(sequence), 0) + 1 from console_entries where console_session_id = '{}'),
        'command_request', '{{}}', 1);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values ('{}', '{}', '{}', 'workflow_command', 1);
)sql",
                                console_session, entry_id, console_session, console_session, console_session, run_id, entry_id));
}

/** @brief Seed one runnable `lua-5.5-v4` run with the supplied source. */
auto seed_v4_run(cs::workflow_repository& repository, const std::filesystem::path& path, std::string source,
                 std::string_view suffix) -> std::string {
  const auto definition_id = std::format("019d0000-0000-7000-8000-100000000{}", suffix);
  const auto run_id        = std::format("019d0000-0000-7000-8000-200000000{}", suffix);
  REQUIRE(repository
              .insert_definition(cs::workflow_definition{
                  .id_                    = definition_id,
                  .name_                  = std::format("lua-hold-{}", suffix),
                  .version_               = 1,
                  .source_                = std::move(source),
                  .source_sha256_         = std::string(64, 'f'),
                  .lua_version_           = "5.5",
                  .engine_version_        = "lua-5.5-v4",
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = cs::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = journal_time(),
              })
              .has_value());
  const auto snapshots = admission_snapshots();
  REQUIRE(repository
              .create_run(cs::new_workflow_run{
                  .id_                    = run_id,
                  .definition_id_         = definition_id,
                  .parent_run_id_         = std::nullopt,
                  .root_run_id_           = std::nullopt,
                  .continued_from_run_id_ = std::nullopt,
                  .history_generation_    = 0,
                  .parent_command_key_    = std::nullopt,
                  .input_json_            = R"json({"value":1})json",
                  .policy_snapshot_json_  = snapshots.first,
                  .budget_snapshot_json_  = snapshots.second,
                  .auto_resume_           = true,
                  .event_id_              = std::format("019d0000-0000-7000-8000-300000000{}", suffix),
                  .correlation_id_        = run_id,
                  .started_payload_json_  = "{}",
                  .created_at_            = journal_time(1),
              })
              .has_value());
  REQUIRE(repository
              .transition_run(cs::run_transition{
                  .run_id_             = run_id,
                  .expected_status_    = cs::run_status::pending,
                  .expected_sequence_  = 1,
                  .target_status_      = cs::run_status::runnable,
                  .result_json_        = std::nullopt,
                  .error_json_         = std::nullopt,
                  .event_id_           = std::format("019d0000-0000-7000-8000-400000000{}", suffix),
                  .event_type_         = "workflow.runnable",
                  .command_key_        = std::nullopt,
                  .activity_id_        = std::nullopt,
                  .causation_event_id_ = std::nullopt,
                  .correlation_id_     = run_id,
                  .payload_json_       = "{}",
                  .created_at_         = journal_time(2),
              })
              .has_value());
  link_console(path, run_id, suffix);
  return run_id;
}

/** @brief Monotonic UUIDv7-shaped identifiers for worker-emitted events. */
class identifier_sequence {
  std::uint64_t _next{0x900};

public:
  auto operator()() -> std::string {
    return std::format("019d0000-0000-7000-8000-{:012x}", _next++);
  }
};

/** @brief Everything one case needs to drive real evaluations against real durable state. */
struct journal_harness {
  std::filesystem::path                  path_;
  cs::database                           database_;
  cs::workflow_repository                repository_;
  cs::activity_repository                activities_;
  cs::interaction_repository             interactions_;
  cw::evaluator_registry                 registry_;
  identifier_sequence                    identifiers_;
  std::shared_ptr<ch::liveness_registry> holds_registry_{std::make_shared<ch::liveness_registry>()};
  std::shared_ptr<cd::liveness_holds>    surface_;
  std::optional<cd::liveness_hold_table> table_;
  cd::liveness_journal_cursors           cursors_;

  explicit journal_harness(const std::filesystem::path& path)
      : path_(path), database_(open_database(path)), repository_(database_), activities_(database_), interactions_(database_) {
    surface_ = std::make_shared<cd::liveness_holds>(holds_registry_);
    table_.emplace(surface_);
    auto evaluator = centurion::lua::make_evaluator(centurion::lua::host_api::durable_v4, [](std::string_view) {
      return centurion::lua::contract_lookup{.registered_ = false, .authorized_ = false};
    });
    REQUIRE(evaluator.has_value());
    REQUIRE(registry_.register_evaluator({.engine_version_ = "lua-5.5-v4", .handler_ = std::move(*evaluator)}).has_value());
  }

  /** @brief Claim and evaluate at most one runnable run, synchronously. */
  auto dispatch() -> bool {
    auto worker = cw::workflow_worker::create(
        repository_, activities_, registry_, [] { return journal_time(10); }, [this] { return identifiers_(); }, &interactions_);
    REQUIRE(worker.has_value());
    centurion::async::manual_executor executor;
    centurion::async::task_scope      scope(executor);
    const auto                        claimed = worker->dispatch_one(scope);
    REQUIRE(claimed.has_value());
    CHECK(scope.join().failures_.empty());
    return *claimed;
  }

  /** @brief Re-derive holds from durable history through the shipped scan. */
  auto reconcile() -> std::size_t {
    auto derived = cd::reconcile_liveness_from_history(repository_, *table_, cursors_);
    INFO((derived.has_value() ? std::string{} : derived.error()));
    REQUIRE(derived.has_value());
    return *derived;
  }

  /**
   * @brief Forget every in-memory hold, as a process restart does, keeping only durable state.
   *
   * A crashed host releases its holds the simplest way there is: the registry dies with the process.
   * Rebuilding both from scratch is therefore a faithful model of a restart, not a shortcut around
   * one -- nothing in-memory survives, and whatever the next scan derives comes wholly from history.
   */
  auto restart() -> void {
    table_.reset();
    cursors_.clear();
    holds_registry_ = std::make_shared<ch::liveness_registry>();
    surface_        = std::make_shared<cd::liveness_holds>(holds_registry_);
    table_.emplace(surface_);
  }

  /**
   * @brief Drive a parked run to a terminal status through the transitions the store permits.
   *
   * `waiting_user` may go straight to `cancelled`, but `failed` and `nondeterministic` are only
   * reachable from `running` -- so those paths are walked rather than forced, and the run really does
   * arrive at the terminal state the way a live one would.
   */
  auto terminate(std::string_view run_id, cs::run_status target) -> void {
    const auto step = [&](cs::run_status from, cs::run_status to, std::optional<std::string> error_json) {
      auto moved = repository_.transition_run(cs::run_transition{
          .run_id_             = std::string(run_id),
          .expected_status_    = from,
          .expected_sequence_  = sequence(run_id),
          .target_status_      = to,
          .result_json_        = std::nullopt,
          .error_json_         = std::move(error_json),
          .event_id_           = identifiers_(),
          .event_type_         = "workflow.status_changed",
          .command_key_        = std::nullopt,
          .activity_id_        = std::nullopt,
          .causation_event_id_ = std::nullopt,
          .correlation_id_     = std::string(run_id),
          .payload_json_       = "{}",
          .created_at_         = journal_time(30),
      });
      INFO((moved.has_value() ? std::string_view{} : moved.error().message()));
      REQUIRE(moved.has_value());
    };
    const auto terminal_error =
        std::optional<std::string>{R"json({"code":"stopped","message":"terminal","retryable":false})json"};
    if (target == cs::run_status::cancelled) {
      step(cs::run_status::waiting_user, cs::run_status::cancelled, std::nullopt);
      return;
    }
    step(cs::run_status::waiting_user, cs::run_status::runnable, std::nullopt);
    step(cs::run_status::runnable, cs::run_status::running, std::nullopt);
    step(cs::run_status::running, target, terminal_error);
  }

  [[nodiscard]] auto status(std::string_view run_id) -> cs::run_status {
    auto current = repository_.run(run_id);
    REQUIRE(current.has_value());
    REQUIRE(current->has_value());
    return (**current).status_;
  }

  [[nodiscard]] auto sequence(std::string_view run_id) -> std::uint64_t {
    auto current = repository_.run(run_id);
    REQUIRE(current.has_value());
    REQUIRE(current->has_value());
    return (**current).last_event_sequence_;
  }

  [[nodiscard]] auto journal(std::string_view run_id) -> std::vector<cw::liveness_decision> {
    auto history = repository_.events(run_id);
    REQUIRE(history.has_value());
    auto parsed = cw::parse_liveness_journal(*history);
    INFO((parsed.has_value() ? std::string_view{} : parsed.error().message()));
    REQUIRE(parsed.has_value());
    return *parsed;
  }

  /** @brief Answer the run's single pending interaction, returning it to `runnable`. */
  auto answer(std::string_view run_id, std::string_view response) -> void {
    auto pending = interactions_.pending_for_recovery(10);
    REQUIRE(pending.has_value());
    const auto found = std::ranges::find_if(*pending, [run_id](const cs::interaction& value) { return value.run_id_ == run_id; });
    REQUIRE(found != pending->end());
    const auto payload  = std::format(R"json("{}")json", response);
    auto       answered = interactions_.answer({
        .console_session_id_    = std::string(console_session),
        .interaction_id_        = found->id_,
        .response_json_         = payload,
        .response_sha256_       = centurion::crypto::sha256_hex(payload),
        .expected_run_sequence_ = sequence(run_id),
        .event_id_              = identifiers_(),
        .correlation_id_        = std::string(run_id),
        .answered_at_           = journal_time(11),
        .rpc_request_           = {.principal_      = "principal:test",
                                   .request_id_     = identifiers_(),
                                   .api_version_    = "centurion.v1",
                                   .service_        = "centurion.v1.InteractionService",
                                   .method_         = "AnswerInteraction",
                                   .request_sha256_ = std::string(64, 'a')},
    });
    INFO((answered.has_value() ? std::string_view{} : answered.error().message()));
    REQUIRE(answered.has_value());
  }
};

/** @brief A `lua-5.5-v4` source that holds across @p waits durable interactions, then releases. */
auto holding_source(int waits, bool release) -> std::string {
  std::string source = "workflow.hold(\"worker\")\n";
  for (int wait = 0; wait < waits; ++wait) {
    source += std::format(R"lua(workflow.interact("step{}", [[{{"version":1,"prompt":"p","type":"approval"}}]])
)lua",
                          wait);
  }
  if (release) {
    source += "workflow.release(\"worker\")\n";
  }
  source += R"lua(return workflow.complete("{}"))lua";
  return source;
}

/** @brief Evidence for a host that is safely idle and past its grace, so only holds can defer it. */
auto idle_evidence(std::size_t holds) -> ch::retirement_evidence {
  return ch::retirement_evidence{
      .runnable_work_          = false,
      .reconciliation_pending_ = false,
      .armed_timer_            = false,
      .parked_interactions_    = false,
      .liveness_holds_         = holds,
      .idle_for_               = std::chrono::milliseconds{120'000},
      .idle_grace_             = ch::default_idle_retirement,
      .shutdown_requested_     = false,
  };
}

} // namespace

TEST_CASE("a Lua liveness hold survives three suspensions as exactly one counted registry hold",
          "[runtime][liveness][journal][durable][SCN-2919][SCN-2920]") {
  // Scenario 2920, asserted where the scenario says to assert it: on the registry's **count**, across
  // a real replay, not on the acquire call's return. Every evaluation re-executes the whole script
  // and reaches `workflow.hold` again; a counted-not-deduplicated registry driven by a plain host
  // function would reach three here and the host would never retire.
  journal_workspace workspace;
  journal_harness   harness(workspace.database_path());
  // Four durable waits: three of the replays below happen with the hold still held, and the fourth
  // is the one that reaches the release. Three is the floor the scenario names.
  const auto run_id = seed_v4_run(harness.repository_, workspace.database_path(), holding_source(4, true), "00a");

  // First evaluation: the decision is new, so it is journaled and the scan derives the hold.
  REQUIRE(harness.dispatch());
  CHECK(harness.status(run_id) == cs::run_status::waiting_user);
  CHECK(harness.journal(run_id) == std::vector<cw::liveness_decision>{{.label_ = "worker", .acquire_ = true}});
  CHECK(harness.reconcile() == 1U);
  CHECK(harness.holds_registry_->count() == 1U);

  // The hold is in effect while the run is suspended and no `lua_State` exists at all, which is the
  // half of scenario 2919 that an in-process assertion can establish.
  CHECK(ch::classify_retirement(idle_evidence(harness.holds_registry_->count())) == ch::retirement_decision::liveness_held);

  for (int wait = 0; wait < 3; ++wait) {
    INFO("suspension " << wait);
    harness.answer(run_id, "approve");
    REQUIRE(harness.dispatch());
    CHECK(harness.status(run_id) == cs::run_status::waiting_user);
    // The journal still carries exactly one acquire: the replayed evaluations reconstructed it and
    // decided nothing new. This is the assertion that a per-evaluation acquire would fail.
    CHECK(harness.journal(run_id).size() == 1U);
    CHECK(harness.reconcile() == 1U);
    CHECK(harness.holds_registry_->count() == 1U);
  }

  // The last evaluation reaches the release and completes the run.
  harness.answer(run_id, "approve");
  REQUIRE(harness.dispatch());
  CHECK(harness.status(run_id) == cs::run_status::completed);
  CHECK(harness.journal(run_id) ==
        std::vector<cw::liveness_decision>{{.label_ = "worker", .acquire_ = true}, {.label_ = "worker", .acquire_ = false}});
  CHECK(harness.reconcile() == 0U);
  CHECK(harness.holds_registry_->count() == 0U);
  CHECK(ch::classify_retirement(idle_evidence(harness.holds_registry_->count())) == ch::retirement_decision::retire);
}

TEST_CASE("re-deriving a Lua liveness hold on every pass does not multiply it", "[runtime][liveness][journal][SCN-2920]") {
  // The same hazard one layer out. The scan runs on the lifecycle poll cadence -- once a second by
  // default, forever -- so a reconcile that re-acquired what history reports would leak exactly as a
  // per-replay host function would, just more slowly.
  journal_workspace workspace;
  journal_harness   harness(workspace.database_path());
  const auto        run_id = seed_v4_run(harness.repository_, workspace.database_path(), holding_source(1, false), "00b");
  REQUIRE(harness.dispatch());

  for (int pass = 0; pass < 25; ++pass) {
    INFO("pass " << pass);
    CHECK(harness.reconcile() == 1U);
    CHECK(harness.holds_registry_->count() == 1U);
  }
  CHECK(harness.table_->labels(run_id) == std::vector<std::string>{"worker"});

  // The negative control, against the same registry: acquiring once per journal entry -- which is
  // what "re-establish what history says" means if it is not done by difference -- does multiply.
  // The registry counts rather than deduplicates, and this is the proof of that, not an assumption
  // about it.
  const auto journal = harness.journal(run_id);
  REQUIRE(journal.size() == 1U);
  {
    std::vector<ch::liveness_hold> naive;
    for (int pass = 0; pass < 3; ++pass) {
      naive.push_back(harness.holds_registry_->acquire("@naive/worker"));
    }
    CHECK(harness.holds_registry_->count() == 4U);
  }
  CHECK(harness.holds_registry_->count() == 1U);
}

TEST_CASE("a Lua liveness journal diverging from history fails the run as nondeterministic",
          "[runtime][liveness][journal][SCN-2921]") {
  // Scenario 2921. A replayed decision is reconstructed from durable history exactly as committed;
  // a history that does not match the reconstructed sequence fails the run rather than proceeding on
  // a divergent path.
  journal_workspace workspace;
  journal_harness   harness(workspace.database_path());
  const auto        run_id = seed_v4_run(harness.repository_, workspace.database_path(), holding_source(1, false), "00c");
  REQUIRE(harness.dispatch());
  CHECK(harness.status(run_id) == cs::run_status::waiting_user);

  // Append a second, unmatched decision to the run's committed history. The script will reach
  // `workflow.hold` exactly once on replay, so the journal now says more than the script does.
  REQUIRE(harness.repository_
              .append_run_event(cs::run_event_append{
                  .run_id_            = run_id,
                  .expected_status_   = cs::run_status::waiting_user,
                  .expected_sequence_ = harness.sequence(run_id),
                  .event_id_          = harness.identifiers_(),
                  .event_type_        = std::string(cw::liveness_journal_event_type),
                  .correlation_id_    = run_id,
                  .payload_json_      = R"json({"decisions":[{"acquire":true,"label":"smuggled"}],"schema_version":1})json",
                  .created_at_        = journal_time(20),
              })
              .has_value());
  REQUIRE(harness.journal(run_id).size() == 2U);

  harness.answer(run_id, "approve");
  REQUIRE(harness.dispatch());
  CHECK(harness.status(run_id) == cs::run_status::nondeterministic);

  // And the run is terminal, so the scan re-establishes nothing for it -- a divergence cannot leave
  // a hold behind.
  CHECK(harness.reconcile() == 0U);
  CHECK(harness.holds_registry_->count() == 0U);
}

TEST_CASE("an unchanged Lua liveness journal replays without a nondeterminism verdict",
          "[runtime][liveness][journal][SCN-2921]") {
  // The positive control for the case above: the identical shape, with the history left alone,
  // completes. Without it, "the run went nondeterministic" would be evidence of nothing in
  // particular -- a broken replay would produce the same verdict.
  journal_workspace workspace;
  journal_harness   harness(workspace.database_path());
  const auto        run_id = seed_v4_run(harness.repository_, workspace.database_path(), holding_source(1, false), "00d");
  REQUIRE(harness.dispatch());
  harness.answer(run_id, "approve");
  REQUIRE(harness.dispatch());
  CHECK(harness.status(run_id) == cs::run_status::completed);
}

TEST_CASE("a terminal run releases its Lua liveness hold without executing a release statement",
          "[runtime][liveness][journal][SCN-2922]") {
  // Scenario 2922. The workflow below never reaches a release -- it is cancelled while parked -- and
  // the hold is released anyway, because release is driven by the run reaching a terminal state.
  // Failure and nondeterminism are asserted alongside cancellation, because "by every path" is the
  // claim and one path passing proves only that one path works.
  const auto terminal_states = std::vector<std::pair<std::string_view, cs::run_status>>{
      {"cancelled", cs::run_status::cancelled},
      {"failed", cs::run_status::failed},
      {"nondeterministic", cs::run_status::nondeterministic},
  };
  for (const auto& [name, target] : terminal_states) {
    INFO(name);
    journal_workspace workspace;
    journal_harness   harness(workspace.database_path());
    const auto        run_id = seed_v4_run(harness.repository_, workspace.database_path(), holding_source(1, true), "00e");
    REQUIRE(harness.dispatch());
    CHECK(harness.reconcile() == 1U);
    CHECK(harness.holds_registry_->count() == 1U);

    harness.terminate(run_id, target);

    // The run never ran `workflow.release`; the journal still records only the acquire. The hold goes
    // away regardless, which is the point.
    CHECK(harness.journal(run_id) == std::vector<cw::liveness_decision>{{.label_ = "worker", .acquire_ = true}});
    CHECK(harness.reconcile() == 0U);
    CHECK(harness.holds_registry_->count() == 0U);
    CHECK(ch::classify_retirement(idle_evidence(harness.holds_registry_->count())) == ch::retirement_decision::retire);
  }
}

TEST_CASE("a parked Lua workflow that takes no liveness hold retains nothing", "[runtime][liveness][journal][SCN-2923]") {
  // Scenario 2923. A durably parked interaction is not a retention, exactly as it was not before M6.
  // Asserted against a run that is genuinely parked -- not merely absent -- so "nothing is held"
  // cannot pass because there was nothing to hold.
  journal_workspace workspace;
  journal_harness   harness(workspace.database_path());
  const auto        run_id = seed_v4_run(harness.repository_, workspace.database_path(),
                                         R"lua(workflow.interact("step", [[{"version":1,"prompt":"p","type":"approval"}]])
return workflow.complete("{}"))lua",
                                         "00f");
  REQUIRE(harness.dispatch());
  CHECK(harness.status(run_id) == cs::run_status::waiting_user);
  CHECK(harness.journal(run_id).empty());
  CHECK(harness.reconcile() == 0U);
  CHECK(harness.holds_registry_->count() == 0U);
  CHECK(harness.table_->labels(run_id).empty());

  // The parked work still resumes and completes, so the non-retention is not the run having been
  // abandoned.
  harness.answer(run_id, "approve");
  REQUIRE(harness.dispatch());
  CHECK(harness.status(run_id) == cs::run_status::completed);
}

TEST_CASE("a restart re-establishes surviving Lua liveness holds and nothing for released or terminated runs",
          "[runtime][liveness][journal][recovery][SCN-2926][SCN-2927]") {
  // Scenarios 2926 and 2927 together, because the interesting claim is the *difference* between them:
  // the same scan, over the same history, must re-establish one run's hold and not another's. A test
  // that only checked the surviving run would pass for a scan that re-established everything.
  journal_workspace workspace;
  journal_harness   harness(workspace.database_path());
  const auto        surviving  = seed_v4_run(harness.repository_, workspace.database_path(), holding_source(1, false), "010");
  const auto        released   = seed_v4_run(harness.repository_, workspace.database_path(), holding_source(1, true), "011");
  const auto        terminated = seed_v4_run(harness.repository_, workspace.database_path(), holding_source(1, false), "012");

  REQUIRE(harness.dispatch());
  REQUIRE(harness.dispatch());
  REQUIRE(harness.dispatch());
  CHECK(harness.reconcile() == 3U);

  // The released run runs to completion, recording its release; the terminated one is cancelled while
  // still holding; the surviving one stays parked.
  harness.answer(released, "approve");
  REQUIRE(harness.dispatch());
  CHECK(harness.status(released) == cs::run_status::completed);
  harness.terminate(terminated, cs::run_status::cancelled);

  // Everything in memory is thrown away, as a crash does. What comes back must come from history.
  harness.restart();
  CHECK(harness.holds_registry_->count() == 0U);

  CHECK(harness.reconcile() == 1U);
  CHECK(harness.holds_registry_->count() == 1U);
  CHECK(harness.table_->labels(surviving) == std::vector<std::string>{"worker"});
  CHECK(harness.table_->labels(released).empty());
  CHECK(harness.table_->labels(terminated).empty());

  // The count equals the number of non-terminal runs still holding, which is the form scenario 2927
  // states it in. A stale journal entry cannot wedge a daemon into never retiring: the surviving run
  // reaching a terminal state is enough.
  harness.terminate(surviving, cs::run_status::cancelled);
  CHECK(harness.reconcile() == 0U);
  CHECK(ch::classify_retirement(idle_evidence(harness.holds_registry_->count())) == ch::retirement_decision::retire);
}

TEST_CASE("a malformed Lua liveness journal entry is refused rather than read as an absent hold",
          "[runtime][liveness][journal][SCN-2927]") {
  // "Absent" is what makes a hold retire, so a decision the scan cannot read must stop the scan
  // rather than silently become one fewer reason to stay alive. Asserted through the shipped scan,
  // which is what a daemon actually calls.
  journal_workspace workspace;
  journal_harness   harness(workspace.database_path());
  const auto        run_id = seed_v4_run(harness.repository_, workspace.database_path(), holding_source(1, false), "013");
  REQUIRE(harness.dispatch());
  REQUIRE(harness.repository_
              .append_run_event(cs::run_event_append{
                  .run_id_            = run_id,
                  .expected_status_   = cs::run_status::waiting_user,
                  .expected_sequence_ = harness.sequence(run_id),
                  .event_id_          = harness.identifiers_(),
                  .event_type_        = std::string(cw::liveness_journal_event_type),
                  .correlation_id_    = run_id,
                  .payload_json_      = R"json({"decisions":[{"acquire":true,"label":"bad label"}],"schema_version":1})json",
                  .created_at_        = journal_time(50),
              })
              .has_value());
  harness.cursors_.clear();
  auto refused = cd::reconcile_liveness_from_history(harness.repository_, *harness.table_, harness.cursors_);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().contains("liveness journal decision is malformed"));
}

TEST_CASE("deriving Lua liveness labels folds acquires and releases in commit order", "[runtime][liveness][journal][unit]") {
  // The fold itself, isolated. Every case here is one a real journal can produce, and each would be a
  // distinct production bug if it folded the other way.
  using entry = cd::liveness_journal_entry;
  CHECK(cd::derive_liveness_labels(std::vector<entry>{}).empty());
  CHECK(cd::derive_liveness_labels(std::vector<entry>{{"a", true}}) == std::vector<std::string>{"a"});
  // A duplicate acquire is one label, not two: the registry would count two.
  CHECK(cd::derive_liveness_labels(std::vector<entry>{{"a", true}, {"a", true}}) == std::vector<std::string>{"a"});
  CHECK(cd::derive_liveness_labels(std::vector<entry>{{"a", true}, {"a", false}}).empty());
  // Re-acquired after a release: order matters, and the last word wins.
  CHECK(cd::derive_liveness_labels(std::vector<entry>{{"a", true}, {"a", false}, {"a", true}}) == std::vector<std::string>{"a"});
  // A release with no matching acquire is not an error and removes nothing else.
  CHECK(cd::derive_liveness_labels(std::vector<entry>{{"b", false}, {"a", true}}) == std::vector<std::string>{"a"});
  CHECK(cd::derive_liveness_labels(std::vector<entry>{{"a", true}, {"b", true}, {"a", false}}) == std::vector<std::string>{"b"});
}
