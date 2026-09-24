/**
 * @file
 * @brief Verifies durable pause, resume, cancel, and generation fencing.
 *
 * The suite drives legal and conflicting run-control transitions, activity stop policy, request replay, event emission,
 * and worker-visible generations in `centurion.store`.
 */
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

class control_workspace {
  std::filesystem::path _path;

public:
  explicit control_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-control-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~control_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto at(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'760'000'000'000 + offset));
}

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto opened = centurion::store::database::open({.path_ = path, .create_ = true});
  INFO((opened ? std::string_view{} : opened.error().message()));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto migrations() -> centurion::store::migrator {
  auto loaded = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((loaded ? std::string_view{} : loaded.error().message()));
  REQUIRE(loaded.has_value());
  return std::move(*loaded);
}

auto execute(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code = sqlite3_exec(raw, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? "" : message));
  sqlite3_free(message);
  REQUIRE(code == SQLITE_OK);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
}

auto execute_fails(const std::filesystem::path& path, std::string_view sql) -> void {
  INFO(sql);
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code = sqlite3_exec(raw, std::string(sql).c_str(), nullptr, nullptr, &message);
  sqlite3_free(message);
  CHECK(code == SQLITE_CONSTRAINT);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
}

auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement{};
  REQUIRE(sqlite3_prepare_v2(raw, std::string(sql).c_str(), -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto value = sqlite3_column_int64(statement, 0);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
  return value;
}

auto definition() -> centurion::store::workflow_definition {
  return {.id_                    = "019a0000-0000-7000-8000-000000000001",
          .name_                  = "control-test",
          .version_               = 1,
          .source_                = "return workflow.complete({ ok = true })\n",
          .source_sha256_         = std::string(64, 'a'),
          .lua_version_           = "5.5",
          .engine_version_        = "1",
          .capabilities_json_     = "{}",
          .default_policy_json_   = "{}",
          .origin_                = centurion::store::workflow_origin::builtin,
          .created_by_session_id_ = std::nullopt,
          .created_at_            = at()};
}

auto new_run(std::string id, std::string event_id, std::optional<std::string> parent = std::nullopt)
    -> centurion::store::new_workflow_run {
  const auto root = parent ? std::optional<std::string>{"019a0000-0000-7000-8000-000000000010"} : std::nullopt;
  return {
      .id_                    = std::move(id),
      .definition_id_         = "019a0000-0000-7000-8000-000000000001",
      .parent_run_id_         = std::move(parent),
      .root_run_id_           = root,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = root ? std::optional<std::string>{"child-one"} : std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_ =
          R"json({"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json",
      .budget_snapshot_json_ =
          R"json({"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000})json",
      .auto_resume_          = true,
      .event_id_             = std::move(event_id),
      .correlation_id_       = "019a0000-0000-7000-8000-000000000090",
      .started_payload_json_ = "{}",
      .created_at_           = at(1)};
}

auto link_console(const std::filesystem::path& path, std::string_view run_id) -> void {
  execute(path, std::format(R"sql(
insert or ignore into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('019a0000-0000-7000-8000-000000000080', 'principal:operator', 'open', 1, 1);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
select '019a0000-0000-7000-8000-000000000081', '019a0000-0000-7000-8000-000000000080', 1,
       'command_request', '{{}}', 1
where not exists (
  select 1 from console_entries where id = '019a0000-0000-7000-8000-000000000081'
);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values ('019a0000-0000-7000-8000-000000000080', '{}',
        '019a0000-0000-7000-8000-000000000081', 'workflow_command', 1);
)sql",
                            run_id));
}

auto identity(std::string request_id, char hash, std::string method) -> centurion::store::rpc_request_identity {
  return {.principal_      = "principal:operator",
          .request_id_     = std::move(request_id),
          .api_version_    = "centurion.v1",
          .service_        = "centurion.v1.RunService",
          .method_         = std::move(method),
          .request_sha256_ = std::string(64, hash)};
}

auto factory() -> centurion::store::run_control_event_factory {
  static std::atomic<std::uint64_t> counter{0x100};
  return [](std::string_view, std::string_view event_type, std::optional<std::string_view>, std::uint64_t generation,
            std::uint64_t) -> std::expected<centurion::store::run_control_event_values, centurion::store::error> {
    return centurion::store::run_control_event_values{
        .id_           = std::format("019a0000-0000-7000-8000-{:012x}", counter.fetch_add(1)),
        .payload_json_ = std::format(
            R"json({{"control_generation":{},"control_origin_run_id":"019a0000-0000-7000-8000-000000000010","event_type":"{}"}})json",
            generation, event_type)};
  };
}

