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
  CHECK(*applied == 13U);

  {
    raw_database raw(workspace.database_path());
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name like 'console_%';") == 5);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'index' and name = "
                     "'console_turns_one_active_per_session_idx';") == 1);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'trigger' and name = "
                     "'console_entries_require_next_sequence';") == 1);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name = "
                     "'agent_context_snapshots';") == 1);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name = "
                     "'agent_context_snapshot_entries';") == 1);
    CHECK(raw.scalar("select count(*) from pragma_table_info('agent_context_snapshots') "
                     "where name like '%content%';") == 0);
    CHECK(raw.scalar("select count(*) from pragma_table_info('agent_context_snapshot_entries') "
                     "where name like '%content%' and name <> 'content_sha256';") == 0);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name in "
                     "('agent_sessions', 'model_attempts', 'model_effects', 'model_usage');") == 4);
    CHECK(raw.scalar("select count(*) from pragma_table_info('model_effects') where name in "
                     "('content_json', 'prompt_json', 'response_json', 'reasoning_json', 'error_json');") == 0);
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

  auto reverted_authority = migrations.revert(connection);
  REQUIRE(reverted_authority.has_value());
  REQUIRE(reverted_authority->has_value());
  CHECK(**reverted_authority == 13);

  auto reverted_retention = migrations.revert(connection);
  REQUIRE(reverted_retention.has_value());
  REQUIRE(reverted_retention->has_value());
  CHECK(**reverted_retention == 12);

  auto reverted_workspace = migrations.revert(connection);
  REQUIRE(reverted_workspace.has_value());
  REQUIRE(reverted_workspace->has_value());
  CHECK(**reverted_workspace == 11);

  auto reverted_interactions = migrations.revert(connection);
  REQUIRE(reverted_interactions.has_value());
  REQUIRE(reverted_interactions->has_value());
  CHECK(**reverted_interactions == 10);

  auto reverted_control = migrations.revert(connection);
  INFO((reverted_control.has_value() ? std::string_view{} : reverted_control.error().message()));
  REQUIRE(reverted_control.has_value());
  REQUIRE(reverted_control->has_value());
  CHECK(**reverted_control == 9);

  auto reverted_registry = migrations.revert(connection);
  INFO((reverted_registry.has_value() ? std::string_view{} : reverted_registry.error().message()));
  REQUIRE(reverted_registry.has_value());
  REQUIRE(reverted_registry->has_value());
  CHECK(**reverted_registry == 8);

  {
    raw_database raw(workspace.database_path());
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name in "
                     "('model_registry_entries', 'model_discovery_snapshots', 'model_discovery_entries', "
                     "'model_route_generations', 'model_qualified_routes');") == 0);
    CHECK(raw.scalar("select count(*) from pragma_table_info('model_attempts') where name in "
                     "('registry_entry_version', 'registry_generation', 'discovery_snapshot_id', "
                     "'qualification_hash');") == 0);
    CHECK(raw.scalar("select count(*) from console_entries where id = "
                     "'01980000-0000-7000-8000-000000000091';") == 1);
  }

  auto reapplied_registry = migrations.run(connection);
  INFO((reapplied_registry.has_value() ? std::string_view{} : reapplied_registry.error().message()));
  REQUIRE(reapplied_registry.has_value());
  CHECK(*reapplied_registry == 6U);

  auto reverted_authority_again = migrations.revert(connection);
  REQUIRE(reverted_authority_again.has_value());
  REQUIRE(reverted_authority_again->has_value());
  CHECK(**reverted_authority_again == 13);

  auto reverted_retention_again = migrations.revert(connection);
  REQUIRE(reverted_retention_again.has_value());
  REQUIRE(reverted_retention_again->has_value());
  CHECK(**reverted_retention_again == 12);

  auto reverted_workspace_again = migrations.revert(connection);
  REQUIRE(reverted_workspace_again.has_value());
  REQUIRE(reverted_workspace_again->has_value());
  CHECK(**reverted_workspace_again == 11);

  auto reverted_interactions_again = migrations.revert(connection);
  REQUIRE(reverted_interactions_again.has_value());
  REQUIRE(reverted_interactions_again->has_value());
  CHECK(**reverted_interactions_again == 10);

  auto reverted_control_again = migrations.revert(connection);
  REQUIRE(reverted_control_again.has_value());
  REQUIRE(reverted_control_again->has_value());
  CHECK(**reverted_control_again == 9);

  auto reverted_registry_again = migrations.revert(connection);
  REQUIRE(reverted_registry_again.has_value());
  REQUIRE(reverted_registry_again->has_value());
  CHECK(**reverted_registry_again == 8);

  auto reverted_lineage = migrations.revert(connection);
  INFO((reverted_lineage.has_value() ? std::string_view{} : reverted_lineage.error().message()));
  REQUIRE(reverted_lineage.has_value());
  REQUIRE(reverted_lineage->has_value());
  CHECK(**reverted_lineage == 7);

  {
    raw_database raw(workspace.database_path());
    CHECK(raw.scalar("select count(*) from sqlite_schema where name in "
                     "('agent_sessions', 'model_attempts', 'model_effects', 'model_usage');") == 0);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name = "
                     "'agent_context_snapshots';") == 1);
  }

  auto reverted_context = migrations.revert(connection);
  INFO((reverted_context.has_value() ? std::string_view{} : reverted_context.error().message()));
  REQUIRE(reverted_context.has_value());
  REQUIRE(reverted_context->has_value());
  CHECK(**reverted_context == 6);

  {
    raw_database raw(workspace.database_path());
    CHECK(raw.scalar("select count(*) from sqlite_schema where name like 'agent_context_%';") == 0);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name = 'console_sessions';") == 1);
  }

  auto reverted_console = migrations.revert(connection);
  INFO((reverted_console.has_value() ? std::string_view{} : reverted_console.error().message()));
  REQUIRE(reverted_console.has_value());
  REQUIRE(reverted_console->has_value());
  CHECK(**reverted_console == 5);

  {
    raw_database raw(workspace.database_path());
    CHECK(raw.scalar("select count(*) from sqlite_schema where name like 'console_%';") == 0);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name = 'workflow_runs';") == 1);
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name = 'rpc_requests';") == 1);
  }

  auto reapplied = migrations.run(connection);
  INFO((reapplied.has_value() ? std::string_view{} : reapplied.error().message()));
  REQUIRE(reapplied.has_value());
  CHECK(*reapplied == 9U);
}

