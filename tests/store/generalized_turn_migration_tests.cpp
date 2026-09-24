/**
 * @file
 * @brief Verifies reversible schema evolution for generalized durable turns.
 *
 * The suite migrates representative legacy and current databases forward and backward while checking checkpoint,
 * adapter, authority, budget, tool, artifact, and lineage constraints.
 */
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

  [[nodiscard]] auto directory_path() const -> const std::filesystem::path& {
    return _path;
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
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto result = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? std::string_view{} : std::string_view(message)));
  sqlite3_free(message);
  REQUIRE(result == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

auto execute_migration_file(const std::filesystem::path& path, std::string_view name) -> void {
  std::ifstream input(std::filesystem::path(CENTURION_MIGRATIONS) / name);
  REQUIRE(input.is_open());
  execute_raw(path, std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()));
}

auto copied_migrations_with_failing_0016(const std::filesystem::path& destination) -> std::filesystem::path {
  const auto source = std::filesystem::path(CENTURION_MIGRATIONS);
  std::filesystem::create_directories(destination);
  for (const auto& entry : std::filesystem::directory_iterator(source)) {
    if (entry.is_regular_file()) {
      std::filesystem::copy_file(entry.path(), destination / entry.path().filename());
    }
  }
  std::ofstream injected(destination / "0016_generalized_agent_turns.up.sql", std::ios::app);
  REQUIRE(injected.is_open());
  injected << "\nselect raise(abort, 'injected migration 0016 failure');\n";
  injected.close();
  return destination;
}

} // namespace

TEST_CASE("migration 0019 preserves populated legacy snapshots across up down reapply",
          "[store][migration][generalized-turn][response-schema][SCN-1940]") {
  migration_workspace workspace("response-schema-legacy-roundtrip");
  execute_raw(workspace.database_path(), R"sql(
CREATE TABLE model_attempt_adapter_snapshots (
  id TEXT PRIMARY KEY,
  response_schema_sha256 TEXT NOT NULL
);
CREATE TRIGGER model_attempt_adapter_snapshots_are_immutable
BEFORE UPDATE ON model_attempt_adapter_snapshots
BEGIN SELECT raise(ABORT, 'attempt adapter snapshots are immutable'); END;
INSERT INTO model_attempt_adapter_snapshots (id, response_schema_sha256)
VALUES ('legacy-snapshot', 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa');
)sql");

  execute_migration_file(workspace.database_path(), "0019_adapter_response_schema_snapshot.up.sql");
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots WHERE record_version = 1 "
                                          "AND response_schema_json IS NULL") == 1);
  execute_migration_file(workspace.database_path(), "0019_adapter_response_schema_snapshot.down.sql");
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM pragma_table_info('model_attempt_adapter_snapshots') "
                                          "WHERE name IN ('record_version','response_schema_json')") == 0);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots") == 1);
  execute_migration_file(workspace.database_path(), "0019_adapter_response_schema_snapshot.up.sql");
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots WHERE record_version = 1 "
                                          "AND response_schema_json IS NULL") == 1);
}

TEST_CASE("migration 0019 refuses downgrade that would discard reconstructable schema authority",
          "[store][migration][generalized-turn][response-schema][SCN-1940]") {
  migration_workspace workspace("response-schema-v2-downgrade-guard");
  execute_raw(workspace.database_path(), R"sql(
CREATE TABLE model_attempt_adapter_snapshots (
  id TEXT PRIMARY KEY,
  response_schema_sha256 TEXT NOT NULL
);
CREATE TRIGGER model_attempt_adapter_snapshots_are_immutable
BEFORE UPDATE ON model_attempt_adapter_snapshots
BEGIN SELECT raise(ABORT, 'attempt adapter snapshots are immutable'); END;
)sql");
  execute_migration_file(workspace.database_path(), "0019_adapter_response_schema_snapshot.up.sql");
  execute_raw(workspace.database_path(), R"sql(
INSERT INTO model_attempt_adapter_snapshots (
  id, response_schema_sha256, record_version, response_schema_json
) VALUES (
  'v2-snapshot',
  'a2c799262a3ce3c19ef5cdd983bf3d12b43ab3c426227091b909dcb7054738c0',
  2,
  '{"type":"object"}'
);
)sql");

  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(workspace.database_path().c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  std::ifstream input(std::filesystem::path(CENTURION_MIGRATIONS) / "0019_adapter_response_schema_snapshot.down.sql");
  REQUIRE(input.is_open());
  const std::string sql{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  char*             message{};
  CHECK(sqlite3_exec(connection, sql.c_str(), nullptr, nullptr, &message) == SQLITE_CONSTRAINT);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots WHERE record_version = 2 "
                                          "AND response_schema_json = '{\"type\":\"object\"}'") == 1);
}

