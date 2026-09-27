// The recorded launch: lease and ledger around a supervised run (task 6937,
// shared with the provider family).

#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.async;
import centurion.exec;
import centurion.recorded_launch;
import centurion.store;
import std;

namespace {

using centurion::recorded_launch::launch;
using centurion::recorded_launch::launch_record;
using centurion::recorded_launch::recorded_outcome;
using centurion::store::command_terminal_class;

constexpr std::string_view sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

auto id(std::uint64_t value) -> std::string {
  return std::format("019c0000-0000-7000-8000-{:012x}", value);
}

void seed(const std::filesystem::path& path, std::string_view sql) {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_exec(connection, "pragma foreign_keys = on", nullptr, nullptr, nullptr) == SQLITE_OK);
  char*      message{};
  const auto status   = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  const auto reported = message == nullptr ? std::string{} : std::string(message);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  INFO(sql);
  INFO(reported);
  REQUIRE(status == SQLITE_OK);
}

auto scalar_text(const std::filesystem::path& path, std::string_view sql) -> std::string {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement{};
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &statement, nullptr) == SQLITE_OK);
  std::string value = "<no row>";
  if (sqlite3_step(statement) == SQLITE_ROW) {
    const auto* text = sqlite3_column_text(statement, 0);
    value            = text == nullptr ? "<null>" : reinterpret_cast<const char*>(text);
  }
  sqlite3_finalize(statement);
  sqlite3_close(connection);
  return value;
}

/** @brief A migrated database with the rows an execution must reference, and a scratch directory. */
class fixture {
  std::filesystem::path _root;

public:
  explicit fixture(std::string_view name)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-recorded-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
    auto database = centurion::store::database::open(centurion::store::options{.path_ = database_path()});
    REQUIRE(database.has_value());
    auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
    REQUIRE(migrations.has_value());
    REQUIRE(migrations->run(*database).has_value());
    const auto at = 1'770'000'000'000LL;
    seed(database_path(), std::format(R"sql(
insert into workflow_definitions (id, name, version, source, source_sha256, lua_version, engine_version, origin, created_at)
values ('{0}', 'recorded', 1, 'return 1', '{1}', '5.5', '1', 'builtin', {2});
insert into workflow_runs (id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
  budget_snapshot_json, auto_resume, created_at, updated_at)
values ('{3}', '{0}', '{3}', 'running', '{{}}', '{{}}', '{{}}', 1, {2}, {2});
insert into activities (id, run_id, command_key, activity_type, effect_class, reconciliation_policy_json,
  late_result_policy_json, status, input_json, input_sha256, retry_policy_json, created_at)
values ('{4}', '{3}', 'exec-1', 'command.exec', 'at_most_once', '{{}}', '{{}}', 'pending', '{{}}', '{1}', '{{}}', {2});
insert into activity_attempts (id, activity_id, ordinal, worker_id, lease_generation, dispatch_state, status, started_at)
values ('{5}', '{4}', 1, 'worker-1', 1, 'dispatched', 'running', {2}),
       ('{6}', '{4}', 2, 'worker-1', 2, 'dispatched', 'running', {2});
insert into command_policies (id, entry_name, revision, digest, content_json, recorded_at)
values ('{7}', 'recorded.entry', 1, '{1}', '{{}}', {2});
insert into workspaces (id, kind, workspace_key, canonical_host_path, canonical_daemon_path, mount_mode,
  registration_mode, status, created_at, updated_at)
values ('{8}', 'registered_root', 'recorded-{8}', '/tmp/recorded', '/tmp/recorded', 'read_write', 'host_native', 'active', {2}, {2});
)sql",
                                      id(1), sha, at, id(2), id(3), id(4), id(5), id(6), id(7)));
  }
  ~fixture() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  fixture(const fixture&)                    = delete;
  auto operator=(const fixture&) -> fixture& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _root / "centurion.db";
  }
  [[nodiscard]] auto root() const -> const std::filesystem::path& {
    return _root;
  }

  [[nodiscard]] auto record(std::string attempt = id(4)) const -> launch_record {
    return launch_record{.database_          = centurion::store::options{.path_ = database_path()},
                         .activity_id_       = id(3),
                         .attempt_id_        = std::move(attempt),
                         .workspace_id_      = id(7),
                         .kind_              = centurion::store::command_kind::command,
                         .policy_entry_name_ = "recorded.entry",
                         .policy_digest_     = std::string(sha),
                         .network_access_    = centurion::store::network_access::none};
  }

  [[nodiscard]] auto request(std::filesystem::path executable, std::vector<std::string> arguments) const
      -> centurion::exec::command_request {
    return centurion::exec::command_request{.executable_        = std::move(executable),
                                            .arguments_         = std::move(arguments),
                                            .working_directory_ = _root,
                                            .environment_       = {},
                                            .deadline_          = std::chrono::seconds{20},
                                            .termination_grace_ = std::chrono::milliseconds{250},
                                            .output_limit_      = 1U << 16U,
                                            .limits_            = {},
                                            .transcript_        = std::nullopt,
                                            .scratch_           = std::nullopt};
  }

  [[nodiscard]] auto column(std::string_view execution_id, std::string_view column) const -> std::string {
    return scalar_text(database_path(), std::format("select {} from command_executions where id = '{}'", column, execution_id));
  }
};