auto request(centurion::store::run_control_operation operation, std::uint64_t sequence, std::string request_id, char hash,
             std::int64_t offset) -> centurion::store::run_control_request {
  const auto method = operation == centurion::store::run_control_operation::pause    ? "PauseRun"
                      : operation == centurion::store::run_control_operation::resume ? "ResumeRun"
                                                                                     : "CancelRun";
  return {.operation_               = operation,
          .console_session_id_      = "019a0000-0000-7000-8000-000000000080",
          .run_id_                  = "019a0000-0000-7000-8000-000000000010",
          .expected_event_sequence_ = sequence,
          .correlation_id_          = "019a0000-0000-7000-8000-000000000090",
          .reason_                  = "operator requested",
          .requested_at_            = at(offset),
          .rpc_request_             = identity(std::move(request_id), hash, method),
          .event_factory_           = factory()};
}

auto transition(std::string_view run_id, centurion::store::run_status from, std::uint64_t sequence,
                centurion::store::run_status to, std::string event_id, std::int64_t offset) -> centurion::store::run_transition {
  return {.run_id_             = std::string(run_id),
          .expected_status_    = from,
          .expected_sequence_  = sequence,
          .target_status_      = to,
          .result_json_        = std::nullopt,
          .error_json_         = std::nullopt,
          .event_id_           = std::move(event_id),
          .event_type_         = "workflow.status_changed",
          .command_key_        = std::nullopt,
          .activity_id_        = std::nullopt,
          .causation_event_id_ = std::nullopt,
          .correlation_id_     = "019a0000-0000-7000-8000-000000000090",
          .payload_json_       = "{}",
          .created_at_         = at(offset)};
}

auto check_same_run(const centurion::store::workflow_run& actual, const centurion::store::workflow_run& expected) -> void {
  CHECK(actual.id_ == expected.id_);
  CHECK(actual.definition_id_ == expected.definition_id_);
  CHECK(actual.parent_run_id_ == expected.parent_run_id_);
  CHECK(actual.root_run_id_ == expected.root_run_id_);
  CHECK(actual.continued_from_run_id_ == expected.continued_from_run_id_);
  CHECK(actual.history_generation_ == expected.history_generation_);
  CHECK(actual.parent_command_key_ == expected.parent_command_key_);
  CHECK(actual.status_ == expected.status_);
  CHECK(actual.input_json_ == expected.input_json_);
  CHECK(actual.result_json_ == expected.result_json_);
  CHECK(actual.error_json_ == expected.error_json_);
  CHECK(actual.policy_snapshot_json_ == expected.policy_snapshot_json_);
  CHECK(actual.budget_snapshot_json_ == expected.budget_snapshot_json_);
  CHECK(actual.auto_resume_ == expected.auto_resume_);
  CHECK(actual.control_intent_ == expected.control_intent_);
  CHECK(actual.control_generation_ == expected.control_generation_);
  CHECK(actual.control_origin_run_id_ == expected.control_origin_run_id_);
  CHECK(actual.control_requested_at_ == expected.control_requested_at_);
  CHECK(actual.cancellation_generation_ == expected.cancellation_generation_);
  CHECK(actual.replay_count_ == expected.replay_count_);
  CHECK(actual.resume_count_ == expected.resume_count_);
  CHECK(actual.last_event_sequence_ == expected.last_event_sequence_);
  CHECK(actual.started_at_ == expected.started_at_);
  CHECK(actual.suspended_at_ == expected.suspended_at_);
  CHECK(actual.completed_at_ == expected.completed_at_);
  CHECK(actual.created_at_ == expected.created_at_);
  CHECK(actual.updated_at_ == expected.updated_at_);
}

} // namespace