TEST_CASE("migration 0020 upgrades populated migration 0019 authority and round trips legacy rows",
          "[store][migration][generalized-turn][adapter-authority][populated][SCN-1940]") {
  migration_workspace workspace("adapter-authority-legacy-roundtrip");
  execute_raw(workspace.database_path(), R"sql(
CREATE TABLE model_attempts (id TEXT PRIMARY KEY);
CREATE TABLE agent_turns (id TEXT PRIMARY KEY);
CREATE TABLE console_turn_routing_snapshots (id TEXT PRIMARY KEY);
CREATE TABLE console_turn_route_candidates (
  routing_snapshot_id TEXT NOT NULL, ordinal INTEGER NOT NULL,
  provider TEXT NOT NULL, model TEXT NOT NULL,
  PRIMARY KEY (routing_snapshot_id, ordinal)
);
INSERT INTO model_attempts VALUES ('019f3000-0000-7000-8000-000000000002');
INSERT INTO model_attempts VALUES ('019f3000-0000-7000-8000-000000000012');
INSERT INTO agent_turns VALUES ('019f3000-0000-7000-8000-000000000003');
INSERT INTO agent_turns VALUES ('019f3000-0000-7000-8000-000000000013');
INSERT INTO console_turn_routing_snapshots VALUES ('019f3000-0000-7000-8000-000000000004');
INSERT INTO console_turn_routing_snapshots VALUES ('019f3000-0000-7000-8000-000000000014');
INSERT INTO console_turn_route_candidates VALUES ('019f3000-0000-7000-8000-000000000004', 1, 'provider', 'model');
INSERT INTO console_turn_route_candidates VALUES ('019f3000-0000-7000-8000-000000000014', 1, 'provider', 'model');
CREATE TABLE model_attempt_adapter_snapshots (
  id TEXT PRIMARY KEY, attempt_id TEXT NOT NULL UNIQUE, turn_id TEXT NOT NULL,
  provider TEXT NOT NULL, model TEXT NOT NULL, adapter_profile TEXT NOT NULL,
  adapter_version TEXT NOT NULL, adapter_sha256 TEXT NOT NULL,
  capabilities_json TEXT NOT NULL, capabilities_sha256 TEXT NOT NULL,
  prompt_compiler_version TEXT NOT NULL, tokenizer_version TEXT NOT NULL,
  tool_presentation_sha256 TEXT NOT NULL, response_schema_sha256 TEXT NOT NULL,
  identity_rules_json TEXT NOT NULL, routing_snapshot_id TEXT NOT NULL,
  route_candidate_ordinal INTEGER NOT NULL, input_checkpoint_sha256 TEXT NOT NULL,
  created_at INTEGER NOT NULL, record_version INTEGER NOT NULL,
  response_schema_json TEXT
);
CREATE TRIGGER model_attempt_adapter_snapshots_validate_response_schema
BEFORE INSERT ON model_attempt_adapter_snapshots BEGIN SELECT 1; END;
CREATE TRIGGER model_attempt_adapter_snapshots_validate_lineage
BEFORE INSERT ON model_attempt_adapter_snapshots BEGIN SELECT 1; END;
CREATE TRIGGER model_attempt_adapter_snapshots_are_immutable
BEFORE UPDATE ON model_attempt_adapter_snapshots BEGIN SELECT raise(ABORT, 'immutable'); END;
CREATE TRIGGER model_attempt_adapter_snapshots_are_not_deleted
BEFORE DELETE ON model_attempt_adapter_snapshots BEGIN SELECT raise(ABORT, 'immutable'); END;
INSERT INTO model_attempt_adapter_snapshots VALUES (
  '019f3000-0000-7000-8000-000000000001', '019f3000-0000-7000-8000-000000000002',
  '019f3000-0000-7000-8000-000000000003', 'provider', 'model', 'openai', '1',
  'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '{}',
  '44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a',
  'compiler-1', 'tokenizer-1',
  'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb',
  'cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc', '{}',
  '019f3000-0000-7000-8000-000000000004', 1,
  'dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd', 1, 1, NULL
);
INSERT INTO model_attempt_adapter_snapshots
SELECT
  '019f3000-0000-7000-8000-000000000011', '019f3000-0000-7000-8000-000000000012',
  '019f3000-0000-7000-8000-000000000013', provider, model, adapter_profile,
  adapter_version, adapter_sha256, capabilities_json, capabilities_sha256,
  prompt_compiler_version, tokenizer_version, tool_presentation_sha256,
  'a2c799262a3ce3c19ef5cdd983bf3d12b43ab3c426227091b909dcb7054738c0',
  identity_rules_json, '019f3000-0000-7000-8000-000000000014',
  route_candidate_ordinal, input_checkpoint_sha256, created_at, 2,
  '{"type":"object"}'
FROM model_attempt_adapter_snapshots WHERE record_version = 1;
)sql");

  execute_migration_file(workspace.database_path(), "0020_reconstructable_adapter_authority.up.sql");
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots WHERE record_version = 1 "
                                          "AND routing_authority_kind = 'console_turn' "
                                          "AND adapter_manifest_json IS NULL AND tool_presentation_json IS NULL "
                                          "AND identity_rules_sha256 IS NULL") == 1);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots WHERE record_version = 2 "
                                          "AND response_schema_json = '{\"type\":\"object\"}' "
                                          "AND adapter_manifest_json IS NULL AND tool_presentation_json IS NULL "
                                          "AND identity_rules_sha256 IS NULL") == 1);
  execute_migration_file(workspace.database_path(), "0020_reconstructable_adapter_authority.down.sql");
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM pragma_table_info('model_attempt_adapter_snapshots') "
                                          "WHERE name IN ('routing_authority_kind','adapter_manifest_json',"
                                          "'tool_presentation_json','identity_rules_sha256')") == 0);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots") == 2);
  execute_migration_file(workspace.database_path(), "0020_reconstructable_adapter_authority.up.sql");
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots WHERE record_version = 1 "
                                          "AND routing_authority_kind = 'console_turn'") == 1);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots WHERE record_version = 2 "
                                          "AND adapter_manifest_json IS NULL") == 1);
}

