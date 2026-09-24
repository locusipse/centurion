// @file command_observation_tests.cpp
// @brief Output observations and recovery resolution on the ledger (task 5794).
//
// Migration 0029 recorded how a command ENDED. These columns record how much
// it said, whether either stream was cut short, and what a reconciler later
// concluded — three questions the transcript cannot answer, because a
// transcript can be absent, expired, or truncated with no trace left in the
// ledger itself.

#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

using centurion::store::command_execution_outcome;
using centurion::store::command_execution_repository;
using centurion::store::command_execution_request;
using centurion::store::command_kind;
using centurion::store::command_terminal_class;
using centurion::store::recovery_resolution;

class observation_workspace {
  std::filesystem::path _path;

public:
  explicit observation_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-observe-{}-{}", name,
                          std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }
  ~observation_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }
  observation_workspace(const observation_workspace&)                    = delete;
  auto operator=(const observation_workspace&) -> observation_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto observe_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'790'000'000'000 + offset));
}

auto observe_uuid(std::uint64_t value) -> std::string {
  return std::format("019d0000-0000-7000-8000-{:012x}", value);
}

constexpr std::string_view sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

void seed(const std::filesystem::path& path, std::string_view sql) {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_exec(connection, "pragma foreign_keys = on", nullptr, nullptr, nullptr) == SQLITE_OK);
  char*      message{};
  const auto status   = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  const auto reported = message == nullptr ? std::string{} : std::string(message);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  INFO(reported);
  REQUIRE(status == SQLITE_OK);
}

auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query{};
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  const auto value = sqlite3_column_int64(query, 0);
  sqlite3_finalize(query);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return value;
}

struct fixture {
  observation_workspace      workspace;
  centurion::store::database connection;
  std::string                activity_id = observe_uuid(0x03);
  std::string                attempt_id  = observe_uuid(0x04);

  explicit fixture(std::string_view name) : workspace(name), connection(open()) {
    auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
    REQUIRE(migrations.has_value());
    REQUIRE(migrations->run(connection).has_value());
    const auto path = workspace.database_path();
    const auto now  = observe_time().time_since_epoch().count();
    seed(path, std::format(R"sql(
insert into workflow_definitions (id, name, version, source, source_sha256, lua_version, engine_version, origin, created_at)
values ('{}', 'observe-tests', 1, 'return 1', '{}', '5.5', '1', 'builtin', {});
)sql",
                           observe_uuid(0x01), sha, now));
    seed(path, std::format(R"sql(
insert into workflow_runs (id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
  budget_snapshot_json, auto_resume, created_at, updated_at)
values ('{0}', '{1}', '{0}', 'running', '{{}}', '{{}}', '{{}}', 1, {2}, {2});
)sql",
                           observe_uuid(0x02), observe_uuid(0x01), now));
    seed(path, std::format(R"sql(
insert into activities (id, run_id, command_key, activity_type, effect_class, reconciliation_policy_json,
  late_result_policy_json, status, input_json, input_sha256, retry_policy_json, created_at)
values ('{}', '{}', 'exec-1', 'command.exec', 'at_most_once', '{{}}', '{{}}', 'pending', '{{}}', '{}', '{{}}', {});
)sql",
                           activity_id, observe_uuid(0x02), sha, now));
    seed(path, std::format(R"sql(
insert into activity_attempts (id, activity_id, ordinal, worker_id, lease_generation, dispatch_state, status, started_at)
values ('{}', '{}', 1, 'worker-1', 1, 'dispatched', 'running', {});
)sql",
                           attempt_id, activity_id, now));
    seed(path, std::format(R"sql(
insert into command_policies (id, entry_name, revision, digest, content_json, recorded_at)
values ('{}', 'planar.cli', 1, '{}', '{{}}', {});
)sql",
                           observe_uuid(0x05), sha, now));
  }

  [[nodiscard]] auto path() const -> std::filesystem::path {
    return workspace.database_path();
  }

  [[nodiscard]] auto request(std::string_view id) const -> command_execution_request {
    return command_execution_request{
        .id_                   = std::string(id),
        .activity_id_          = activity_id,
        .attempt_id_           = attempt_id,
        .workspace_id_         = std::nullopt,
        .kind_                 = command_kind::command,
        .policy_entry_name_    = "planar.cli",
        .policy_digest_        = std::string(sha),
        .executable_path_      = "/bin/echo",
        .argument_digest_      = std::string(sha),
        .intent_operation_key_ = "exec-1/attempt-1",
        .network_access_       = centurion::store::network_access::none,
        .started_at_           = observe_time(),
    };
  }