TEST_CASE("chat lineage identifiers and frozen fields are enforced by SQLite", "[store][console][schema][lineage]") {
  schema_workspace workspace("chat-lineage-invariants");
  auto             connection = open_database(workspace.database_path());
  auto             migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  raw_database raw(workspace.database_path());
  REQUIRE(raw.execute(seed_workflows) == SQLITE_OK);
  REQUIRE(raw.execute(R"sql(
insert into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('01980000-0000-7000-8000-000000000100', 'centurion:test:owner', 'open', 200, 200);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
values ('01980000-0000-7000-8000-000000000101', '01980000-0000-7000-8000-000000000100', 1,
        'user_input', '{"text":"hello"}', 201);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values ('01980000-0000-7000-8000-000000000100', '01980000-0000-7000-8000-000000000010',
        '01980000-0000-7000-8000-000000000101', 'chat_turn', 202);
insert into console_turns (id, console_session_id, input_entry_id, run_id, response_commit_key,
                           terminal_notice_commit_key, status, created_at, updated_at)
values ('01980000-0000-7000-8000-000000000102', '01980000-0000-7000-8000-000000000100',
        '01980000-0000-7000-8000-000000000101', '01980000-0000-7000-8000-000000000010',
        'response:102', 'notice:102', 'accepted', 202, 202);
insert into activities (id, run_id, command_key, activity_type, effect_class,
                        reconciliation_policy_json, late_result_policy_json, status, input_json,
                        input_sha256, retry_policy_json, created_at)
values ('01980000-0000-7000-8000-000000000103', '01980000-0000-7000-8000-000000000010',
        'interactive.chat.turn.agent', 'agent.run', 'reconcilable', '{}', '{}', 'running', '{}',
        'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '{}', 203);
insert into agent_context_snapshots (id, console_session_id, turn_id, run_id, activity_id, model_profile,
  compiler_name, compiler_version, tokenizer_version, maximum_entries, maximum_bytes, maximum_tokens,
  selected_entry_count, selected_bytes, selected_tokens, truncated, snapshot_sha256, created_at)
values ('01980000-0000-7000-8000-000000000104', '01980000-0000-7000-8000-000000000100',
  '01980000-0000-7000-8000-000000000102', '01980000-0000-7000-8000-000000000010',
  '01980000-0000-7000-8000-000000000103', 'interactive.chat.default', 'compiler', '1', '1',
  1, 1024, 256, 1, 16, 4, 0, 'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb', 204);
insert into agent_sessions (id, run_id, activity_id, context_snapshot_id, model_profile, status,
                            maximum_model_attempts, maximum_model_tokens, started_at)
values ('01980000-0000-7000-8000-000000000105', '01980000-0000-7000-8000-000000000010',
        '01980000-0000-7000-8000-000000000103', '01980000-0000-7000-8000-000000000104',
        'interactive.chat.default', 'running', 2, 2048, 205);
insert into model_attempts (id, session_id, ordinal, provider, model, endpoint_adapter, routing_reason, status, started_at)
values ('01980000-0000-7000-8000-000000000106', '01980000-0000-7000-8000-000000000105', 1,
        'provider-a', 'model-a', 'adapter-v1', 'initial', 'running', 206);
)sql") == SQLITE_OK);

  CHECK(raw.execute("update agent_sessions set model_profile = 'other' where id = "
                    "'01980000-0000-7000-8000-000000000105';") == SQLITE_CONSTRAINT);
  CHECK(raw.execute("update agent_sessions set maximum_model_tokens = 4096 where id = "
                    "'01980000-0000-7000-8000-000000000105';") == SQLITE_CONSTRAINT);
  CHECK(raw.execute("update model_attempts set ordinal = 2 where id = "
                    "'01980000-0000-7000-8000-000000000106';") == SQLITE_CONSTRAINT);
  CHECK(raw.execute("update model_attempts set provider = 'provider-b' where id = "
                    "'01980000-0000-7000-8000-000000000106';") == SQLITE_CONSTRAINT);
  CHECK(raw.execute(R"sql(
insert into model_effects (id, attempt_id, ordinal, kind, created_at)
values ('01980000-0000-7000-8000-00000000010A', '01980000-0000-7000-8000-000000000106', 1,
        'request_dispatched', 207);
)sql") == SQLITE_CONSTRAINT);
  CHECK(raw.execute(R"sql(
insert into model_effects (id, attempt_id, ordinal, kind, created_at)
values ('01980000-0000-6000-8000-000000000107', '01980000-0000-7000-8000-000000000106', 1,
        'request_dispatched', 207);
)sql") == SQLITE_CONSTRAINT);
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
