/**
 * @file
 * @brief Verifies console-related migration schema and database constraints.
 *
 * The suite inspects tables, indexes, foreign keys, triggers, defaults, and reversible migration behavior that enforce
 * console and interaction invariants below repository code.
 */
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
  CHECK(*applied == 32U);

  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations.revert(connection) == 32);
  REQUIRE(**migrations.revert(connection) == 31);
  REQUIRE(**migrations.revert(connection) == 30);
  REQUIRE(**migrations.revert(connection) == 29);
  REQUIRE(**migrations.revert(connection) == 28);
  REQUIRE(**migrations.revert(connection) == 27);
  REQUIRE(**migrations.revert(connection) == 26);
  REQUIRE(**migrations.revert(connection) == 25);
  REQUIRE(**migrations.revert(connection) == 24);
  REQUIRE(**migrations.revert(connection) == 23);
  REQUIRE(**migrations.revert(connection) == 22);
  REQUIRE(**migrations.revert(connection) == 21);
  REQUIRE(**migrations.revert(connection) == 20);
  REQUIRE(**migrations.revert(connection) == 19);

  {
    raw_database raw(workspace.database_path());
    CHECK(raw.scalar("select count(*) from sqlite_schema where type = 'table' and name like 'console_%';") == 8);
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

  auto reverted_checkpoint_authority = migrations.revert(connection);
  REQUIRE(reverted_checkpoint_authority.has_value());
  REQUIRE(reverted_checkpoint_authority->has_value());
  CHECK(**reverted_checkpoint_authority == 18);
  auto reverted_admission_lineage = migrations.revert(connection);
  REQUIRE(reverted_admission_lineage.has_value());
  REQUIRE(reverted_admission_lineage->has_value());
  CHECK(**reverted_admission_lineage == 17);

  auto reverted_generalized = migrations.revert(connection);
  REQUIRE(reverted_generalized.has_value());
  REQUIRE(reverted_generalized->has_value());
  CHECK(**reverted_generalized == 16);

  auto reverted_model_selection = migrations.revert(connection);
  REQUIRE(reverted_model_selection.has_value());
  REQUIRE(reverted_model_selection->has_value());
  CHECK(**reverted_model_selection == 15);

  auto reverted_workflow_context = migrations.revert(connection);
  REQUIRE(reverted_workflow_context.has_value());
  REQUIRE(reverted_workflow_context->has_value());
  CHECK(**reverted_workflow_context == 14);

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
  CHECK(*reapplied_registry == 25U);

  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations.revert(connection) == 32);
  REQUIRE(**migrations.revert(connection) == 31);
  REQUIRE(**migrations.revert(connection) == 30);
  REQUIRE(**migrations.revert(connection) == 29);
  REQUIRE(**migrations.revert(connection) == 28);
  REQUIRE(**migrations.revert(connection) == 27);
  REQUIRE(**migrations.revert(connection) == 26);
  REQUIRE(**migrations.revert(connection) == 25);
  REQUIRE(**migrations.revert(connection) == 24);
  REQUIRE(**migrations.revert(connection) == 23);
  REQUIRE(**migrations.revert(connection) == 22);
  REQUIRE(**migrations.revert(connection) == 21);
  REQUIRE(**migrations.revert(connection) == 20);
  REQUIRE(**migrations.revert(connection) == 19);

  auto reverted_checkpoint_authority_again = migrations.revert(connection);
  REQUIRE(reverted_checkpoint_authority_again.has_value());
  REQUIRE(reverted_checkpoint_authority_again->has_value());
  CHECK(**reverted_checkpoint_authority_again == 18);
  auto reverted_admission_lineage_again = migrations.revert(connection);
  REQUIRE(reverted_admission_lineage_again.has_value());
  REQUIRE(reverted_admission_lineage_again->has_value());
  CHECK(**reverted_admission_lineage_again == 17);

  auto reverted_generalized_again = migrations.revert(connection);
  REQUIRE(reverted_generalized_again.has_value());
  REQUIRE(reverted_generalized_again->has_value());
  CHECK(**reverted_generalized_again == 16);

  auto reverted_model_selection_again = migrations.revert(connection);
  REQUIRE(reverted_model_selection_again.has_value());
  REQUIRE(reverted_model_selection_again->has_value());
  CHECK(**reverted_model_selection_again == 15);

  auto reverted_workflow_context_again = migrations.revert(connection);
  REQUIRE(reverted_workflow_context_again.has_value());
  REQUIRE(reverted_workflow_context_again->has_value());
  CHECK(**reverted_workflow_context_again == 14);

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
  CHECK(*reapplied == 28U);

  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations.revert(connection) == 32);
  REQUIRE(**migrations.revert(connection) == 31);
  REQUIRE(**migrations.revert(connection) == 30);
  REQUIRE(**migrations.revert(connection) == 29);
  REQUIRE(**migrations.revert(connection) == 28);
  REQUIRE(**migrations.revert(connection) == 27);
  REQUIRE(**migrations.revert(connection) == 26);
  REQUIRE(**migrations.revert(connection) == 25);
  REQUIRE(**migrations.revert(connection) == 24);
  REQUIRE(**migrations.revert(connection) == 23);
  REQUIRE(**migrations.revert(connection) == 22);
  REQUIRE(**migrations.revert(connection) == 21);
  REQUIRE(**migrations.revert(connection) == 20);
  REQUIRE(**migrations.revert(connection) == 19);

  auto reverted_checkpoint_authority_final = migrations.revert(connection);
  REQUIRE(reverted_checkpoint_authority_final.has_value());
  REQUIRE(reverted_checkpoint_authority_final->has_value());
  REQUIRE(**reverted_checkpoint_authority_final == 18);
  auto reverted_admission_lineage_final = migrations.revert(connection);
  REQUIRE(reverted_admission_lineage_final.has_value());
  REQUIRE(reverted_admission_lineage_final->has_value());
  REQUIRE(**reverted_admission_lineage_final == 17);
}