private:
  auto open() -> centurion::store::database {
    auto opened = centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path()});
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }
};

auto ended(std::size_t out_bytes, std::size_t err_bytes, bool out_cut, bool err_cut) -> command_execution_outcome {
  return command_execution_outcome{
      .terminal_class_         = command_terminal_class::completed,
      .exit_status_            = 0,
      .termination_signal_     = std::nullopt,
      .transcript_artifact_id_ = std::nullopt,
      .usage_json_             = std::nullopt,
      .standard_output_bytes_  = out_bytes,
      .standard_error_bytes_   = err_bytes,
      .output_truncated_       = out_cut,
      .error_truncated_        = err_cut,
      .completed_at_           = observe_time(50),
  };
}

} // namespace

TEST_CASE("how much a command said is recorded per stream", "[store][observation][5794]") {
  fixture                      fx("bytes");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(fx.request(observe_uuid(0x100)), observe_time(1))->admitted_);
  REQUIRE(executions.finish(observe_uuid(0x100), ended(2048, 17, false, false)).has_value());

  CHECK(scalar(fx.path(), std::format("select standard_output_bytes from command_executions where id = '{}'",
                                      observe_uuid(0x100))) == 2048);
  CHECK(scalar(fx.path(), std::format("select standard_error_bytes from command_executions where id = '{}'",
                                      observe_uuid(0x100))) == 17);
}

TEST_CASE("truncation is recorded per stream, not inferred from the byte count",
          "[store][observation][5794]") {
  // A count sitting exactly at the ceiling cannot be told from a command that
  // happened to stop there, and one stream can be cut while the other is
  // whole — "the transcript is short" reads differently depending on which.
  fixture                      fx("truncation");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(fx.request(observe_uuid(0x110)), observe_time(1))->admitted_);
  REQUIRE(executions.finish(observe_uuid(0x110), ended(1024, 1024, true, false)).has_value());

  CHECK(scalar(fx.path(), std::format("select output_truncated from command_executions where id = '{}'",
                                      observe_uuid(0x110))) == 1);
  CHECK(scalar(fx.path(), std::format("select error_truncated from command_executions where id = '{}'",
                                      observe_uuid(0x110))) == 0);
}

TEST_CASE("a running execution has recorded no observations yet", "[store][observation][5794]") {
  // The defaults must read as "nothing observed" rather than as a command that
  // said nothing, which is why they are zero and false rather than absent.
  fixture                      fx("running");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(fx.request(observe_uuid(0x120)), observe_time(1))->admitted_);

  CHECK(scalar(fx.path(), std::format("select standard_output_bytes from command_executions where id = '{}'",
                                      observe_uuid(0x120))) == 0);
  CHECK(scalar(fx.path(), std::format("select output_truncated from command_executions where id = '{}'",
                                      observe_uuid(0x120))) == 0);
}

TEST_CASE("nobody having looked is not a recovery conclusion", "[store][observation][5794]") {
  // Empty and `no_effect_admitted` are different facts: one is silence, the
  // other is a proof that the command never started. A reader conflating them
  // would act on a proof nobody made.
  fixture                      fx("unexamined");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(fx.request(observe_uuid(0x130)), observe_time(1))->admitted_);

  auto unexamined = executions.recovery_resolution_of(observe_uuid(0x130));
  REQUIRE(unexamined.has_value());
  CHECK_FALSE(unexamined->has_value());
}