TEST_CASE("run-control migration is reversible and preserves prior rows", "[store][control][migration]") {
  control_workspace workspace("migration");
  auto              database = open_database(workspace.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 32U);

  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrator.revert(database) == 32);
  REQUIRE(**migrator.revert(database) == 31);
  REQUIRE(**migrator.revert(database) == 30);
  REQUIRE(**migrator.revert(database) == 29);
  REQUIRE(**migrator.revert(database) == 28);
  REQUIRE(**migrator.revert(database) == 27);
  REQUIRE(**migrator.revert(database) == 26);
  REQUIRE(**migrator.revert(database) == 25);
  REQUIRE(**migrator.revert(database) == 24);
  REQUIRE(**migrator.revert(database) == 23);
  REQUIRE(**migrator.revert(database) == 22);
  REQUIRE(**migrator.revert(database) == 21);
  REQUIRE(**migrator.revert(database) == 20);
  REQUIRE(**migrator.revert(database) == 19);

  auto reverted_checkpoint_authority = migrator.revert(database);
  REQUIRE(reverted_checkpoint_authority.has_value());
  REQUIRE(reverted_checkpoint_authority->has_value());
  CHECK(**reverted_checkpoint_authority == 18);

  auto reverted_admission_lineage = migrator.revert(database);
  REQUIRE(reverted_admission_lineage.has_value());
  REQUIRE(reverted_admission_lineage->has_value());
  CHECK(**reverted_admission_lineage == 17);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from pragma_table_info('workflow_runs') where name = 'control_intent'") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from sqlite_schema where name = 'run_control_outcomes'") == 1);

  auto reverted_generalized = migrator.revert(database);
  REQUIRE(reverted_generalized.has_value());
  REQUIRE(reverted_generalized->has_value());
  CHECK(**reverted_generalized == 16);

  auto reverted_model_selection = migrator.revert(database);
  REQUIRE(reverted_model_selection.has_value());
  REQUIRE(reverted_model_selection->has_value());
  CHECK(**reverted_model_selection == 15);

  auto reverted_workflow_context = migrator.revert(database);
  REQUIRE(reverted_workflow_context.has_value());
  REQUIRE(reverted_workflow_context->has_value());
  CHECK(**reverted_workflow_context == 14);

  auto reverted_authority = migrator.revert(database);
  REQUIRE(reverted_authority.has_value());
  REQUIRE(reverted_authority->has_value());
  CHECK(**reverted_authority == 13);

  auto reverted_retention = migrator.revert(database);
  REQUIRE(reverted_retention.has_value());
  REQUIRE(reverted_retention->has_value());
  CHECK(**reverted_retention == 12);

  auto reverted_workspace = migrator.revert(database);
  REQUIRE(reverted_workspace.has_value());
  REQUIRE(reverted_workspace->has_value());
  CHECK(**reverted_workspace == 11);

  auto reverted_interactions = migrator.revert(database);
  REQUIRE(reverted_interactions.has_value());
  REQUIRE(reverted_interactions->has_value());
  CHECK(**reverted_interactions == 10);

  auto reverted = migrator.revert(database);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  CHECK(**reverted == 9);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from pragma_table_info('workflow_runs') where name = 'control_intent'") == 0);
  CHECK(scalar(workspace.database_path(), "select count(*) from sqlite_schema where name = 'run_control_outcomes'") == 0);

  execute(workspace.database_path(), R"sql(
insert into workflow_definitions (
  id, name, version, source, source_sha256, lua_version, engine_version,
  capabilities_json, default_policy_json, origin, created_at
) values (
  '019a0000-0000-7000-8000-000000000001', 'legacy-control', 1, 'return true',
  'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '5.5', '1', '{}', '{}', 'builtin', 1
);
insert into workflow_runs (
  id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
  budget_snapshot_json, auto_resume, created_at, updated_at, completed_at
) values
  ('019a0000-0000-7000-8000-000000000010', '019a0000-0000-7000-8000-000000000001',
   '019a0000-0000-7000-8000-000000000010', 'paused', '{}', '{}', '{}', 1, 10, 11, null),
  ('019a0000-0000-7000-8000-000000000020', '019a0000-0000-7000-8000-000000000001',
   '019a0000-0000-7000-8000-000000000020', 'cancelled', '{}', '{}', '{}', 1, 20, 21, 22),
  ('019a0000-0000-7000-8000-000000000050', '019a0000-0000-7000-8000-000000000001',
   '019a0000-0000-7000-8000-000000000050', 'completed', '{}', '{}', '{}', 1, 50, 51, 52);
insert into activities (
  id, run_id, command_key, activity_type, effect_class,
  reconciliation_policy_json, late_result_policy_json, status, input_json,
  input_sha256, result_json, retry_policy_json, created_at, completed_at
) values
  ('019a0000-0000-7000-8000-000000000030', '019a0000-0000-7000-8000-000000000010',
   'paused-activity', 'legacy.activity', 'pure', '{}', '{}', 'pending', '{}',
   'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb', null, '{}', 30, null),
  ('019a0000-0000-7000-8000-000000000040', '019a0000-0000-7000-8000-000000000020',
   'cancelled-activity', 'legacy.activity', 'pure', '{}', '{}', 'cancelled', '{}',
   'cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc', null, '{}', 40, null),
  ('019a0000-0000-7000-8000-000000000060', '019a0000-0000-7000-8000-000000000050',
   'completed-activity', 'legacy.activity', 'pure', '{}', '{}', 'completed', '{}',
   'dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd', '{}', '{}', 60, 61);
)sql");
  REQUIRE(migrator.run(database).value() == 24U);
  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrator.revert(database) == 32);
  REQUIRE(**migrator.revert(database) == 31);
  REQUIRE(**migrator.revert(database) == 30);
  REQUIRE(**migrator.revert(database) == 29);
  REQUIRE(**migrator.revert(database) == 28);
  REQUIRE(**migrator.revert(database) == 27);
  REQUIRE(**migrator.revert(database) == 26);
  REQUIRE(**migrator.revert(database) == 25);
  REQUIRE(**migrator.revert(database) == 24);
  REQUIRE(**migrator.revert(database) == 23);
  REQUIRE(**migrator.revert(database) == 22);
  REQUIRE(**migrator.revert(database) == 21);
  REQUIRE(**migrator.revert(database) == 20);
  REQUIRE(**migrator.revert(database) == 19);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from workflow_runs where status = 'paused' and control_intent = 'pause' "
               "and control_generation = 1 and control_origin_run_id = id and control_requested_at = updated_at") == 1);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from workflow_runs where status = 'cancelled' and control_intent = 'cancel' "
               "and control_generation = 1 and cancellation_generation = 1 and control_origin_run_id = id "
               "and control_requested_at = completed_at") == 1);
  CHECK(scalar(workspace.database_path(), "select cancellation_generation from activities where id = "
                                          "'019a0000-0000-7000-8000-000000000030'") == 0);
  CHECK(scalar(workspace.database_path(), "select cancellation_generation from activities where id = "
                                          "'019a0000-0000-7000-8000-000000000040'") == 1);
  CHECK(scalar(workspace.database_path(), "select cancellation_generation from activities where id = "
                                          "'019a0000-0000-7000-8000-000000000060'") == 0);
  execute_fails(workspace.database_path(), "update activities set cancellation_generation = 1 where id = "
                                           "'019a0000-0000-7000-8000-000000000060'");
  execute_fails(workspace.database_path(), "update workflow_runs set control_intent = null where id = "
                                           "'019a0000-0000-7000-8000-000000000010'");
  execute_fails(workspace.database_path(), "update workflow_runs set control_origin_run_id = null where id = "
                                           "'019a0000-0000-7000-8000-000000000010'");
  execute_fails(workspace.database_path(), "update workflow_runs set control_intent = 'pause' where id = "
                                           "'019a0000-0000-7000-8000-000000000020'");
  execute_fails(workspace.database_path(), "update workflow_runs set cancellation_generation = -1 where id = "
                                           "'019a0000-0000-7000-8000-000000000020'");
  execute_fails(workspace.database_path(), "update activities set cancellation_generation = -1 where id = "
                                           "'019a0000-0000-7000-8000-000000000040'");

  auto second_checkpoint_authority_revert = migrator.revert(database);
  REQUIRE(second_checkpoint_authority_revert.has_value());
  REQUIRE(second_checkpoint_authority_revert->has_value());
  CHECK(**second_checkpoint_authority_revert == 18);
  auto second_admission_lineage_revert = migrator.revert(database);
  REQUIRE(second_admission_lineage_revert.has_value());
  REQUIRE(second_admission_lineage_revert->has_value());
  CHECK(**second_admission_lineage_revert == 17);

  auto second_generalized_revert = migrator.revert(database);
  REQUIRE(second_generalized_revert.has_value());
  REQUIRE(second_generalized_revert->has_value());
  CHECK(**second_generalized_revert == 16);

  auto second_model_selection_revert = migrator.revert(database);
  REQUIRE(second_model_selection_revert.has_value());
  REQUIRE(second_model_selection_revert->has_value());
  CHECK(**second_model_selection_revert == 15);

  auto second_workflow_context_revert = migrator.revert(database);
  REQUIRE(second_workflow_context_revert.has_value());
  REQUIRE(second_workflow_context_revert->has_value());
  CHECK(**second_workflow_context_revert == 14);

  auto second_authority_revert = migrator.revert(database);
  REQUIRE(second_authority_revert.has_value());
  REQUIRE(second_authority_revert->has_value());
  CHECK(**second_authority_revert == 13);

  auto second_retention_revert = migrator.revert(database);
  REQUIRE(second_retention_revert.has_value());
  REQUIRE(second_retention_revert->has_value());
  CHECK(**second_retention_revert == 12);

  auto second_workspace_revert = migrator.revert(database);
  REQUIRE(second_workspace_revert.has_value());
  REQUIRE(second_workspace_revert->has_value());
  CHECK(**second_workspace_revert == 11);

  auto second_interaction_revert = migrator.revert(database);
  REQUIRE(second_interaction_revert.has_value());
  REQUIRE(second_interaction_revert->has_value());
  CHECK(**second_interaction_revert == 10);

  auto second_revert = migrator.revert(database);
  REQUIRE(second_revert.has_value());
  REQUIRE(second_revert->has_value());
  CHECK(**second_revert == 9);
  REQUIRE(migrator.run(database).value() == 24U);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from workflow_runs where control_generation = 1 and control_origin_run_id = id") == 2);
  CHECK(scalar(workspace.database_path(), "select cancellation_generation from activities where id = "
                                          "'019a0000-0000-7000-8000-000000000040'") == 1);
}

