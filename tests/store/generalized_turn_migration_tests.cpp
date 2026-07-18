#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

class migration_workspace {
  std::filesystem::path _path;

public:
  explicit migration_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() / std::format("centurion-generalized-turn-{}-{}", name,
                                                                   std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~migration_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open({.path_ = path});
  INFO((database ? std::string_view{} : database.error().message()));
  REQUIRE(database.has_value());
  return std::move(*database);
}

auto load_migrations() -> centurion::store::migrator {
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  return std::move(*migrations);
}

auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement{};
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto result = sqlite3_column_int64(statement, 0);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return result;
}

auto execute_raw(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto result = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? std::string_view{} : std::string_view(message)));
  sqlite3_free(message);
  REQUIRE(result == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

} // namespace

TEST_CASE("migration 0016 applies, preserves legacy shape on downgrade, and reapplies",
          "[store][migration][generalized-turn][SCN-1938]") {
  migration_workspace workspace("lifecycle");
  auto                database   = open_database(workspace.database_path());
  auto                migrations = load_migrations();

  const auto applied = migrations.run(database);
  INFO((applied ? std::string{} : std::string(applied.error().message())));
  REQUIRE(applied.has_value());
  CHECK(*applied == 17U);
  CHECK(scalar(workspace.database_path(), "select count(*) from sqlite_schema where type = 'table' and name in "
                                          "('agent_turns','agent_turn_checkpoints','model_attempt_adapter_snapshots',"
                                          "'artifacts','artifact_uploads','rpc_audit_entries')") == 6);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from pragma_table_info('model_attempts') where name in "
               "('record_version','turn_id','continuation_ordinal','input_checkpoint_id','adapter_snapshot_id')") == 5);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from pragma_table_info('tool_calls') where name in "
               "('record_version','turn_id','input_checkpoint_id','batch_ordinal','batch_position')") == 5);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from sqlite_schema where type = 'trigger' and name in "
               "('agent_turn_checkpoints_are_immutable','agent_turn_checkpoints_are_not_deleted',"
               "'model_attempt_adapter_snapshots_are_immutable','model_attempt_adapter_snapshots_are_not_deleted')") == 4);
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_foreign_key_check") == 0);

  const auto reverted_lineage = migrations.revert(database);
  REQUIRE(reverted_lineage.has_value());
  REQUIRE(reverted_lineage->has_value());
  CHECK(**reverted_lineage == 17);

  const auto reverted = migrations.revert(database);
  INFO((reverted && reverted->has_value() ? std::string{}
        : reverted                        ? "nothing reverted"
                                          : std::string(reverted.error().message())));
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  CHECK(**reverted == 16);
  CHECK(scalar(workspace.database_path(), "select count(*) from sqlite_schema where type = 'table' and name = 'agent_turns'") ==
        0);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from pragma_table_info('model_attempts') where name = 'record_version'") == 0);
  CHECK(scalar(workspace.database_path(), "select count(*) from _sqlx_migrations where version = 16") == 0);
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_foreign_key_check") == 0);

  const auto reapplied = migrations.run(database);
  INFO((reapplied ? std::string{} : std::string(reapplied.error().message())));
  REQUIRE(reapplied.has_value());
  CHECK(*reapplied == 2U);
  CHECK(scalar(workspace.database_path(), "select count(*) from _sqlx_migrations where version = 16") == 1);
}

TEST_CASE("migration 0016 downgrade failure preserves generalized rows, schema, and history",
          "[store][migration][generalized-turn][SCN-1940]") {
  migration_workspace workspace("guard");
  auto                database   = open_database(workspace.database_path());
  auto                migrations = load_migrations();
  REQUIRE(migrations.run(database).has_value());

  const auto reverted_lineage = migrations.revert(database);
  REQUIRE(reverted_lineage.has_value());
  REQUIRE(reverted_lineage->has_value());
  CHECK(**reverted_lineage == 17);

  execute_raw(workspace.database_path(), R"sql(
    pragma foreign_keys = off;
    insert into artifacts (
      id, run_id, kind, title, storage_uri, content_sha256, byte_size,
      media_type, storage_class, chunk_size, metadata_json, created_at
    ) values (
      '019f0000-0000-7000-8000-000000000001',
      '019f0000-0000-7000-8000-000000000002',
      'binary', 'migration guard', 'managed/opaque-object',
      'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa',
      1, 'application/octet-stream', 'managed_file', 65536, '{}', 100
    );
  )sql");

  const auto reverted = migrations.revert(database);
  REQUIRE_FALSE(reverted.has_value());
  CHECK(reverted.error().code() == centurion::store::error_code::sqlite);
  CHECK(scalar(workspace.database_path(), "select count(*) from artifacts") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from sqlite_schema where type = 'table' and name = 'agent_turns'") ==
        1);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from pragma_table_info('model_attempts') where name = 'record_version'") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from _sqlx_migrations where version = 16") == 1);
}