TEST_CASE("a provisional conclusion can be refined", "[store][observation][5794]") {
  // A reconciler that finds progress but no outcome says `unresolved`; if
  // terminal evidence arrives later, it must be able to say so.
  fixture                      fx("refined");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(fx.request(observe_uuid(0x140)), observe_time(1))->admitted_);

  REQUIRE(executions.resolve_recovery(observe_uuid(0x140), recovery_resolution::unresolved, observe_time(10)).has_value());
  auto first = executions.recovery_resolution_of(observe_uuid(0x140));
  REQUIRE(first.has_value());
  REQUIRE(first->has_value());
  CHECK(**first == recovery_resolution::unresolved);

  REQUIRE(executions.resolve_recovery(observe_uuid(0x140), recovery_resolution::resolved, observe_time(20)).has_value());
  auto refined = executions.recovery_resolution_of(observe_uuid(0x140));
  REQUIRE(refined.has_value());
  REQUIRE(refined->has_value());
  CHECK(**refined == recovery_resolution::resolved);
}

TEST_CASE("a proven conclusion cannot be replaced", "[store][observation][5794]") {
  // `resolved` and `no_effect_admitted` are both proofs — one that the effect
  // happened, one that it provably never started. Overwriting either would
  // discard the evidence that established it.
  fixture                      fx("proven");
  command_execution_repository executions(fx.connection);

  REQUIRE(executions.begin(fx.request(observe_uuid(0x150)), observe_time(1))->admitted_);
  REQUIRE(executions.resolve_recovery(observe_uuid(0x150), recovery_resolution::resolved, observe_time(10)).has_value());
  auto overwritten =
      executions.resolve_recovery(observe_uuid(0x150), recovery_resolution::ambiguous_start, observe_time(20));
  REQUIRE_FALSE(overwritten.has_value());

  auto kept = executions.recovery_resolution_of(observe_uuid(0x150));
  REQUIRE(kept.has_value());
  REQUIRE(kept->has_value());
  CHECK(**kept == recovery_resolution::resolved);

  SECTION("including the proof that nothing started") {
    REQUIRE(executions.begin(fx.request(observe_uuid(0x151)), observe_time(1))->admitted_);
    REQUIRE(
        executions.resolve_recovery(observe_uuid(0x151), recovery_resolution::no_effect_admitted, observe_time(10))
            .has_value());
    CHECK_FALSE(
        executions.resolve_recovery(observe_uuid(0x151), recovery_resolution::unresolved, observe_time(20)).has_value());
  }

  SECTION("but re-recording the same proof is not a replacement") {
    // Idempotence matters: a reconciler that runs twice must not fail the
    // second time on a conclusion it already reached.
    CHECK(executions.resolve_recovery(observe_uuid(0x150), recovery_resolution::resolved, observe_time(30)).has_value());
  }
}

TEST_CASE("resolving an execution that does not exist is refused", "[store][observation][5794]") {
  fixture                      fx("absent");
  command_execution_repository executions(fx.connection);
  auto missing = executions.resolve_recovery(observe_uuid(0x1ff), recovery_resolution::unresolved, observe_time(10));
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == centurion::store::error_code::not_found);
}

TEST_CASE("the ledger refuses a recovery conclusion nobody defined", "[store][observation][5794]") {
  fixture                      fx("unknown");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(fx.request(observe_uuid(0x160)), observe_time(1))->admitted_);

  sqlite3*   connection{};
  const auto path = fx.path();
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  const auto statement = std::format(
      "update command_executions set recovery_resolution = 'probably-fine' where id = '{}';", observe_uuid(0x160));
  CHECK(sqlite3_exec(connection, statement.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}