TEST_CASE("migration 0016 applies, preserves legacy shape on downgrade, and reapplies",
          "[store][migration][generalized-turn][SCN-1938]") {
  migration_workspace workspace("lifecycle");
  auto                database   = open_database(workspace.database_path());
  auto                migrations = load_migrations();

  const auto applied = migrations.run(database);
  INFO((applied ? std::string{} : std::string(applied.error().message())));
  REQUIRE(applied.has_value());
  CHECK(*applied == 32U);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from pragma_table_info('artifact_uploads') where name = 'commit_object_key'") == 1);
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

  REQUIRE(database.close().has_value());
  database            = open_database(workspace.database_path());
  const auto verified = migrations.status(database);
  REQUIRE(verified.has_value());
  CHECK(std::ranges::count_if(*verified, [](const auto& status) { return status.applied_; }) == 32);

  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations.revert(database) == 32);
  REQUIRE(**migrations.revert(database) == 31);
  REQUIRE(**migrations.revert(database) == 30);
  REQUIRE(**migrations.revert(database) == 29);
  REQUIRE(**migrations.revert(database) == 28);
  const auto reverted_bundle_authorization = migrations.revert(database);
  REQUIRE(reverted_bundle_authorization.has_value());
  REQUIRE(reverted_bundle_authorization->has_value());
  CHECK(**reverted_bundle_authorization == 27);
  const auto reverted_workflow_bundles = migrations.revert(database);
  REQUIRE(reverted_workflow_bundles.has_value());
  REQUIRE(reverted_workflow_bundles->has_value());
  CHECK(**reverted_workflow_bundles == 26);
  const auto reverted_effect_records = migrations.revert(database);
  REQUIRE(reverted_effect_records.has_value());
  REQUIRE(reverted_effect_records->has_value());
  CHECK(**reverted_effect_records == 25);

  const auto reverted_contract_references = migrations.revert(database);
  REQUIRE(reverted_contract_references.has_value());
  REQUIRE(reverted_contract_references->has_value());
  CHECK(**reverted_contract_references == 24);

  const auto reverted_checkpoint_history = migrations.revert(database);
  REQUIRE(reverted_checkpoint_history.has_value());
  REQUIRE(reverted_checkpoint_history->has_value());
  CHECK(**reverted_checkpoint_history == 23);

  const auto reverted_commit_object_key = migrations.revert(database);
  REQUIRE(reverted_commit_object_key.has_value());
  REQUIRE(reverted_commit_object_key->has_value());
  CHECK(**reverted_commit_object_key == 22);

  const auto reverted_checkpoint_history_before_legacy = migrations.revert(database);
  REQUIRE(reverted_checkpoint_history_before_legacy.has_value());
  REQUIRE(reverted_checkpoint_history_before_legacy->has_value());
  CHECK(**reverted_checkpoint_history_before_legacy == 21);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from pragma_table_info('artifact_uploads') where name = 'commit_object_key'") == 0);

  const auto reverted_adapter_authority = migrations.revert(database);
  REQUIRE(reverted_adapter_authority.has_value());
  REQUIRE(reverted_adapter_authority->has_value());
  CHECK(**reverted_adapter_authority == 20);

  const auto reverted_schema_snapshot = migrations.revert(database);
  REQUIRE(reverted_schema_snapshot.has_value());
  REQUIRE(reverted_schema_snapshot->has_value());
  CHECK(**reverted_schema_snapshot == 19);

  const auto reverted_lineage = migrations.revert(database);
  REQUIRE(reverted_lineage.has_value());
  REQUIRE(reverted_lineage->has_value());
  CHECK(**reverted_lineage == 18);

  const auto reverted_admission = migrations.revert(database);
  REQUIRE(reverted_admission.has_value());
  REQUIRE(reverted_admission->has_value());
  CHECK(**reverted_admission == 17);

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
  CHECK(*reapplied == 17U);
  CHECK(scalar(workspace.database_path(), "select count(*) from _sqlx_migrations where version = 16") == 1);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from pragma_table_info('artifact_uploads') where name = 'commit_object_key'") == 1);
}