TEST_CASE("migration 0016 admits one atomic generalized turn and initial checkpoint fact",
          "[store][migration][generalized-turn][SCN-1938]") {
  migration_workspace workspace("atomic-admission");
  auto                database   = open_database(workspace.database_path());
  auto                migrations = load_migrations();
  REQUIRE(migrations.run(database).has_value());

  execute_raw(workspace.database_path(), R"sql(
    pragma foreign_keys = off;
    drop trigger agent_context_snapshots_validate_lineage;
    insert into workflow_definitions (
      id, name, version, source, source_sha256, lua_version, engine_version,
      capabilities_json, default_policy_json, origin, created_at
    ) values (
      '019f0000-0000-7000-8000-000000000101', 'generalized.test', 1,
      'return true',
      'ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff',
      '5.5', '1', '{}', '{}', 'builtin', 99
    );
    insert into console_sessions (id, owner_principal, status, created_at, updated_at)
    values (
      '019f0000-0000-7000-8000-000000000104',
      'centurion:test:generalized', 'open', 99, 99
    );
    insert into workflow_runs (
      id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
      budget_snapshot_json, auto_resume, created_at, updated_at
    ) values (
      '019f0000-0000-7000-8000-000000000100',
      '019f0000-0000-7000-8000-000000000101',
      '019f0000-0000-7000-8000-000000000100',
      'running', '{}', '{}', '{}', 1, 100, 100
    );
    insert into activities (
      id, run_id, command_key, activity_type, effect_class,
      reconciliation_policy_json, late_result_policy_json, status, input_json,
      input_sha256, retry_policy_json, created_at
    ) values (
      '019f0000-0000-7000-8000-000000000102',
      '019f0000-0000-7000-8000-000000000100',
      'generalized.turn', 'agent.run', 'reconcilable', '{}', '{}', 'running', '{}',
      'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '{}', 101
    );
    insert into agent_context_snapshots (
      id, context_kind, console_session_id, turn_id, run_id, activity_id,
      workflow_input_sha256, model_profile, compiler_name, compiler_version,
      tokenizer_version, maximum_entries, maximum_bytes, maximum_tokens,
      selected_entry_count, selected_bytes, selected_tokens, truncated,
      snapshot_sha256, created_at
    ) values (
      '019f0000-0000-7000-8000-000000000103', 'workflow_run',
      '019f0000-0000-7000-8000-000000000104', null,
      '019f0000-0000-7000-8000-000000000100',
      '019f0000-0000-7000-8000-000000000102',
      'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa',
      'generalized.default', 'compiler', '1', '1', 1, 1024, 128, 0, 2, 1, 0,
      'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb', 102
    );
    insert into agent_sessions (
      id, run_id, activity_id, context_snapshot_id, model_profile, status,
      maximum_model_attempts, maximum_model_tokens, started_at
    ) values (
      '019f0000-0000-7000-8000-000000000105',
      '019f0000-0000-7000-8000-000000000100',
      '019f0000-0000-7000-8000-000000000102',
      '019f0000-0000-7000-8000-000000000103',
      'generalized.default', 'running', 4, 8192, 103
    );
    pragma foreign_keys = on;
    begin immediate;
    pragma defer_foreign_keys = on;
    insert into agent_turns (
      id, session_id, ordinal, run_id, activity_id, status, generation,
      initial_checkpoint_id, current_checkpoint_id, budget_json, budget_sha256,
      run_control_generation, cancellation_generation, created_at, updated_at
    ) values (
      '019f0000-0000-7000-8000-000000000106',
      '019f0000-0000-7000-8000-000000000105', 1,
      '019f0000-0000-7000-8000-000000000100',
      '019f0000-0000-7000-8000-000000000102', 'prepared', 1,
      '019f0000-0000-7000-8000-000000000107',
      '019f0000-0000-7000-8000-000000000107',
      '{"attempts":4,"tool_calls":8}',
      'cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc',
      0, 0, 104, 104
    );
    insert into agent_turn_checkpoints (
      id, turn_id, ordinal, kind, checkpoint_json, content_sha256,
      source_reference_sha256, context_references_json, entry_references_json,
      tool_call_references_json, artifact_references_json, remaining_budget_json,
      created_at
    ) values (
      '019f0000-0000-7000-8000-000000000107',
      '019f0000-0000-7000-8000-000000000106', 1, 'input',
      '{"accepted":true}',
      'dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd',
      'eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee',
      '["019f0000-0000-7000-8000-000000000103"]', '[]', '[]', '[]',
      '{"attempts":4,"tool_calls":8}', 104
    );
    commit;
  )sql");

  CHECK(scalar(workspace.database_path(),
               "select count(*) from agent_turns inner join agent_turn_checkpoints "
               "on agent_turns.initial_checkpoint_id = agent_turn_checkpoints.id "
               "where agent_turns.id = '019f0000-0000-7000-8000-000000000106' "
               "and agent_turns.current_checkpoint_id = agent_turn_checkpoints.id "
               "and agent_turn_checkpoints.ordinal = 1 and agent_turn_checkpoints.kind = 'input'") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_foreign_key_check") == 0);
}
