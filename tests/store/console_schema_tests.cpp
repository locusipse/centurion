#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

class schema_workspace {
  std::filesystem::path _path;

public:
  explicit schema_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~schema_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  schema_workspace(const schema_workspace&)                    = delete;
  auto operator=(const schema_workspace&) -> schema_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

class raw_database {
  sqlite3* _connection{};

public:
  explicit raw_database(const std::filesystem::path& path) {
    REQUIRE(sqlite3_open_v2(path.c_str(), &_connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    REQUIRE(execute("pragma foreign_keys = on;") == SQLITE_OK);
  }

  ~raw_database() {
    sqlite3_close(_connection);
  }

  raw_database(const raw_database&)                    = delete;
  auto operator=(const raw_database&) -> raw_database& = delete;

  auto execute(std::string_view sql) -> int {
    char*      message = nullptr;
    const auto result  = sqlite3_exec(_connection, std::string(sql).c_str(), nullptr, nullptr, &message);
    if (result != SQLITE_OK) {
      INFO((message == nullptr ? sqlite3_errmsg(_connection) : message));
    }
    sqlite3_free(message);
    return result;
  }

  [[nodiscard]] auto scalar(std::string_view sql) -> std::int64_t {
    sqlite3_stmt* statement = nullptr;
    REQUIRE(sqlite3_prepare_v2(_connection, std::string(sql).c_str(), -1, &statement, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
    const auto result = sqlite3_column_int64(statement, 0);
    sqlite3_finalize(statement);
    return result;
  }
};

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto load_migrations() -> centurion::store::migrator {
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  return std::move(*migrations);
}

constexpr auto seed_workflows = R"sql(
insert into workflow_definitions (
  id, name, version, source, source_sha256, lua_version, engine_version,
  capabilities_json, default_policy_json, origin, created_at
) values (
  '01980000-0000-7000-8000-000000000001', 'interactive.chat.turn', 1,
  'return workflow.complete({})',
  'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa',
  '5.5', '1', '{}', '{}', 'builtin', 100
);

insert into workflow_runs (
  id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
  budget_snapshot_json, auto_resume, created_at, updated_at
) values
  (
    '01980000-0000-7000-8000-000000000010',
    '01980000-0000-7000-8000-000000000001',
    '01980000-0000-7000-8000-000000000010',
    'runnable', '{}', '{}', '{}', 1, 101, 101
  ),
  (
    '01980000-0000-7000-8000-000000000020',
    '01980000-0000-7000-8000-000000000001',
    '01980000-0000-7000-8000-000000000020',
    'runnable', '{}', '{}', '{}', 1, 102, 102
  );
)sql";

} // namespace

TEST_CASE("console migration applies, reverts without prior-schema loss, and reapplies", "[store][console][migration]") {
  schema_workspace workspace("console-migration");
  auto             connection = open_database(workspace.database_path());
  auto             migrations = load_migrations();

  auto applied = migrations.run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  CHECK(*applied == 5U);

  {
    raw_database raw(workspace.database_path());
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name like 'console_%';") == 4);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'index' and name = "
                     "'console_turns_one_active_per_session_idx';") == 1);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'trigger' and name = "
                     "'console_entries_require_next_sequence';") == 1);
    REQUIRE(raw.execute(R"sql(
insert into console_sessions (
  id, owner_principal, status, created_at, updated_at
) values (
  '01980000-0000-7000-8000-000000000090', 'centurion:test:downgrade', 'open', 90, 90
);
insert into console_entries (
  id, console_session_id, sequence, kind, content_json, created_at
) values (
  '01980000-0000-7000-8000-000000000091',
  '01980000-0000-7000-8000-000000000090', 1, 'daemon_notice', '{}', 91
);
)sql") == SQLITE_OK);
  }

  auto reverted = migrations.revert(connection);
  INFO((reverted.has_value() ? std::string_view{} : reverted.error().message()));
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  CHECK(**reverted == 5);

  {
    raw_database raw(workspace.database_path());
    CHECK(raw.scalar("select count(*) from sqlite_schema where name like 'console_%';") == 0);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name = 'workflow_runs';") == 1);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name = 'rpc_requests';") == 1);
  }

  auto reapplied = migrations.run(connection);
  INFO((reapplied.has_value() ? std::string_view{} : reapplied.error().message()));
  REQUIRE(reapplied.has_value());
  CHECK(*reapplied == 1U);
}