TEST_CASE("migration 0016 failure rolls back to the complete migration 0015 schema and history",
          "[store][migration][generalized-turn][fault][SCN-1940]") {
  migration_workspace workspace("upgrade-fault");
  auto                database   = open_database(workspace.database_path());
  const auto          source     = copied_migrations_with_failing_0016(workspace.directory_path() / "migrations");
  auto                migrations = centurion::store::migrator::load(source);
  REQUIRE(migrations.has_value());

  const auto failed = migrations->run(database);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == centurion::store::error_code::sqlite);
  CHECK(scalar(workspace.database_path(), "select max(version) from _sqlx_migrations") == 15);
  CHECK(scalar(workspace.database_path(), "select count(*) from sqlite_schema where type = 'table' and name = 'agent_turns'") ==
        0);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from pragma_table_info('model_attempts') where name = 'record_version'") == 0);
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_foreign_key_check") == 0);
}

TEST_CASE("populated migration 0015 foreign-key lineage survives 0016 through 0019 downgrade-reapply symmetry",
          "[store][migration][generalized-turn][populated][SCN-1940]") {
  migration_workspace workspace("populated-upgrade");
  auto                database   = open_database(workspace.database_path());
  auto                migrations = load_migrations();
  REQUIRE(migrations.run(database).has_value());
  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations.revert(database) == 32);
  REQUIRE(**migrations.revert(database) == 31);
  REQUIRE(**migrations.revert(database) == 30);
  REQUIRE(**migrations.revert(database) == 29);
  REQUIRE(**migrations.revert(database) == 28);
  const auto reverted_bundle_authorization = migrations.revert(database);
  REQUIRE(reverted_bundle_authorization.has_value());
  REQUIRE(reverted_bundle_authorization->has_value());
  CHECK(**reverted_bundle_authorization == 27);
  const auto reverted_workflow_bundles = migrations.revert(database);
  REQUIRE(reverted_workflow_bundles.has_value());
  REQUIRE(reverted_workflow_bundles->has_value());
  CHECK(**reverted_workflow_bundles == 26);
  const auto reverted_effect_records = migrations.revert(database);
  REQUIRE(reverted_effect_records.has_value());
  REQUIRE(reverted_effect_records->has_value());
  CHECK(**reverted_effect_records == 25);

  const auto reverted_contract_references = migrations.revert(database);
  REQUIRE(reverted_contract_references.has_value());
  REQUIRE(reverted_contract_references->has_value());
  CHECK(**reverted_contract_references == 24);

  const auto reverted_checkpoint_history = migrations.revert(database);
  REQUIRE(reverted_checkpoint_history.has_value());
  REQUIRE(reverted_checkpoint_history->has_value());
  CHECK(**reverted_checkpoint_history == 23);
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  CHECK(scalar(workspace.database_path(), "select max(version) from _sqlx_migrations") == 15);

  execute_raw(workspace.database_path(), R"sql(
INSERT INTO workflow_definitions (
 id,name,version,source,source_sha256,lua_version,engine_version,
 capabilities_json,default_policy_json,origin,created_at)
VALUES ('019f2000-0000-7000-8000-000000000010','migration.populated.test',1,'return true',
 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa','5.5','1','{}','{}','builtin',1);
INSERT INTO console_sessions (id,owner_principal,status,created_at,updated_at)
VALUES ('019f2000-0000-7000-8000-000000000001','centurion:test:migration-owner','open',1,1);
INSERT INTO console_entries (id,console_session_id,sequence,kind,content_json,created_at)
VALUES ('019f2000-0000-7000-8000-000000000002','019f2000-0000-7000-8000-000000000001',1,'user_input','{}',2);
INSERT INTO workflow_runs (
 id,definition_id,root_run_id,status,input_json,policy_snapshot_json,budget_snapshot_json,auto_resume,created_at,updated_at)
VALUES ('019f2000-0000-7000-8000-000000000003','019f2000-0000-7000-8000-000000000010',
 '019f2000-0000-7000-8000-000000000003','running','{}','{}','{}',1,3,3);
INSERT INTO console_run_links (console_session_id,run_id,source_entry_id,relationship,created_at)
VALUES ('019f2000-0000-7000-8000-000000000001','019f2000-0000-7000-8000-000000000003',
 '019f2000-0000-7000-8000-000000000002','chat_turn',3);
INSERT INTO console_turns (
 id,console_session_id,input_entry_id,run_id,response_commit_key,terminal_notice_commit_key,status,created_at,updated_at)
VALUES ('019f2000-0000-7000-8000-000000000005','019f2000-0000-7000-8000-000000000001',
 '019f2000-0000-7000-8000-000000000002','019f2000-0000-7000-8000-000000000003','response','notice','running',3,3);
INSERT INTO activities (
 id,run_id,command_key,activity_type,effect_class,reconciliation_policy_json,late_result_policy_json,
 status,input_json,input_sha256,retry_policy_json,created_at)
VALUES ('019f2000-0000-7000-8000-000000000004','019f2000-0000-7000-8000-000000000003',
 'interactive.chat.turn.agent','agent.run','reconcilable','{}','{}','running','{}',
 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa','{}',4);
INSERT INTO agent_context_snapshots (
 id,context_kind,console_session_id,turn_id,run_id,activity_id,workflow_input_sha256,
 model_profile,compiler_name,compiler_version,tokenizer_version,maximum_entries,maximum_bytes,maximum_tokens,
 selected_entry_count,selected_bytes,selected_tokens,truncated,snapshot_sha256,created_at)
VALUES ('019f2000-0000-7000-8000-000000000006','interactive_turn','019f2000-0000-7000-8000-000000000001',
 '019f2000-0000-7000-8000-000000000005','019f2000-0000-7000-8000-000000000003',
 '019f2000-0000-7000-8000-000000000004',null,'test','compiler','1','1',8,4096,1024,1,2,1,0,
 'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb',5);
INSERT INTO agent_context_snapshot_entries (snapshot_id,ordinal,entry_id,sequence,kind,content_sha256)
VALUES ('019f2000-0000-7000-8000-000000000006',1,'019f2000-0000-7000-8000-000000000002',1,'user_input',
 '44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a');
INSERT INTO agent_sessions (
 id,run_id,activity_id,context_snapshot_id,model_profile,status,maximum_model_attempts,maximum_model_tokens,started_at)
VALUES ('019f2000-0000-7000-8000-000000000007','019f2000-0000-7000-8000-000000000003',
 '019f2000-0000-7000-8000-000000000004','019f2000-0000-7000-8000-000000000006','test','running',4,8192,6);
INSERT INTO model_attempts (id,session_id,ordinal,provider,model,endpoint_adapter,routing_reason,status,started_at)
VALUES ('019f2000-0000-7000-8000-000000000008','019f2000-0000-7000-8000-000000000007',1,
 'provider','model','openai','initial','running',7);
)sql");
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_foreign_key_check") == 0);

  const auto upgraded = migrations.run(database);
  REQUIRE(upgraded.has_value());
  CHECK(*upgraded == 17);
  CHECK(scalar(workspace.database_path(), "select record_version from model_attempts") == 1);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from model_attempts where turn_id is null and input_checkpoint_id is null and "
               "adapter_snapshot_id is null") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_foreign_key_check") == 0);

  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations.revert(database) == 32);
  REQUIRE(**migrations.revert(database) == 31);
  REQUIRE(**migrations.revert(database) == 30);
  REQUIRE(**migrations.revert(database) == 29);
  REQUIRE(**migrations.revert(database) == 28);
  const auto reverted_bundle_authorization_again = migrations.revert(database);
  REQUIRE(reverted_bundle_authorization_again.has_value());
  REQUIRE(reverted_bundle_authorization_again->has_value());
  CHECK(**reverted_bundle_authorization_again == 27);
  const auto reverted_workflow_bundles_again = migrations.revert(database);
  REQUIRE(reverted_workflow_bundles_again.has_value());
  REQUIRE(reverted_workflow_bundles_again->has_value());
  CHECK(**reverted_workflow_bundles_again == 26);
  const auto reverted_effect_records_again = migrations.revert(database);
  REQUIRE(reverted_effect_records_again.has_value());
  REQUIRE(reverted_effect_records_again->has_value());
  CHECK(**reverted_effect_records_again == 25);

  const auto reverted_contract_references_again = migrations.revert(database);
  REQUIRE(reverted_contract_references_again.has_value());
  REQUIRE(reverted_contract_references_again->has_value());
  CHECK(**reverted_contract_references_again == 24);

  const auto reverted_checkpoint_history_again = migrations.revert(database);
  REQUIRE(reverted_checkpoint_history_again.has_value());
  REQUIRE(reverted_checkpoint_history_again->has_value());
  CHECK(**reverted_checkpoint_history_again == 23);
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  CHECK(scalar(workspace.database_path(), "select count(*) from model_attempts") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_foreign_key_check") == 0);
  const auto reapplied = migrations.run(database);
  REQUIRE(reapplied.has_value());
  CHECK(*reapplied == 15);
  CHECK(scalar(workspace.database_path(), "select record_version from model_attempts") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_foreign_key_check") == 0);

  execute_raw(workspace.database_path(), R"sql(
BEGIN IMMEDIATE;
PRAGMA defer_foreign_keys = ON;
INSERT INTO agent_turns (
 id,session_id,ordinal,run_id,activity_id,console_turn_id,status,generation,
 initial_checkpoint_id,current_checkpoint_id,budget_json,budget_sha256,
 run_control_generation,cancellation_generation,created_at,updated_at)
VALUES ('019f2000-0000-7000-8000-000000000009','019f2000-0000-7000-8000-000000000007',1,
 '019f2000-0000-7000-8000-000000000003','019f2000-0000-7000-8000-000000000004',
 '019f2000-0000-7000-8000-000000000005','prepared',1,
 '019f2000-0000-7000-8000-00000000000a','019f2000-0000-7000-8000-00000000000a','{}',
 '44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a',0,0,8,8);
INSERT INTO agent_turn_checkpoints (
 id,turn_id,ordinal,kind,checkpoint_json,content_sha256,source_reference_sha256,
 context_references_json,entry_references_json,tool_call_references_json,artifact_references_json,
 remaining_budget_json,created_at)
VALUES ('019f2000-0000-7000-8000-00000000000a','019f2000-0000-7000-8000-000000000009',1,'input','{}',
 '44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a',
 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa',
 '["019f2000-0000-7000-8000-000000000006"]','[]','[]','[]','{}',8);
COMMIT;
)sql");
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_foreign_key_check") == 0);
  // One step per migration above 0016; prepended, never renumbered, because a
  // ladder one step short stops reaching the migration whose refusal is asserted.
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  REQUIRE(migrations.revert(database).has_value());
  const auto refused = migrations.revert(database);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == centurion::store::error_code::sqlite);
  CHECK(scalar(workspace.database_path(), "select count(*) from agent_turns") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from agent_turn_checkpoints") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from _sqlx_migrations where version = 16") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_foreign_key_check") == 0);
}