TEST_CASE("run control event fault rolls back ledger intent projection and recovers after restart",
          "[store][control][transaction][fault][recovery]") {
  control_workspace workspace("fault-recovery");
  auto              database = open_database(workspace.database_path());
  REQUIRE(migrations().run(database).has_value());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(
      workflows.create_run(new_run("019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011")).has_value());
  link_console(workspace.database_path(), "019a0000-0000-7000-8000-000000000010");
  execute(workspace.database_path(), R"sql(
create trigger fault_pause_event before insert on workflow_events
when new.event_type = 'workflow.pause_requested'
begin
  select raise(abort, 'fault pause event');
end
)sql");
  const auto pause_request =
      request(centurion::store::run_control_operation::pause, 1, "019a0000-0000-7000-8000-0000000000e0", '9', 40);
  centurion::store::run_control_repository controls(database);
  auto                                     failed = controls.control(pause_request);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == centurion::store::error_code::conflict);
  auto unchanged = workflows.run("019a0000-0000-7000-8000-000000000010");
  REQUIRE(unchanged.has_value());
  REQUIRE(unchanged->has_value());
  CHECK((**unchanged).control_intent_ == std::nullopt);
  CHECK((**unchanged).control_generation_ == 0U);
  CHECK((**unchanged).last_event_sequence_ == 1U);
  CHECK(scalar(workspace.database_path(),
               "select count(*) from rpc_requests where request_id = '019a0000-0000-7000-8000-0000000000e0'") == 0);
  CHECK(scalar(workspace.database_path(), "select count(*) from run_control_outcomes") == 0);
  execute(workspace.database_path(), "drop trigger fault_pause_event");
  REQUIRE(database.close().has_value());

  auto                                     reopened = open_database(workspace.database_path());
  centurion::store::run_control_repository restarted(reopened);
  auto                                     recovered = restarted.control(pause_request);
  REQUIRE(recovered.has_value());
  CHECK(recovered->intent_ == centurion::store::run_control_intent::pause);
  CHECK_FALSE(recovered->replayed_);
  auto replayed = restarted.control(pause_request);
  REQUIRE(replayed.has_value());
  CHECK(replayed->replayed_);
  CHECK(replayed->run_.last_event_sequence_ == 2U);
  CHECK(scalar(workspace.database_path(), "select count(*) from run_control_outcomes") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_events where event_type = 'workflow.pause_requested'") ==
        1);
}