auto exit_status_class(const centurion::exec::command_outcome& outcome) -> command_terminal_class {
  return outcome.disposition_ == centurion::exec::disposition::exited && outcome.exit_status_ == 0
             ? command_terminal_class::completed
             : command_terminal_class::failed;
}

auto run_launch(launch_record record, centurion::exec::command_request request,
                std::optional<std::expected<recorded_outcome, std::string>>& result) -> centurion::async::task<void> {
  const centurion::exec::launch_observer observer;
  result = co_await launch(std::move(record), std::move(request), observer, exit_status_class);
}

auto launched(launch_record record, centurion::exec::command_request request) -> std::expected<recorded_outcome, std::string> {
  centurion::async::thread_executor                           executor;
  centurion::async::task_scope                                scope(executor);
  std::optional<std::expected<recorded_outcome, std::string>> result;
  REQUIRE(scope.spawn(run_launch(std::move(record), std::move(request), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

} // namespace

TEST_CASE("a completed launch is recorded with its evidence, and frees the workspace", "[recorded_launch][6937]") {
  const fixture test("completed");
  auto          outcome = launched(test.record(), test.request("/bin/echo", {"recorded"}));
  INFO((outcome.has_value() ? std::string{} : outcome.error()));
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->process_.has_value());
  CHECK_FALSE(outcome->workspace_busy_);

  CHECK(test.column(outcome->execution_id_, "terminal_class") == "completed");
  CHECK(test.column(outcome->execution_id_, "exit_status") == "0");
  CHECK(test.column(outcome->execution_id_, "standard_output_bytes") == "9");
  CHECK(test.column(outcome->execution_id_, "executable_path") == "/bin/echo");
  CHECK(test.column(outcome->execution_id_, "argument_digest") ==
        centurion::recorded_launch::argument_digest(test.request("/bin/echo", {"recorded"})));
  // Released with the outcome: nothing holds the workspace now.
  CHECK(scalar_text(test.database_path(), "select count(*) from workspace_execution_leases") == "0");
}

TEST_CASE("the caller decides what a finished child means", "[recorded_launch][6937]") {
  const fixture test("failed");
  auto          outcome = launched(test.record(), test.request("/bin/sh", {"-c", "exit 3"}));
  REQUIRE(outcome.has_value());
  CHECK(test.column(outcome->execution_id_, "terminal_class") == "failed");
  CHECK(test.column(outcome->execution_id_, "exit_status") == "3");
}

TEST_CASE("a stopped child that exits on its own is recorded with its exit status", "[recorded_launch][6600]") {
  // A stop request ends the group with SIGTERM; a child that traps it and
  // exits reports a status, not a signal. The disposition says cancelled,
  // but the ledger must record what wait() actually returned.
  const fixture test("stopped");
  auto          request = test.request("/bin/sh", {"-c", "trap 'exit 7' TERM; echo ready; while :; do sleep 0.05; done"});
  std::optional<std::expected<recorded_outcome, std::string>> result;
  const auto stopping = [&result, &request, &test]() -> centurion::async::task<void> {
    centurion::exec::launch_observer observer;
    observer.on_output = [](std::string_view) { return false; };
    result = co_await launch(test.record(), std::move(request), observer,
                             [](const centurion::exec::command_outcome&) { return command_terminal_class::cancelled; });
  };
  {
    centurion::async::thread_executor executor;
    centurion::async::task_scope      scope(executor);
    REQUIRE(scope.spawn(stopping()));
    CHECK(scope.join().failures_.empty());
  }
  REQUIRE(result.has_value());
  INFO((result->has_value() ? std::string{} : result->error()));
  REQUIRE(result->has_value());
  REQUIRE((*result)->process_.has_value());
  CHECK((*result)->process_->exit_status_ == 7);
  CHECK(test.column((*result)->execution_id_, "terminal_class") == "cancelled");
  CHECK(test.column((*result)->execution_id_, "exit_status") == "7");
  CHECK(test.column((*result)->execution_id_, "termination_signal") == "<null>");
}

TEST_CASE("a held workspace records workspace_busy and spawns nothing", "[recorded_launch][6937]") {
  // Tech spec D13: contention fails without queueing, and a refused launch
  // must not have started anything.
  const fixture test("busy");
  auto          database = centurion::store::database::open({.path_ = test.database_path()});
  REQUIRE(database.has_value());
  centurion::store::command_execution_repository ledger(*database);
  auto held = ledger.begin(centurion::store::command_execution_request{.id_           = id(0x100),
                                                                       .activity_id_  = id(3),
                                                                       .attempt_id_   = id(5),
                                                                       .workspace_id_ = id(7),
                                                                       .kind_         = centurion::store::command_kind::command,
                                                                       .policy_entry_name_    = "recorded.entry",
                                                                       .policy_digest_        = std::string(sha),
                                                                       .executable_path_      = "/bin/echo",
                                                                       .argument_digest_      = std::string(sha),
                                                                       .intent_operation_key_ = "holder",
                                                                       .network_access_ = centurion::store::network_access::none,
                                                                       .started_at_     = centurion::store::timestamp{}},
                           centurion::store::timestamp{} + std::chrono::hours{1});
  REQUIRE(held.has_value());
  REQUIRE(held->admitted_);

  const auto marker  = test.root() / "ran";
  auto       outcome = launched(test.record(), test.request("/bin/sh", {"-c", std::format("touch {}", marker.string())}));
  REQUIRE(outcome.has_value());
  CHECK(outcome->workspace_busy_);
  CHECK_FALSE(outcome->process_.has_value());
  CHECK_FALSE(std::filesystem::exists(marker));
  CHECK(test.column(outcome->execution_id_, "terminal_class") == "workspace_busy");
}

TEST_CASE("a launch that cannot start is recorded spawn_failed and frees the workspace", "[recorded_launch][6937]") {
  const fixture test("spawn");
  auto          outcome = launched(test.record(), test.request(test.root() / "no-such-binary", {}));
  REQUIRE(outcome.has_value());
  CHECK(outcome->spawn_error_.has_value());
  CHECK(test.column(outcome->execution_id_, "terminal_class") == "spawn_failed");
  CHECK(scalar_text(test.database_path(), "select count(*) from workspace_execution_leases") == "0");
}

TEST_CASE("the argument digest separates arguments", "[recorded_launch][6937]") {
  const fixture test("digest");
  // Concatenated, these would be the same bytes; NUL-separated they are not.
  CHECK(centurion::recorded_launch::argument_digest(test.request("/bin/echo", {"ab"})) !=
        centurion::recorded_launch::argument_digest(test.request("/bin/echo", {"a", "b"})));
  CHECK(centurion::recorded_launch::argument_digest(test.request("/bin/echo", {"x"})) !=
        centurion::recorded_launch::argument_digest(test.request("/bin/ech", {"ox"})));
}

TEST_CASE("a launch that stages a transcript still records its outcome", "[recorded_launch][6591]") {
  // transcript_artifact_id references a PUBLISHED artifact (migration 0029).
  // A staged transcript is not one yet, so its object key must not be
  // written there: doing so failed the foreign key and lost the outcome row.
  const fixture test("staged");
  std::filesystem::create_directories(test.root() / "staging");
  auto request        = test.request("/bin/echo", {"staged"});
  request.transcript_ = centurion::exec::transcript_staging{.directory_ = test.root() / "staging", .object_key_ = "attempt.log"};
  auto outcome        = launched(test.record(), std::move(request));
  INFO((outcome.has_value() ? std::string{} : outcome.error()));
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->process_.has_value());
  REQUIRE(outcome->process_->transcript_.has_value());
  CHECK(test.column(outcome->execution_id_, "terminal_class") == "completed");
  CHECK(test.column(outcome->execution_id_, "transcript_artifact_id") == "<null>");
  CHECK(std::filesystem::exists(test.root() / "staging" / "attempt.log"));
}

TEST_CASE("an unconfirmed force termination is recorded and keeps the workspace lease", "[recorded_launch][6940]") {
  // Decision 1153 / ADR-0072: the supervisor could not confirm the group
  // gone, so a survivor may still write to the workspace. The outcome is
  // recorded, flagged, and the lease stays held for the survivor check.
  const fixture                                               test("unconfirmed");
  std::optional<std::expected<recorded_outcome, std::string>> result;
  const auto                                                  unconfirmed =
      [](const centurion::exec::command_request&,
         const centurion::exec::launch_observer&) -> std::expected<centurion::exec::command_outcome, centurion::exec::error> {
    centurion::exec::command_outcome outcome;
    outcome.disposition_        = centurion::exec::disposition::timed_out;
    outcome.termination_signal_ = 9;
    outcome.termination_        = centurion::exec::termination_confirmation::unconfirmed;
    return outcome;
  };
  const auto launching = [&]() -> centurion::async::task<void> {
    const centurion::exec::launch_observer observer;
    result = co_await launch(
        test.record(), test.request("/bin/echo", {"never-run"}), observer,
        [](const centurion::exec::command_outcome&) { return command_terminal_class::timed_out; }, {}, unconfirmed);
  };
  {
    centurion::async::thread_executor executor;
    centurion::async::task_scope      scope(executor);
    REQUIRE(scope.spawn(launching()));
    CHECK(scope.join().failures_.empty());
  }
  REQUIRE(result.has_value());
  INFO((result->has_value() ? std::string{} : result->error()));
  REQUIRE(result->has_value());
  CHECK(test.column((*result)->execution_id_, "terminal_class") == "timed_out");
  CHECK(test.column((*result)->execution_id_, "termination_unconfirmed") == "1");
  CHECK(scalar_text(test.database_path(), "select count(*) from workspace_execution_leases") == "1");
}

TEST_CASE("a launch records what run inspection reads: model and staged transcript", "[recorded_launch][6605]") {
  // Decision 1157: inspection names the child's process group and the model
  // a provider ran with, and points at the staged transcript.
  const fixture test("inspected");
  std::filesystem::create_directories(test.root() / "staging");
  auto record   = test.record();
  record.model_ = "fixture-model-1";
  auto request  = test.request("/bin/echo", {"inspected"});
  request.transcript_ =
      centurion::exec::transcript_staging{.directory_ = test.root() / "staging", .object_key_ = "inspected.log"};
  auto outcome = launched(std::move(record), std::move(request));
  REQUIRE(outcome.has_value());
  CHECK(test.column(outcome->execution_id_, "model") == "fixture-model-1");
  CHECK(test.column(outcome->execution_id_, "transcript_staged_key") == "inspected.log");
  // Process identity is not copied into the ledger (ADR-0045/0046): it is
  // read from the attempt's identity checkpoint, which this launch did not
  // publish.

  // And the listing returns it with everything filled.
  auto database = centurion::store::database::open({.path_ = test.database_path()});
  REQUIRE(database.has_value());
  centurion::store::command_execution_repository ledger(*database);
  auto                                           listed = ledger.list_for_run(id(2), std::nullopt, 10);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1U);
  const auto& row = listed->front();
  CHECK(row.id_ == outcome->execution_id_);
  CHECK(row.terminal_class_ == std::optional<std::string>{"completed"});
  CHECK(row.model_ == std::optional<std::string>{"fixture-model-1"});
  CHECK_FALSE(row.process_group_.has_value());
  CHECK(row.transcript_staged_key_ == std::optional<std::string>{"inspected.log"});
  CHECK(row.standard_output_bytes_ == 10U);
  CHECK(row.workspace_id_ == std::optional<std::string>{id(7)});
}