TEST_CASE("migration 0016 downgrade failure preserves generalized rows, schema, and history",
          "[store][migration][generalized-turn][SCN-1940]") {
  migration_workspace workspace("guard");
  auto                database   = open_database(workspace.database_path());
  auto                migrations = load_migrations();
  REQUIRE(migrations.run(database).has_value());

  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations.revert(database) == 32);
  REQUIRE(**migrations.revert(database) == 31);
  REQUIRE(**migrations.revert(database) == 30);
  REQUIRE(**migrations.revert(database) == 29);
  REQUIRE(**migrations.revert(database) == 28);
  const auto reverted_bundle_authorization = migrations.revert(database);
  REQUIRE(reverted_bundle_authorization.has_value());
  REQUIRE(reverted_bundle_authorization->has_value());
  CHECK(**reverted_bundle_authorization == 27);
  const auto reverted_workflow_bundles = migrations.revert(database);
  REQUIRE(reverted_workflow_bundles.has_value());
  REQUIRE(reverted_workflow_bundles->has_value());
  CHECK(**reverted_workflow_bundles == 26);
  const auto reverted_effect_records = migrations.revert(database);
  REQUIRE(reverted_effect_records.has_value());
  REQUIRE(reverted_effect_records->has_value());
  CHECK(**reverted_effect_records == 25);

  const auto reverted_contract_references = migrations.revert(database);
  REQUIRE(reverted_contract_references.has_value());
  REQUIRE(reverted_contract_references->has_value());
  CHECK(**reverted_contract_references == 24);

  const auto reverted_checkpoint_history = migrations.revert(database);
  REQUIRE(reverted_checkpoint_history.has_value());
  REQUIRE(reverted_checkpoint_history->has_value());
  CHECK(**reverted_checkpoint_history == 23);

  const auto reverted_commit_object_key = migrations.revert(database);
  REQUIRE(reverted_commit_object_key.has_value());
  REQUIRE(reverted_commit_object_key->has_value());
  CHECK(**reverted_commit_object_key == 22);

  const auto reverted_adapter = migrations.revert(database);
  REQUIRE(reverted_adapter.has_value());
  REQUIRE(reverted_adapter->has_value());
  CHECK(**reverted_adapter == 21);

  const auto reverted_schema = migrations.revert(database);
  REQUIRE(reverted_schema.has_value());
  REQUIRE(reverted_schema->has_value());
  CHECK(**reverted_schema == 20);

  const auto reverted_lineage = migrations.revert(database);
  REQUIRE(reverted_lineage.has_value());
  REQUIRE(reverted_lineage->has_value());
  CHECK(**reverted_lineage == 19);

  const auto reverted_admission = migrations.revert(database);
  REQUIRE(reverted_admission.has_value());
  REQUIRE(reverted_admission->has_value());
  CHECK(**reverted_admission == 18);

  const auto reverted_generalized = migrations.revert(database);
  REQUIRE(reverted_generalized.has_value());
  REQUIRE(reverted_generalized->has_value());
  CHECK(**reverted_generalized == 17);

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