TEST_CASE("run control propagates, quiesces, resumes, replays, and cancels in durable order", "[store][control][transaction]") {
  using enum centurion::store::run_control_operation;
  control_workspace workspace("lifecycle");
  auto              database = open_database(workspace.database_path());
  REQUIRE(migrations().run(database).has_value());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(
      workflows.create_run(new_run("019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011")).has_value());
  REQUIRE(workflows
              .create_run(new_run("019a0000-0000-7000-8000-000000000020", "019a0000-0000-7000-8000-000000000021",
                                  "019a0000-0000-7000-8000-000000000010"))
              .has_value());
  link_console(workspace.database_path(), "019a0000-0000-7000-8000-000000000010");
  centurion::store::run_control_repository controls(database);

  auto pause_request = request(pause, 1, "019a0000-0000-7000-8000-0000000000a0", 'b', 10);
  auto paused        = controls.control(pause_request);
  INFO((paused ? std::string_view{} : paused.error().message()));
  REQUIRE(paused.has_value());
  CHECK(paused->intent_ == centurion::store::run_control_intent::pause);
  CHECK_FALSE(paused->quiesced_);

  auto controlled = controls.controlled_runs();
  REQUIRE(controlled.has_value());
  REQUIRE(controlled->size() == 2U);
  CHECK((*controlled)[0].depth_ == 0U);
  CHECK((*controlled)[1].depth_ == 1U);
  std::unordered_set<std::string> evaluator_drained;
  for (const auto& entry : *controlled)
    evaluator_drained.insert(entry.run_.id_);

  auto missing_proof = controls.quiesce({.run_id_                    = pause_request.run_id_,
                                         .correlation_id_            = pause_request.correlation_id_,
                                         .quiesced_at_               = at(11),
                                         .evaluator_drained_run_ids_ = {},
                                         .event_factory_             = factory()});
  REQUIRE(missing_proof.has_value());
  CHECK(*missing_proof == 0U);

  auto quiesced = controls.quiesce({.run_id_                    = pause_request.run_id_,
                                    .correlation_id_            = pause_request.correlation_id_,
                                    .quiesced_at_               = at(11),
                                    .evaluator_drained_run_ids_ = std::move(evaluator_drained),
                                    .event_factory_             = factory()});
  INFO((quiesced ? std::string_view{} : quiesced.error().message()));
  REQUIRE(quiesced.has_value());
  CHECK(*quiesced == 2U);

  auto replay = controls.control(pause_request);
  REQUIRE(replay.has_value());
  CHECK(replay->replayed_);
  check_same_run(replay->run_, paused->run_);

  auto conflicting                         = pause_request;
  conflicting.rpc_request_.request_sha256_ = std::string(64, 'c');
  auto conflict                            = controls.control(conflicting);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::store::error_code::conflict);

  auto resumed = controls.control(request(resume, 3, "019a0000-0000-7000-8000-0000000000a1", 'd', 12));
  INFO((resumed ? std::string_view{} : resumed.error().message()));
  REQUIRE(resumed.has_value());
  CHECK(resumed->run_.status_ == centurion::store::run_status::runnable);
  CHECK_FALSE(resumed->intent_.has_value());

  auto cancelled = controls.control(request(cancel, 4, "019a0000-0000-7000-8000-0000000000a2", 'e', 13));
  INFO((cancelled ? std::string_view{} : cancelled.error().message()));
  REQUIRE(cancelled.has_value());
  CHECK(cancelled->run_.status_ == centurion::store::run_status::cancelled);
  CHECK(cancelled->cancellation_generation_ == 1U);
  auto root_events = workflows.events(cancelled->run_.id_, 4);
  REQUIRE(root_events.has_value());
  REQUIRE(root_events->size() == 2U);
  CHECK((*root_events)[0].event_type_ == "workflow.cancel_requested");
  CHECK((*root_events)[1].event_type_ == "workflow.cancelled");
  auto child = workflows.run("019a0000-0000-7000-8000-000000000020");
  REQUIRE(child.has_value());
  REQUIRE(child->has_value());
  CHECK((**child).status_ == centurion::store::run_status::cancelled);

  auto late_replay = controls.control(pause_request);
  REQUIRE(late_replay.has_value());
  CHECK(late_replay->replayed_);
  CHECK(late_replay->intent_ == paused->intent_);
  CHECK(late_replay->control_generation_ == paused->control_generation_);
  CHECK(late_replay->cancellation_generation_ == paused->cancellation_generation_);
  CHECK(late_replay->achieved_state_ == paused->achieved_state_);
  CHECK(late_replay->quiesced_ == paused->quiesced_);
  check_same_run(late_replay->run_, paused->run_);

  database.close();
  auto reopened = centurion::store::database::open({.path_ = workspace.database_path(), .create_ = false});
  REQUIRE(reopened.has_value());
  centurion::store::run_control_repository recovered(*reopened);
  auto                                     recovery = recovered.controlled_runs();
  REQUIRE(recovery.has_value());
  CHECK(recovery->size() == 2U);
}