TEST_CASE("console schema enforces sequencing, admission, close, and commitment invariants", "[store][console][schema]") {
  schema_workspace workspace("console-invariants");
  auto             connection = open_database(workspace.database_path());
  auto             migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());

  raw_database raw(workspace.database_path());
  REQUIRE(raw.execute(seed_workflows) == SQLITE_OK);
  REQUIRE(raw.execute(R"sql(
insert into console_sessions (
  id, owner_principal, title, status, created_at, updated_at
) values (
  '01980000-0000-7000-8000-000000000100', 'centurion:test:owner', 'Console', 'open', 200, 200
);
insert into console_entries (
  id, console_session_id, sequence, kind, content_json, created_at
) values (
  '01980000-0000-7000-8000-000000000101',
  '01980000-0000-7000-8000-000000000100', 1, 'user_input', '{"text":"hello"}', 201
);
insert into console_run_links (
  console_session_id, run_id, source_entry_id, relationship, created_at
) values (
  '01980000-0000-7000-8000-000000000100',
  '01980000-0000-7000-8000-000000000010',
  '01980000-0000-7000-8000-000000000101', 'chat_turn', 202
);
insert into console_turns (
  id, console_session_id, input_entry_id, run_id, response_commit_key,
  terminal_notice_commit_key, status, created_at, updated_at
) values (
  '01980000-0000-7000-8000-000000000102',
  '01980000-0000-7000-8000-000000000100',
  '01980000-0000-7000-8000-000000000101',
  '01980000-0000-7000-8000-000000000010',
  'turn:102:response', 'turn:102:notice', 'accepted', 202, 202
);
)sql") == SQLITE_OK);

  CHECK(raw.scalar("select last_entry_sequence from console_sessions;") == 1);
  REQUIRE(raw.execute(R"sql(
insert into rpc_requests (
  id, request_id, principal, api_version, service, method, request_sha256,
  status, response_type, response_ref, created_at, completed_at
) values (
  100, '01980000-0000-7000-8000-000000000199', 'centurion:test:other',
  'centurion.v1', 'centurion.v1.ConsoleService', 'SubmitConsoleInput',
  'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb',
  'completed', 'centurion.v1.SubmitConsoleInputResponse', 'no-op', 202, 202
);
)sql") == SQLITE_OK);
  CHECK(raw.execute(R"sql(
insert into console_entries (
  id, console_session_id, sequence, kind, rpc_request_id, content_json, created_at
) values (
  '01980000-0000-7000-8000-000000000108',
  '01980000-0000-7000-8000-000000000100', 2, 'command_result', 100, '{}', 203
);
)sql") == SQLITE_CONSTRAINT);
  CHECK(raw.execute(R"sql(
insert into console_entries (
  id, console_session_id, sequence, kind, content_json, created_at
) values (
  '01980000-0000-7000-8000-000000000109',
  '01980000-0000-7000-8000-000000000100', 3, 'daemon_notice', '{}', 203
);
)sql") == SQLITE_CONSTRAINT);

  REQUIRE(raw.execute("begin immediate;") == SQLITE_OK);
  REQUIRE(raw.execute(R"sql(
insert into console_entries (
  id, console_session_id, sequence, kind, content_json, created_at
) values (
  '01980000-0000-7000-8000-000000000111',
  '01980000-0000-7000-8000-000000000100', 2, 'user_input', '{"text":"race"}', 204
);
insert into console_run_links (
  console_session_id, run_id, source_entry_id, relationship, created_at
) values (
  '01980000-0000-7000-8000-000000000100',
  '01980000-0000-7000-8000-000000000020',
  '01980000-0000-7000-8000-000000000111', 'chat_turn', 204
);
)sql") == SQLITE_OK);
  CHECK(raw.execute(R"sql(
insert into console_turns (
  id, console_session_id, input_entry_id, run_id, response_commit_key,
  terminal_notice_commit_key, status, created_at, updated_at
) values (
  '01980000-0000-7000-8000-000000000112',
  '01980000-0000-7000-8000-000000000100',
  '01980000-0000-7000-8000-000000000111',
  '01980000-0000-7000-8000-000000000020',
  'turn:112:response', 'turn:112:notice', 'accepted', 204, 204
);
)sql") == SQLITE_CONSTRAINT);
  REQUIRE(raw.execute("rollback;") == SQLITE_OK);
  CHECK(raw.scalar("select count(*) from console_entries;") == 1);
  CHECK(raw.scalar("select count(*) from console_run_links;") == 1);

  REQUIRE(raw.execute(R"sql(
insert into console_entries (
  id, console_session_id, sequence, kind, commit_key, content_json, created_at
) values (
  '01980000-0000-7000-8000-000000000103',
  '01980000-0000-7000-8000-000000000100', 2, 'assistant_output',
  'turn:102:response', '{"text":"hi"}', 205
);
update console_turns
set
  response_entry_id = '01980000-0000-7000-8000-000000000103',
  status = 'completed', updated_at = 205, completed_at = 205
where id = '01980000-0000-7000-8000-000000000102';
)sql") == SQLITE_OK);
  CHECK(raw.execute("update console_entries set content_json = '{}';") == SQLITE_CONSTRAINT);
  CHECK(raw.execute(R"sql(
insert into console_entries (
  id, console_session_id, sequence, kind, commit_key, content_json, created_at
) values (
  '01980000-0000-7000-8000-000000000104',
  '01980000-0000-7000-8000-000000000100', 3, 'assistant_output',
  'turn:102:response', '{}', 206
);
)sql") == SQLITE_CONSTRAINT);

  REQUIRE(raw.execute(R"sql(
update console_sessions
set status = 'closed', closed_at = 207, updated_at = 207
where id = '01980000-0000-7000-8000-000000000100';
)sql") == SQLITE_OK);
  CHECK(raw.execute(R"sql(
insert into console_entries (
  id, console_session_id, sequence, kind, content_json, created_at
) values (
  '01980000-0000-7000-8000-000000000105',
  '01980000-0000-7000-8000-000000000100', 3, 'user_input', '{}', 208
);
)sql") == SQLITE_CONSTRAINT);
  REQUIRE(raw.execute(R"sql(
insert into console_entries (
  id, console_session_id, sequence, kind, commit_key, content_json, created_at
) values (
  '01980000-0000-7000-8000-000000000106',
  '01980000-0000-7000-8000-000000000100', 3, 'daemon_notice',
  'accepted-before-close:notice', '{}', 209
);
)sql") == SQLITE_OK);
  CHECK(raw.execute(R"sql(
update console_sessions
set status = 'open', closed_at = null, updated_at = 210
where id = '01980000-0000-7000-8000-000000000100';
)sql") == SQLITE_CONSTRAINT);
  CHECK(raw.scalar("select last_entry_sequence from console_sessions;") == 3);
}