TEST_CASE("a run's launches page oldest first", "[recorded_launch][6605]") {
  const fixture            test("paging");
  std::vector<std::string> launched_ids;
  for (const auto* attempt : {"a", "b", "c"}) {
    // Each on its own attempt row would need seeding; the lease is on the
    // workspace, so run them without one.
    auto record          = test.record(attempt == std::string_view{"a"} ? id(4) : id(5));
    record.workspace_id_ = std::nullopt;
    auto outcome         = launched(std::move(record), test.request("/bin/echo", {attempt}));
    REQUIRE(outcome.has_value());
    launched_ids.push_back(outcome->execution_id_);
  }
  auto database = centurion::store::database::open({.path_ = test.database_path()});
  REQUIRE(database.has_value());
  centurion::store::command_execution_repository ledger(*database);
  auto                                           first = ledger.list_for_run(id(2), std::nullopt, 2);
  REQUIRE(first.has_value());
  REQUIRE(first->size() == 2U);
  CHECK(first->at(0).id_ == launched_ids[0]);
  CHECK(first->at(1).id_ == launched_ids[1]);
  auto second = ledger.list_for_run(id(2), first->back().id_, 2);
  REQUIRE(second.has_value());
  REQUIRE(second->size() == 1U);
  CHECK(second->front().id_ == launched_ids[2]);
  auto other_run = ledger.list_for_run(id(99), std::nullopt, 10);
  REQUIRE(other_run.has_value());
  CHECK(other_run->empty());
}