TEST_CASE("run cancellation fences a leased activity and rejects its late result", "[store][control][activity][fence]") {
  control_workspace workspace("activity-fence");
  auto              database = open_database(workspace.database_path());
  REQUIRE(migrations().run(database).has_value());
  centurion::store::workflow_repository workflows(database);
  centurion::store::activity_repository activities(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(
      workflows.create_run(new_run("019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011")).has_value());
  REQUIRE(workflows
              .transition_run(transition("019a0000-0000-7000-8000-000000000010", centurion::store::run_status::pending, 1,
                                         centurion::store::run_status::runnable, "019a0000-0000-7000-8000-000000000012", 2))
              .has_value());
  auto running =
      workflows.transition_run(transition("019a0000-0000-7000-8000-000000000010", centurion::store::run_status::runnable, 2,
                                          centurion::store::run_status::running, "019a0000-0000-7000-8000-000000000013", 3));
  REQUIRE(running.has_value());
  auto scheduled = activities.schedule({.id_                         = "019a0000-0000-7000-8000-000000000030",
                                        .run_id_                     = running->id_,
                                        .command_key_                = "leased-effect",
                                        .activity_type_              = "fake.activity",
                                        .effect_                     = centurion::store::activity_effect::idempotent,
                                        .idempotency_key_            = "effect-key",
                                        .reconciliation_policy_json_ = "{}",
                                        .late_result_policy_json_    = R"json({"accept":true})json",
                                        .input_json_                 = "{}",
                                        .input_sha256_               = std::string(64, 'f'),
                                        .retry_policy_json_          = R"json({"max_attempts":1})json",
                                        .timeout_at_                 = std::nullopt,
                                        .expected_run_status_        = centurion::store::run_status::running,
                                        .expected_run_sequence_      = 3,
                                        .event_id_                   = "019a0000-0000-7000-8000-000000000031",
                                        .correlation_id_             = "019a0000-0000-7000-8000-000000000090",
                                        .event_payload_json_         = "{}",
                                        .created_at_                 = at(4)});
  REQUIRE(scheduled.has_value());
  auto claim = activities.claim_next({.worker_id_        = "worker-one",
                                      .attempt_id_       = "019a0000-0000-7000-8000-000000000032",
                                      .now_              = at(5),
                                      .lease_expires_at_ = at(100)});
  REQUIRE(claim.has_value());
  REQUIRE(claim->has_value());
  execute(workspace.database_path(), R"sql(
insert into durable_timers (id, activity_id, timer_type, fire_at, status, created_at)
values ('019a0000-0000-7000-8000-000000000034',
        '019a0000-0000-7000-8000-000000000030', 'activity_retry', 1000, 'pending', 5);
)sql");
  link_console(workspace.database_path(), running->id_);
  centurion::store::run_control_repository                        controls(database);
  std::vector<std::pair<std::string, std::optional<std::string>>> emitted;
  auto                                                            cancel_request =
      request(centurion::store::run_control_operation::cancel, 4, "019a0000-0000-7000-8000-0000000000b0", 'f', 6);
  cancel_request.event_factory_ =
      [&emitted](std::string_view, std::string_view event_type, std::optional<std::string_view> related_id, std::uint64_t,
                 std::uint64_t) -> std::expected<centurion::store::run_control_event_values, centurion::store::error> {
    static std::atomic<std::uint64_t> counter{0x500};
    emitted.emplace_back(std::string(event_type), related_id ? std::optional<std::string>{*related_id} : std::nullopt);
    return centurion::store::run_control_event_values{
        .id_           = std::format("019a0000-0000-7000-8000-{:012x}", counter.fetch_add(1)),
        .payload_json_ = related_id ? std::format(R"json({{"timer_id":"{}"}})json", *related_id) : "{}"};
  };
  auto cancelled = controls.control(cancel_request);
  INFO((cancelled ? std::string_view{} : cancelled.error().message()));
  REQUIRE(cancelled.has_value());
  auto events = workflows.events(running->id_, 4);
  REQUIRE(events.has_value());
  REQUIRE(events->size() == 4U);
  CHECK((*events)[0].event_type_ == "workflow.cancel_requested");
  CHECK((*events)[1].event_type_ == "activity.cancelled");
  CHECK((*events)[2].event_type_ == "timer.cancelled");
  CHECK((*events)[2].activity_id_ == "019a0000-0000-7000-8000-000000000030");
  CHECK((*events)[3].event_type_ == "workflow.cancelled");
  REQUIRE(emitted.size() == 4U);
  CHECK(emitted[1].second == "019a0000-0000-7000-8000-000000000030");
  CHECK(emitted[2].second == "019a0000-0000-7000-8000-000000000034");

  const auto& leased = **claim;
  auto        late   = activities.complete({.activity_id_        = leased.activity_.id_,
                                            .attempt_id_         = leased.attempt_.id_,
                                            .worker_id_          = leased.attempt_.worker_id_,
                                            .lease_generation_   = leased.activity_.lease_generation_,
                                            .result_json_        = "{}",
                                            .event_id_           = "019a0000-0000-7000-8000-000000000033",
                                            .correlation_id_     = "019a0000-0000-7000-8000-000000000090",
                                            .event_payload_json_ = "{}",
                                            .completed_at_       = at(7)});
  REQUIRE_FALSE(late.has_value());
  CHECK(late.error().code() == centurion::store::error_code::conflict);
}

TEST_CASE("achieved control state requires the directly requested lineage", "[store][control][lineage]") {
  using enum centurion::store::run_control_operation;
  control_workspace workspace("lineage");
  auto              database = open_database(workspace.database_path());
  REQUIRE(migrations().run(database).has_value());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(
      workflows.create_run(new_run("019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011")).has_value());
  REQUIRE(workflows
              .create_run(new_run("019a0000-0000-7000-8000-000000000020", "019a0000-0000-7000-8000-000000000021",
                                  "019a0000-0000-7000-8000-000000000010"))
              .has_value());
  link_console(workspace.database_path(), "019a0000-0000-7000-8000-000000000010");
  link_console(workspace.database_path(), "019a0000-0000-7000-8000-000000000020");
  centurion::store::run_control_repository controls(database);

  auto paused = controls.control(request(pause, 1, "019a0000-0000-7000-8000-0000000000d0", '3', 30));
  REQUIRE(paused.has_value());
  auto quiesced = controls.quiesce(
      {.run_id_                    = paused->run_.id_,
       .correlation_id_            = paused->run_.id_,
       .quiesced_at_               = at(31),
       .evaluator_drained_run_ids_ = {"019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000020"},
       .event_factory_             = factory()});
  REQUIRE(quiesced.has_value());
  REQUIRE(*quiesced == 2U);

  auto direct_child_pause                 = request(pause, 3, "019a0000-0000-7000-8000-0000000000d1", '4', 32);
  direct_child_pause.run_id_              = "019a0000-0000-7000-8000-000000000020";
  direct_child_pause.rpc_request_.method_ = "PauseRun";
  auto child_pause                        = controls.control(direct_child_pause);
  REQUIRE_FALSE(child_pause.has_value());
  CHECK(child_pause.error().code() == centurion::store::error_code::invalid_state);

  auto resumed = controls.control(request(resume, 3, "019a0000-0000-7000-8000-0000000000d2", '5', 33));
  REQUIRE(resumed.has_value());
  auto direct_child_resume                 = request(resume, 4, "019a0000-0000-7000-8000-0000000000d3", '6', 34);
  direct_child_resume.run_id_              = "019a0000-0000-7000-8000-000000000020";
  direct_child_resume.rpc_request_.method_ = "ResumeRun";
  auto child_resume                        = controls.control(direct_child_resume);
  REQUIRE_FALSE(child_resume.has_value());
  CHECK(child_resume.error().code() == centurion::store::error_code::invalid_state);

  auto cancelled = controls.control(request(cancel, 4, "019a0000-0000-7000-8000-0000000000d4", '7', 35));
  REQUIRE(cancelled.has_value());
  auto direct_child_cancel                 = request(cancel, 6, "019a0000-0000-7000-8000-0000000000d5", '8', 36);
  direct_child_cancel.run_id_              = "019a0000-0000-7000-8000-000000000020";
  direct_child_cancel.rpc_request_.method_ = "CancelRun";
  auto child_cancel                        = controls.control(direct_child_cancel);
  REQUIRE_FALSE(child_cancel.has_value());
  CHECK(child_cancel.error().code() == centurion::store::error_code::invalid_state);
}

TEST_CASE("concurrent control writers serialize on the event cursor", "[store][control][concurrency]") {
  control_workspace workspace("concurrent");
  auto              first_database = open_database(workspace.database_path());
  REQUIRE(migrations().run(first_database).has_value());
  centurion::store::workflow_repository workflows(first_database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(
      workflows.create_run(new_run("019a0000-0000-7000-8000-000000000010", "019a0000-0000-7000-8000-000000000011")).has_value());
  link_console(workspace.database_path(), "019a0000-0000-7000-8000-000000000010");
  auto second_database = centurion::store::database::open({.path_ = workspace.database_path(), .create_ = false});
  REQUIRE(second_database.has_value());
  centurion::store::run_control_repository first(first_database);
  centurion::store::run_control_repository second(*second_database);
  std::barrier                             start(3);
  std::atomic<std::size_t>                 successes{};
  std::atomic<std::size_t>                 conflicts{};
  const auto run = [&](centurion::store::run_control_repository& repository, std::string id, char hash) {
    start.arrive_and_wait();
    auto result = repository.control(request(centurion::store::run_control_operation::pause, 1, std::move(id), hash, 20));
    if (result)
      successes.fetch_add(1);
    else if (result.error().code() == centurion::store::error_code::conflict)
      conflicts.fetch_add(1);
  };
  std::jthread first_writer(run, std::ref(first), "019a0000-0000-7000-8000-0000000000c0", '1');
  std::jthread second_writer(run, std::ref(second), "019a0000-0000-7000-8000-0000000000c1", '2');
  start.arrive_and_wait();
  first_writer.join();
  second_writer.join();
  CHECK(successes.load() == 1U);
  CHECK(conflicts.load() == 1U);
  auto events = workflows.events("019a0000-0000-7000-8000-000000000010");
  REQUIRE(events.has_value());
  CHECK(events->size() == 2U);
}