TEST_CASE("workflow context migration preserves populated agent lineage across upgrade and downgrade",
          "[store][console][migration][upgrade][agent-context]") {
  schema_workspace workspace("workflow-context-populated-upgrade");
  auto             connection = open_database(workspace.database_path());
  auto             migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations.revert(connection) == 32);
  REQUIRE(**migrations.revert(connection) == 31);
  REQUIRE(**migrations.revert(connection) == 30);
  REQUIRE(**migrations.revert(connection) == 29);
  REQUIRE(**migrations.revert(connection) == 28);
  auto reverted_bundle_authorization = migrations.revert(connection);
  REQUIRE(reverted_bundle_authorization.has_value());
  REQUIRE(reverted_bundle_authorization->has_value());
  REQUIRE(**reverted_bundle_authorization == 27);
  auto reverted_bundles = migrations.revert(connection);
  REQUIRE(reverted_bundles.has_value());
  REQUIRE(reverted_bundles->has_value());
  REQUIRE(**reverted_bundles == 26);
  auto reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 25);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 24);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 23);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 22);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 21);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 20);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 19);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 18);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 17);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 16);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 15);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 14);

  {
    raw_database raw(workspace.database_path());
    REQUIRE(raw.execute(seed_workflows) == SQLITE_OK);
    REQUIRE(raw.execute(R"sql(
insert into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('01980000-0000-7000-8000-000000000b00', 'centurion:test:upgrade', 'open', 200, 200);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
values ('01980000-0000-7000-8000-000000000b01', '01980000-0000-7000-8000-000000000b00', 1,
        'user_input', '{"text":"preserve me"}', 201);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values ('01980000-0000-7000-8000-000000000b00', '01980000-0000-7000-8000-000000000010',
        '01980000-0000-7000-8000-000000000b01', 'chat_turn', 202);
insert into console_turns (id, console_session_id, input_entry_id, run_id, response_commit_key,
                           terminal_notice_commit_key, status, created_at, updated_at)
values ('01980000-0000-7000-8000-000000000b02', '01980000-0000-7000-8000-000000000b00',
        '01980000-0000-7000-8000-000000000b01', '01980000-0000-7000-8000-000000000010',
        'response:b02', 'notice:b02', 'accepted', 202, 202);
insert into activities (id, run_id, command_key, activity_type, effect_class,
                        reconciliation_policy_json, late_result_policy_json, status, input_json,
                        input_sha256, retry_policy_json, created_at)
values ('01980000-0000-7000-8000-000000000b03', '01980000-0000-7000-8000-000000000010',
        'interactive.chat.turn.agent', 'agent.run', 'reconcilable', '{}', '{}', 'running', '{}',
        'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '{}', 203);
insert into agent_context_snapshots (
  id, console_session_id, turn_id, run_id, activity_id, model_profile,
  compiler_name, compiler_version, tokenizer_version, maximum_entries,
  maximum_bytes, maximum_tokens, selected_entry_count, selected_bytes,
  selected_tokens, truncated, snapshot_sha256, created_at
) values (
  '01980000-0000-7000-8000-000000000b04', '01980000-0000-7000-8000-000000000b00',
  '01980000-0000-7000-8000-000000000b02', '01980000-0000-7000-8000-000000000010',
  '01980000-0000-7000-8000-000000000b03', 'interactive.chat.default',
  'compiler', '1', '1', 1, 1024, 256, 1, 16, 4, 0,
  'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb', 204
);
insert into agent_context_snapshot_entries (
  snapshot_id, ordinal, entry_id, sequence, kind, content_sha256
) values (
  '01980000-0000-7000-8000-000000000b04', 1, '01980000-0000-7000-8000-000000000b01', 1,
  'user_input', 'cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc'
);
insert into agent_sessions (
  id, run_id, activity_id, context_snapshot_id, model_profile, status,
  maximum_model_attempts, maximum_model_tokens, started_at
) values (
  '01980000-0000-7000-8000-000000000b05', '01980000-0000-7000-8000-000000000010',
  '01980000-0000-7000-8000-000000000b03', '01980000-0000-7000-8000-000000000b04',
  'interactive.chat.default', 'running', 2, 2048, 205
);
insert into model_attempts (
  id, session_id, ordinal, provider, model, endpoint_adapter, routing_reason, status, started_at
) values (
  '01980000-0000-7000-8000-000000000b06', '01980000-0000-7000-8000-000000000b05', 1,
  'provider-a', 'model-a', 'adapter-v1', 'initial', 'running', 206
);
)sql") == SQLITE_OK);
    CHECK(raw.scalar("select count(*) from pragma_foreign_key_check;") == 0);
  }

  auto upgraded = migrations.run(connection);
  INFO((upgraded.has_value() ? std::string_view{} : upgraded.error().message()));
  REQUIRE(upgraded.has_value());
  REQUIRE(*upgraded == 19U);
  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations.revert(connection) == 32);
  REQUIRE(**migrations.revert(connection) == 31);
  REQUIRE(**migrations.revert(connection) == 30);
  REQUIRE(**migrations.revert(connection) == 29);
  REQUIRE(**migrations.revert(connection) == 28);
  REQUIRE(**migrations.revert(connection) == 27);
  REQUIRE(**migrations.revert(connection) == 26);
  REQUIRE(**migrations.revert(connection) == 25);
  REQUIRE(**migrations.revert(connection) == 24);
  REQUIRE(**migrations.revert(connection) == 23);
  REQUIRE(**migrations.revert(connection) == 22);
  REQUIRE(**migrations.revert(connection) == 21);
  REQUIRE(**migrations.revert(connection) == 20);
  REQUIRE(**migrations.revert(connection) == 19);
  auto reverted_checkpoint_authority = migrations.revert(connection);
  REQUIRE(reverted_checkpoint_authority.has_value());
  REQUIRE(reverted_checkpoint_authority->has_value());
  REQUIRE(**reverted_checkpoint_authority == 18);
  auto reverted_admission_lineage = migrations.revert(connection);
  REQUIRE(reverted_admission_lineage.has_value());
  REQUIRE(reverted_admission_lineage->has_value());
  REQUIRE(**reverted_admission_lineage == 17);
  auto reverted_generalized = migrations.revert(connection);
  REQUIRE(reverted_generalized.has_value());
  REQUIRE(reverted_generalized->has_value());
  REQUIRE(**reverted_generalized == 16);
  auto reverted_selection = migrations.revert(connection);
  REQUIRE(reverted_selection.has_value());
  REQUIRE(reverted_selection->has_value());
  REQUIRE(**reverted_selection == 15);
  {
    raw_database raw(workspace.database_path());
    CHECK(raw.scalar("select count(*) from agent_context_snapshots where context_kind = 'interactive_turn';") == 1);
    CHECK(raw.scalar("select count(*) from agent_context_snapshot_entries;") == 1);
    CHECK(raw.scalar("select count(*) from agent_sessions;") == 1);
    CHECK(raw.scalar("select count(*) from model_attempts;") == 1);
    CHECK(raw.scalar("select count(*) from pragma_foreign_key_check;") == 0);
  }

  auto downgraded = migrations.revert(connection);
  INFO((downgraded.has_value() ? std::string_view{} : downgraded.error().message()));
  REQUIRE(downgraded.has_value());
  REQUIRE(downgraded->has_value());
  REQUIRE(**downgraded == 14);
  {
    raw_database raw(workspace.database_path());
    CHECK(raw.scalar("select count(*) from pragma_table_info('agent_context_snapshots') where name = 'context_kind';") == 0);
    CHECK(raw.scalar("select count(*) from agent_context_snapshots;") == 1);
    CHECK(raw.scalar("select count(*) from agent_context_snapshot_entries;") == 1);
    CHECK(raw.scalar("select count(*) from agent_sessions;") == 1);
    CHECK(raw.scalar("select count(*) from model_attempts;") == 1);
    CHECK(raw.scalar("select count(*) from pragma_foreign_key_check;") == 0);
  }

  auto reapplied = migrations.run(connection);
  INFO((reapplied.has_value() ? std::string_view{} : reapplied.error().message()));
  REQUIRE(reapplied.has_value());
  CHECK(*reapplied == 19U);
}

TEST_CASE(
    "workflow context rejects non-builtin and bare StartRun lineage and admits only the exact console-owned builtin activity",
    "[store][console][schema][workflow][agent-context][lineage]") {
  schema_workspace workspace("workflow-agent-context-lineage");
  auto             connection = open_database(workspace.database_path());
  auto             migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  raw_database raw(workspace.database_path());
  REQUIRE(raw.execute(R"sql(
insert into workflow_definitions (
  id, name, version, source, source_sha256, lua_version, engine_version,
  capabilities_json, default_policy_json, origin, created_at
) values
  (
    '00000000-0000-7000-8000-0000000000c2', 'builtin.workflow-agent', 1,
    cast(X'6c6f63616c20726573756c74203d20776f726b666c6f772e6163746976697479280a202022776f726b666c6f772e6167656e742e72756e222c0a2020226167656e742e72756e222c0a2020776f726b666c6f772e696e70757428290a290a776f726b666c6f772e636f6d706c65746528726573756c74290a' as text),
    '1b89b8e961738419c3e26b2ec74683d95ed22d67a18f59425f655bc17242b447',
    '5.5', 'lua-5.5-v1', '{}', '{}', 'builtin', 1
  ),
  (
    '01980000-0000-7000-8000-000000000901', 'adversarial.workflow-agent', 1,
    'copied source', 'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb',
    '5.5', 'lua-5.5-v1', '{}', '{}', 'generated', 1
  );
insert into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('01980000-0000-7000-8000-000000000910', 'centurion:test:owner', 'open', 2, 2);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at) values
  ('01980000-0000-7000-8000-000000000911', '01980000-0000-7000-8000-000000000910', 1, 'command_request', '{}', 3),
  ('01980000-0000-7000-8000-000000000912', '01980000-0000-7000-8000-000000000910', 2, 'command_request', '{}', 4),
  ('01980000-0000-7000-8000-000000000913', '01980000-0000-7000-8000-000000000910', 3, 'command_request', '{}', 5);
insert into workflow_runs (
  id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
  budget_snapshot_json, auto_resume, created_at, updated_at
) values
  ('01980000-0000-7000-8000-000000000920', '00000000-0000-7000-8000-0000000000c2',
   '01980000-0000-7000-8000-000000000920', 'running', '{}', '{}', '{}', 1, 6, 6),
  ('01980000-0000-7000-8000-000000000921', '01980000-0000-7000-8000-000000000901',
   '01980000-0000-7000-8000-000000000921', 'running', '{}', '{}', '{}', 1, 7, 7),
  ('01980000-0000-7000-8000-000000000922', '00000000-0000-7000-8000-0000000000c2',
   '01980000-0000-7000-8000-000000000922', 'running', '{}', '{}', '{}', 1, 8, 8),
  ('01980000-0000-7000-8000-000000000923', '00000000-0000-7000-8000-0000000000c2',
   '01980000-0000-7000-8000-000000000923', 'running', '{}', '{}', '{}', 1, 9, 9);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at) values
  ('01980000-0000-7000-8000-000000000910', '01980000-0000-7000-8000-000000000920',
   '01980000-0000-7000-8000-000000000911', 'workflow_command', 10),
  ('01980000-0000-7000-8000-000000000910', '01980000-0000-7000-8000-000000000921',
   '01980000-0000-7000-8000-000000000912', 'workflow_command', 11),
  ('01980000-0000-7000-8000-000000000910', '01980000-0000-7000-8000-000000000923',
   '01980000-0000-7000-8000-000000000913', 'workflow_command', 12);
insert into activities (
  id, run_id, command_key, activity_type, effect_class, reconciliation_policy_json,
  late_result_policy_json, status, input_json, input_sha256, retry_policy_json, created_at
) values
  ('01980000-0000-7000-8000-000000000930', '01980000-0000-7000-8000-000000000920',
   'workflow.agent.run', 'agent.run', 'reconcilable', '{}', '{}', 'pending', '{"context":[]}',
   'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '{}', 13),
  ('01980000-0000-7000-8000-000000000931', '01980000-0000-7000-8000-000000000921',
   'workflow.agent.run', 'agent.run', 'reconcilable', '{}', '{}', 'pending', '{"context":[]}',
   'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '{}', 14),
  ('01980000-0000-7000-8000-000000000932', '01980000-0000-7000-8000-000000000922',
   'workflow.agent.run', 'agent.run', 'reconcilable', '{}', '{}', 'pending', '{"context":[]}',
   'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '{}', 15),
  ('01980000-0000-7000-8000-000000000933', '01980000-0000-7000-8000-000000000923',
   'adversarial.agent.run', 'agent.run', 'reconcilable', '{}', '{}', 'pending', '{"context":[]}',
   'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '{}', 16);
)sql") == SQLITE_OK);

  centurion::store::console_repository repository(connection);
  const auto                           prepare_context = [&](std::string_view snapshot_id, std::string_view activity_id) {
    return repository.prepare_agent_context({
        .snapshot_id_        = std::string(snapshot_id),
        .context_kind_       = centurion::store::agent_context_kind::workflow_run,
        .principal_          = "centurion:test:owner",
        .console_session_id_ = "01980000-0000-7000-8000-000000000910",
        .turn_id_            = std::nullopt,
        .activity_id_        = std::string(activity_id),
        .model_profile_      = "interactive.chat.default",
        .compiler_name_      = "workflow-activity-input",
        .compiler_version_   = "1",
        .tokenizer_version_  = "utf8-bytes-ceil-div-4-v1",
        .limits_             = {.maximum_entries_ = 1, .maximum_bytes_ = 100, .maximum_tokens_ = 100},
        .created_at_         = centurion::store::timestamp(std::chrono::milliseconds(17)),
    });
  };
  struct rejected_lineage {
    std::string_view name_;
    std::string_view snapshot_id_;
    std::string_view activity_id_;
  };
  for (const auto& rejected_case : std::array{
           rejected_lineage{"non-builtin lookalike", "01980000-0000-7000-8000-000000000950",
                            "01980000-0000-7000-8000-000000000931"},
           rejected_lineage{"bare StartRun without console link", "01980000-0000-7000-8000-000000000951",
                            "01980000-0000-7000-8000-000000000932"},
           rejected_lineage{"wrong activity command key", "01980000-0000-7000-8000-000000000952",
                            "01980000-0000-7000-8000-000000000933"},
       }) {
    INFO(rejected_case.name_);
    auto rejected = prepare_context(rejected_case.snapshot_id_, rejected_case.activity_id_);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == centurion::store::error_code::not_found);
  }

  const auto insert_snapshot = [](std::string_view snapshot_id, std::string_view run_id, std::string_view activity_id) {
    return std::format(R"sql(
insert into agent_context_snapshots (
  id, context_kind, console_session_id, turn_id, run_id, activity_id, workflow_input_sha256,
  model_profile, compiler_name, compiler_version, tokenizer_version, maximum_entries,
  maximum_bytes, maximum_tokens, selected_entry_count, selected_bytes, selected_tokens,
  truncated, snapshot_sha256, created_at
) values (
  '{}', 'workflow_run', '01980000-0000-7000-8000-000000000910', null, '{}', '{}',
  'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', 'interactive.chat.default',
  'workflow-activity-input', '1', 'utf8-bytes-ceil-div-4-v1', 1, 100, 100, 0, 2, 1, 0,
  'cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc', 17
)
)sql",
                       snapshot_id, run_id, activity_id);
  };
  CHECK(raw.execute(insert_snapshot("01980000-0000-7000-8000-000000000940", "01980000-0000-7000-8000-000000000920",
                                    "01980000-0000-7000-8000-000000000930")) == SQLITE_OK);
  CHECK(raw.execute(insert_snapshot("01980000-0000-7000-8000-000000000941", "01980000-0000-7000-8000-000000000921",
                                    "01980000-0000-7000-8000-000000000931")) == SQLITE_CONSTRAINT);
  CHECK(raw.execute(insert_snapshot("01980000-0000-7000-8000-000000000942", "01980000-0000-7000-8000-000000000922",
                                    "01980000-0000-7000-8000-000000000932")) == SQLITE_CONSTRAINT);
  CHECK(raw.execute(insert_snapshot("01980000-0000-7000-8000-000000000943", "01980000-0000-7000-8000-000000000923",
                                    "01980000-0000-7000-8000-000000000933")) == SQLITE_CONSTRAINT);
  CHECK(raw.scalar("select count(*) from agent_context_snapshots where context_kind = 'workflow_run';") == 1);
}

TEST_CASE("workflow context rejects reserved identity and official digest paired with spoofed Lua source",
          "[store][console][schema][workflow][agent-context][lineage][source]") {
  schema_workspace workspace("workflow-agent-spoofed-source");
  auto             connection = open_database(workspace.database_path());
  auto             migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations.revert(connection) == 32);
  REQUIRE(**migrations.revert(connection) == 31);
  REQUIRE(**migrations.revert(connection) == 30);
  REQUIRE(**migrations.revert(connection) == 29);
  REQUIRE(**migrations.revert(connection) == 28);
  auto reverted_bundle_authorization = migrations.revert(connection);
  REQUIRE(reverted_bundle_authorization.has_value());
  REQUIRE(reverted_bundle_authorization->has_value());
  REQUIRE(**reverted_bundle_authorization == 27);
  auto reverted_bundles = migrations.revert(connection);
  REQUIRE(reverted_bundles.has_value());
  REQUIRE(reverted_bundles->has_value());
  REQUIRE(**reverted_bundles == 26);
  auto reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 25);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 24);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 23);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 22);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 21);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 20);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 19);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 18);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 17);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 16);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 15);
  reverted = migrations.revert(connection);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  REQUIRE(**reverted == 14);
  {
    raw_database raw(workspace.database_path());
    REQUIRE(raw.execute(R"sql(
insert into workflow_definitions (
  id, name, version, source, source_sha256, lua_version, engine_version,
  capabilities_json, default_policy_json, origin, created_at
) values (
  '00000000-0000-7000-8000-0000000000c2', 'builtin.workflow-agent', 1,
  'workflow.complete({spoofed = true})',
  '1b89b8e961738419c3e26b2ec74683d95ed22d67a18f59425f655bc17242b447',
  '5.5', 'lua-5.5-v1', '{}', '{}', 'builtin', 1
);
insert into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('01980000-0000-7000-8000-000000000a10', 'centurion:test:owner', 'open', 2, 2);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
values (
  '01980000-0000-7000-8000-000000000a11', '01980000-0000-7000-8000-000000000a10',
  1, 'command_request', '{}', 3
);
insert into workflow_runs (
  id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
  budget_snapshot_json, auto_resume, created_at, updated_at
) values (
  '01980000-0000-7000-8000-000000000a20', '00000000-0000-7000-8000-0000000000c2',
  '01980000-0000-7000-8000-000000000a20', 'running', '{}', '{}', '{}', 1, 4, 4
);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values (
  '01980000-0000-7000-8000-000000000a10', '01980000-0000-7000-8000-000000000a20',
  '01980000-0000-7000-8000-000000000a11', 'workflow_command', 5
);
insert into activities (
  id, run_id, command_key, activity_type, effect_class, reconciliation_policy_json,
  late_result_policy_json, status, input_json, input_sha256, retry_policy_json, created_at
) values (
  '01980000-0000-7000-8000-000000000a30', '01980000-0000-7000-8000-000000000a20',
  'workflow.agent.run', 'agent.run', 'reconcilable', '{}', '{}', 'pending', '{"context":[]}',
  'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '{}', 6
);
)sql") == SQLITE_OK);
  }
  auto reapplied = migrations.run(connection);
  REQUIRE(reapplied.has_value());
  REQUIRE(*reapplied == 19U);

  centurion::store::console_repository repository(connection);
  auto                                 prepared = repository.prepare_agent_context({
      .snapshot_id_        = "01980000-0000-7000-8000-000000000a40",
      .context_kind_       = centurion::store::agent_context_kind::workflow_run,
      .principal_          = "centurion:test:owner",
      .console_session_id_ = "01980000-0000-7000-8000-000000000a10",
      .turn_id_            = std::nullopt,
      .activity_id_        = "01980000-0000-7000-8000-000000000a30",
      .model_profile_      = "interactive.chat.default",
      .compiler_name_      = "workflow-activity-input",
      .compiler_version_   = "1",
      .tokenizer_version_  = "utf8-bytes-ceil-div-4-v1",
      .limits_             = {.maximum_entries_ = 1, .maximum_bytes_ = 100, .maximum_tokens_ = 100},
      .created_at_         = centurion::store::timestamp(std::chrono::milliseconds(7)),
  });
  REQUIRE_FALSE(prepared.has_value());
  CHECK(prepared.error().code() == centurion::store::error_code::not_found);

  raw_database raw(workspace.database_path());
  CHECK(raw.execute(R"sql(
insert into agent_context_snapshots (
  id, context_kind, console_session_id, turn_id, run_id, activity_id, workflow_input_sha256,
  model_profile, compiler_name, compiler_version, tokenizer_version, maximum_entries,
  maximum_bytes, maximum_tokens, selected_entry_count, selected_bytes, selected_tokens,
  truncated, snapshot_sha256, created_at
) values (
  '01980000-0000-7000-8000-000000000a41', 'workflow_run',
  '01980000-0000-7000-8000-000000000a10', null,
  '01980000-0000-7000-8000-000000000a20', '01980000-0000-7000-8000-000000000a30',
  'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', 'interactive.chat.default',
  'workflow-activity-input', '1', 'utf8-bytes-ceil-div-4-v1', 1, 100, 100, 0, 2, 1, 0,
  'cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc', 7
)
)sql") == SQLITE_CONSTRAINT);
  CHECK(raw.scalar("select count(*) from agent_context_snapshots where context_kind = 'workflow_run';") == 0);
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
insert into agent_context_snapshots (id, context_kind, console_session_id, turn_id, run_id, activity_id,
  workflow_input_sha256, model_profile,
  compiler_name, compiler_version, tokenizer_version, maximum_entries, maximum_bytes, maximum_tokens,
  selected_entry_count, selected_bytes, selected_tokens, truncated, snapshot_sha256, created_at)
values ('01980000-0000-7000-8000-000000000104', 'interactive_turn',
  '01980000-0000-7000-8000-000000000100',
  '01980000-0000-7000-8000-000000000102', '01980000-0000-7000-8000-000000000010',
  '01980000-0000-7000-8000-000000000103', null, 'interactive.chat.default', 'compiler', '1', '1',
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
