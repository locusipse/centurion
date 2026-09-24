/**
 * @file
 * @brief Verifies durable activity contract rows and the migration-0024 legacy-compatibility contract.
 *
 * The suite covers idempotent recording of a frozen contract tuple, immutability of a recorded contract,
 * the pinned-contract claim filter, missing-contract inspection without dispatch, and a populated
 * up/down/up migration roundtrip over legacy builtin activity history.
 */
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

class contract_workspace {
  std::filesystem::path _path;

public:
  explicit contract_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() / std::format("centurion-activity-contract-{}-{}", name,
                                                                   std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~contract_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  contract_workspace(const contract_workspace&)                    = delete;
  auto operator=(const contract_workspace&) -> contract_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto contract_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'790'000'000'000 + offset));
}

auto contract_uuid(std::uint64_t value) -> std::string {
  return std::format("019d0000-0000-7000-8000-{:012x}", value);
}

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

auto scalar_text(const std::filesystem::path& path, std::string_view sql) -> std::string {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query{};
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(query, 0));
  std::string value(text == nullptr ? "" : text);
  sqlite3_finalize(query);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return value;
}

auto shipping_contract(std::string digest = std::string(64, 'a')) -> centurion::store::activity_contract_identity {
  return centurion::store::activity_contract_identity{
      .namespace_                  = "acme",
      .name_                       = "ship",
      .version_                    = 2,
      .qualified_name_             = "acme.ship@2",
      .input_schema_digest_        = std::move(digest),
      .result_schema_digest_       = std::string(64, 'b'),
      .result_nullable_            = false,
      .effect_                     = centurion::store::activity_effect::idempotent,
      .required_capabilities_json_ = R"json(["network.outbound"])json",
      .max_concurrent_attempts_    = 2,
  };
}

auto prepare_running_workflow(centurion::store::workflow_repository& workflows, const std::string& run_id,
                              std::uint64_t event_base, bool insert_definition) -> centurion::store::workflow_run {
  if (insert_definition) {
    REQUIRE(workflows
                .insert_definition(centurion::store::workflow_definition{
                    .id_                    = contract_uuid(1),
                    .name_                  = "activity-contract-tests",
                    .version_               = 1,
                    .source_                = "return activity.run()\n",
                    .source_sha256_         = std::string(64, 'c'),
                    .lua_version_           = "5.5",
                    .engine_version_        = "1",
                    .capabilities_json_     = "{}",
                    .default_policy_json_   = "{}",
                    .origin_                = centurion::store::workflow_origin::builtin,
                    .created_by_session_id_ = std::nullopt,
                    .created_at_            = contract_time(),
                })
                .has_value());
  }
  auto created = workflows.create_run(centurion::store::new_workflow_run{
      .id_                    = run_id,
      .definition_id_         = contract_uuid(1),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = contract_uuid(event_base),
      .correlation_id_        = run_id,
      .started_payload_json_  = "{}",
      .created_at_            = contract_time(1),
  });
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
  auto runnable = workflows.transition_run(centurion::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::store::run_status::pending,
      .expected_sequence_  = 1,
      .target_status_      = centurion::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = contract_uuid(event_base + 1),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run_id,
      .payload_json_       = "{}",
      .created_at_         = contract_time(2),
  });
  REQUIRE(runnable.has_value());
  auto running = workflows.transition_run(centurion::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = contract_uuid(event_base + 2),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run_id,
      .payload_json_       = "{}",
      .created_at_         = contract_time(3),
  });
  INFO((running.has_value() ? std::string_view{} : running.error().message()));
  REQUIRE(running.has_value());
  return std::move(*running);
}

auto schedule_pinned(centurion::store::activity_repository& activities, const centurion::store::workflow_run& run,
                     std::uint64_t activity_id, std::string activity_type, centurion::store::activity_effect effect,
                     std::optional<std::string> contract_id, std::uint64_t event_id)
    -> std::expected<centurion::store::activity, centurion::store::error> {
  return activities.schedule(centurion::store::schedule_activity_request{
      .id_                         = contract_uuid(activity_id),
      .run_id_                     = run.id_,
      .command_key_                = std::format("command-{:x}", activity_id),
      .activity_type_              = std::move(activity_type),
      .effect_                     = effect,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = R"json({"value":1})json",
      .input_sha256_               = std::string(64, 'd'),
      .retry_policy_json_          = R"json({"max_attempts":1})json",
      .timeout_at_                 = std::nullopt,
      .expected_run_status_        = centurion::store::run_status::running,
      .expected_run_sequence_      = run.last_event_sequence_,
      .event_id_                   = contract_uuid(event_id),
      .correlation_id_             = run.id_,
      .event_payload_json_         = R"json({"schema_version":1})json",
      .created_at_                 = contract_time(4),
      .contract_id_                = std::move(contract_id),
  });
}

} // namespace

TEST_CASE("recording a contract is idempotent on its whole frozen tuple", "[store][contract][SCN-2656]") {
  contract_workspace workspace("record");
  auto               connection = open_database(workspace.database_path());
  auto               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::store::activity_repository activities(connection);

  auto first = activities.record_contract(centurion::store::record_activity_contract_request{
      .id_ = contract_uuid(0x10), .identity_ = shipping_contract(), .recorded_at_ = contract_time()});
  INFO((first.has_value() ? std::string_view{} : first.error().message()));
  REQUIRE(first.has_value());

  // A second host recording the same frozen tuple recovers the original row instead of minting a
  // second identity for the same contract.
  auto again = activities.record_contract(centurion::store::record_activity_contract_request{
      .id_ = contract_uuid(0x11), .identity_ = shipping_contract(), .recorded_at_ = contract_time(500)});
  REQUIRE(again.has_value());
  CHECK(again->id_ == first->id_);
  CHECK(again->recorded_at_ == first->recorded_at_);
  CHECK(again->identity_ == shipping_contract());

  // Any changed field is a different contract, not a redefinition of the recorded one.
  auto redefined = activities.record_contract(centurion::store::record_activity_contract_request{
      .id_ = contract_uuid(0x12), .identity_ = shipping_contract(std::string(64, 'f')), .recorded_at_ = contract_time(600)});
  REQUIRE(redefined.has_value());
  CHECK(redefined->id_ != first->id_);
  auto original = activities.find_contract(first->id_);
  REQUIRE(original.has_value());
  REQUIRE(original->has_value());
  CHECK((**original).identity_ == shipping_contract());
  CHECK(scalar(workspace.database_path(), "select count(*) from activity_contracts") == 2);
}

TEST_CASE("a recorded contract cannot be rewritten in place", "[store][contract][SCN-2656]") {
  contract_workspace workspace("immutable");
  auto               connection = open_database(workspace.database_path());
  auto               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::store::activity_repository activities(connection);
  auto                                  recorded = activities.record_contract(centurion::store::record_activity_contract_request{
      .id_ = contract_uuid(0x10), .identity_ = shipping_contract(), .recorded_at_ = contract_time()});
  REQUIRE(recorded.has_value());

  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(workspace.database_path().c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code =
      sqlite3_exec(raw, "update activity_contracts set input_schema_digest = replace(input_schema_digest, 'a', 'e')", nullptr,
                   nullptr, &message);
  const std::string reported(message == nullptr ? "" : message);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
  CHECK(code != SQLITE_OK);
  CHECK(reported == "activity contracts are immutable");
}

TEST_CASE("a pinned activity must agree with its recorded contract's type and effect", "[store][contract][SCN-2657]") {
  contract_workspace workspace("consistency");
  auto               connection = open_database(workspace.database_path());
  auto               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::store::workflow_repository workflows(connection);
  centurion::store::activity_repository activities(connection);
  auto                                  run      = prepare_running_workflow(workflows, contract_uuid(0x20), 0x30, true);
  auto                                  recorded = activities.record_contract(centurion::store::record_activity_contract_request{
      .id_ = contract_uuid(0x10), .identity_ = shipping_contract(), .recorded_at_ = contract_time()});
  REQUIRE(recorded.has_value());

  auto wrong_type =
      schedule_pinned(activities, run, 0x40, "acme.ship@1", centurion::store::activity_effect::idempotent, recorded->id_, 0x50);
  CHECK_FALSE(wrong_type.has_value());
  auto wrong_effect =
      schedule_pinned(activities, run, 0x41, "acme.ship@2", centurion::store::activity_effect::pure, recorded->id_, 0x51);
  CHECK_FALSE(wrong_effect.has_value());
  auto agreed =
      schedule_pinned(activities, run, 0x42, "acme.ship@2", centurion::store::activity_effect::idempotent, recorded->id_, 0x52);
  INFO((agreed.has_value() ? std::string_view{} : agreed.error().message()));
  REQUIRE(agreed.has_value());
  CHECK(agreed->contract_id_ == recorded->id_);
}

TEST_CASE("populated legacy activity history survives a migration 0024 up, down, and up roundtrip",
          "[store][migration][contract][populated][SCN-2658]") {
  contract_workspace workspace("populated-roundtrip");
  auto               connection = open_database(workspace.database_path());
  auto               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  const auto latest = scalar(workspace.database_path(), "select max(version) from _sqlx_migrations");

  {
    centurion::store::workflow_repository workflows(connection);
    centurion::store::activity_repository activities(connection);
    auto                                  run = prepare_running_workflow(workflows, contract_uuid(0x20), 0x30, true);
    auto legacy = schedule_pinned(activities, run, 0x40, "builtin.legacy.activity", centurion::store::activity_effect::pure,
                                  std::nullopt, 0x50);
    INFO((legacy.has_value() ? std::string_view{} : legacy.error().message()));
    REQUIRE(legacy.has_value());
    auto claimed = activities.claim_next(centurion::store::claim_activity_request{
        .worker_id_        = "legacy-worker",
        .attempt_id_       = contract_uuid(0x60),
        .now_              = contract_time(10),
        .lease_expires_at_ = contract_time(10'000),
    });
    INFO((claimed.has_value() ? std::string_view{} : claimed.error().message()));
    REQUIRE(claimed.has_value());
    REQUIRE(claimed->has_value());
    auto completed = activities.complete(centurion::store::complete_activity_request{
        .activity_id_        = (**claimed).activity_.id_,
        .attempt_id_         = (**claimed).attempt_.id_,
        .worker_id_          = "legacy-worker",
        .lease_generation_   = (**claimed).activity_.lease_generation_,
        .result_json_        = R"json({"legacy":true})json",
        .evidence_json_      = "0",
        .event_id_           = contract_uuid(0x61),
        .correlation_id_     = run.id_,
        .event_payload_json_ = R"json({"schema_version":1})json",
        .completed_at_       = contract_time(20),
    });
    INFO((completed.has_value() ? std::string_view{} : completed.error().message()));
    REQUIRE(completed.has_value());
  }

  const auto activities_before = scalar(workspace.database_path(), "select count(*) from activities");
  const auto attempts_before   = scalar(workspace.database_path(), "select count(*) from activity_attempts");
  const auto events_before     = scalar(workspace.database_path(), "select count(*) from workflow_events");
  const auto result_before     = scalar_text(workspace.database_path(), "select result_json from activities");
  CHECK(scalar(workspace.database_path(), "select count(*) from activities where contract_id is null") == activities_before);

  // Migrations 0029, 0028, 0027, 0026 and 0025 sit above 0024 and this database installed no
  // bundle, withdrew no version, published no effect record, and ran no command, so all five step
  // down cleanly and leave 0024 as the migration under test. Steps are prepended rather than
  // renumbered: renumbering would leave the ladder one short of 0024.
  const auto reverted_observations = migrations.revert(connection);
  REQUIRE(reverted_observations.has_value());
  REQUIRE(reverted_observations->has_value());
  CHECK(**reverted_observations == latest);

  const auto reverted_policy_table = migrations.revert(connection);
  REQUIRE(reverted_policy_table.has_value());
  REQUIRE(reverted_policy_table->has_value());
  CHECK(**reverted_policy_table == latest - 1);

  const auto reverted_network_column = migrations.revert(connection);
  REQUIRE(reverted_network_column.has_value());
  REQUIRE(reverted_network_column->has_value());
  CHECK(**reverted_network_column == latest - 2);

  const auto reverted_command_ledger = migrations.revert(connection);
  INFO((reverted_command_ledger.has_value() ? std::string_view{} : reverted_command_ledger.error().message()));
  REQUIRE(reverted_command_ledger.has_value());
  REQUIRE(reverted_command_ledger->has_value());
  CHECK(**reverted_command_ledger == latest - 3);

  const auto reverted_bundle_lifecycle = migrations.revert(connection);
  INFO((reverted_bundle_lifecycle.has_value() ? std::string_view{} : reverted_bundle_lifecycle.error().message()));
  REQUIRE(reverted_bundle_lifecycle.has_value());
  REQUIRE(reverted_bundle_lifecycle->has_value());
  CHECK(**reverted_bundle_lifecycle == latest - 4);

  const auto reverted_bundle_authorization = migrations.revert(connection);
  INFO((reverted_bundle_authorization.has_value() ? std::string_view{} : reverted_bundle_authorization.error().message()));
  REQUIRE(reverted_bundle_authorization.has_value());
  REQUIRE(reverted_bundle_authorization->has_value());
  CHECK(**reverted_bundle_authorization == latest - 5);

  const auto reverted_workflow_bundles = migrations.revert(connection);
  INFO((reverted_workflow_bundles.has_value() ? std::string_view{} : reverted_workflow_bundles.error().message()));
  REQUIRE(reverted_workflow_bundles.has_value());
  REQUIRE(reverted_workflow_bundles->has_value());
  CHECK(**reverted_workflow_bundles == latest - 6);

  const auto reverted_effect_records = migrations.revert(connection);
  INFO((reverted_effect_records.has_value() ? std::string_view{} : reverted_effect_records.error().message()));
  REQUIRE(reverted_effect_records.has_value());
  REQUIRE(reverted_effect_records->has_value());
  CHECK(**reverted_effect_records == latest - 7);

  const auto reverted = migrations.revert(connection);
  INFO((reverted.has_value() ? std::string_view{} : reverted.error().message()));
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  CHECK(**reverted == latest - 8);
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_table_info('activities') where name = 'contract_id'") ==
        0);
  CHECK(scalar(workspace.database_path(), "select count(*) from sqlite_master where name = 'activity_contracts'") == 0);
  CHECK(scalar(workspace.database_path(), "select count(*) from activities") == activities_before);
  CHECK(scalar(workspace.database_path(), "select count(*) from activity_attempts") == attempts_before);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_events") == events_before);
  CHECK(scalar_text(workspace.database_path(), "select result_json from activities") == result_before);
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_foreign_key_check") == 0);

  const auto reapplied = migrations.run(connection);
  INFO((reapplied.has_value() ? std::string_view{} : reapplied.error().message()));
  REQUIRE(reapplied.has_value());
  CHECK(*reapplied == 9U);
  CHECK(scalar(workspace.database_path(), "select count(*) from activities") == activities_before);
  CHECK(scalar(workspace.database_path(), "select count(*) from activities where contract_id is null") == activities_before);
  CHECK(scalar_text(workspace.database_path(), "select result_json from activities") == result_before);
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_foreign_key_check") == 0);

  // Legacy history keeps its own meaning: the reapplied schema does not retrofit a contract onto it,
  // and it is still claimable by a host that resolves no contracts at all.
  centurion::store::workflow_repository workflows(connection);
  centurion::store::activity_repository activities(connection);
  auto                                  second_run = prepare_running_workflow(workflows, contract_uuid(0x21), 0x38, false);
  auto                                  replayed   = schedule_pinned(activities, second_run, 0x41, "builtin.legacy.activity",
                                                                     centurion::store::activity_effect::pure, std::nullopt, 0x51);
  REQUIRE(replayed.has_value());
  auto claimed = activities.claim_next(centurion::store::claim_activity_request{
      .worker_id_            = "legacy-worker",
      .attempt_id_           = contract_uuid(0x62),
      .now_                  = contract_time(30),
      .lease_expires_at_     = contract_time(20'000),
      .resolvable_contracts_ = std::vector<std::string>{},
  });
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  CHECK((**claimed).activity_.id_ == replayed->id_);
  CHECK_FALSE((**claimed).activity_.contract_id_.has_value());
}

TEST_CASE("a downgrade refuses to discard persisted contract references", "[store][migration][contract][SCN-2658]") {
  contract_workspace workspace("downgrade-guard");
  auto               connection = open_database(workspace.database_path());
  auto               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::store::activity_repository activities(connection);
  REQUIRE(activities
              .record_contract(centurion::store::record_activity_contract_request{
                  .id_ = contract_uuid(0x10), .identity_ = shipping_contract(), .recorded_at_ = contract_time()})
              .has_value());

  // Step past 0029, 0028, 0027, 0026 and 0025, which this database can downgrade, so the refusal
  // under test is 0024's own. A step is prepended rather than an existing one reused: reusing one
  // would stop the ladder one short.
  const auto stepped_past_observations = migrations.revert(connection);
  REQUIRE(stepped_past_observations.has_value());
  REQUIRE(stepped_past_observations->has_value());

  const auto stepped_past_policy_table = migrations.revert(connection);
  REQUIRE(stepped_past_policy_table.has_value());
  REQUIRE(stepped_past_policy_table->has_value());

  const auto stepped_past_network_column = migrations.revert(connection);
  REQUIRE(stepped_past_network_column.has_value());
  REQUIRE(stepped_past_network_column->has_value());

  const auto stepped_past_command_ledger = migrations.revert(connection);
  REQUIRE(stepped_past_command_ledger.has_value());
  REQUIRE(stepped_past_command_ledger->has_value());

  const auto stepped_past_lifecycle = migrations.revert(connection);
  REQUIRE(stepped_past_lifecycle.has_value());
  REQUIRE(stepped_past_lifecycle->has_value());

  const auto stepped_past_authorization = migrations.revert(connection);
  REQUIRE(stepped_past_authorization.has_value());
  REQUIRE(stepped_past_authorization->has_value());

  const auto stepped_past_bundles = migrations.revert(connection);
  REQUIRE(stepped_past_bundles.has_value());
  REQUIRE(stepped_past_bundles->has_value());

  const auto stepped_down = migrations.revert(connection);
  REQUIRE(stepped_down.has_value());
  REQUIRE(stepped_down->has_value());

  const auto refused = migrations.revert(connection);
  CHECK_FALSE(refused.has_value());
  CHECK(scalar(workspace.database_path(), "select count(*) from activity_contracts") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from pragma_table_info('activities') where name = 'contract_id'") ==
        1);
}

TEST_CASE("claim admission filters pinned contracts without touching them", "[store][contract][SCN-2657]") {
  contract_workspace workspace("claim-filter");
  auto               connection = open_database(workspace.database_path());
  auto               migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::store::workflow_repository workflows(connection);
  centurion::store::activity_repository activities(connection);
  auto                                  blocked_run   = prepare_running_workflow(workflows, contract_uuid(0x20), 0x30, true);
  auto                                  claimable_run = prepare_running_workflow(workflows, contract_uuid(0x21), 0x38, false);

  auto resolvable = activities.record_contract(centurion::store::record_activity_contract_request{
      .id_ = contract_uuid(0x10), .identity_ = shipping_contract(), .recorded_at_ = contract_time()});
  REQUIRE(resolvable.has_value());
  auto stranded_identity            = shipping_contract();
  stranded_identity.version_        = 7;
  stranded_identity.qualified_name_ = "acme.ship@7";
  auto stranded                     = activities.record_contract(centurion::store::record_activity_contract_request{
      .id_ = contract_uuid(0x11), .identity_ = stranded_identity, .recorded_at_ = contract_time()});
  REQUIRE(stranded.has_value());

  auto blocked = schedule_pinned(activities, blocked_run, 0x40, "acme.ship@7", centurion::store::activity_effect::idempotent,
                                 stranded->id_, 0x50);
  INFO((blocked.has_value() ? std::string_view{} : blocked.error().message()));
  REQUIRE(blocked.has_value());
  auto claimable = schedule_pinned(activities, claimable_run, 0x41, "acme.ship@2", centurion::store::activity_effect::idempotent,
                                   resolvable->id_, 0x51);
  INFO((claimable.has_value() ? std::string_view{} : claimable.error().message()));
  REQUIRE(claimable.has_value());

  auto claimed = activities.claim_next(centurion::store::claim_activity_request{
      .worker_id_            = "contract-worker",
      .attempt_id_           = contract_uuid(0x60),
      .now_                  = contract_time(10),
      .lease_expires_at_     = contract_time(10'000),
      .resolvable_contracts_ = std::vector{resolvable->id_},
  });
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());
  CHECK((**claimed).activity_.id_ == claimable->id_);

  auto exhausted = activities.claim_next(centurion::store::claim_activity_request{
      .worker_id_            = "contract-worker",
      .attempt_id_           = contract_uuid(0x61),
      .now_                  = contract_time(11),
      .lease_expires_at_     = contract_time(10'001),
      .resolvable_contracts_ = std::vector{resolvable->id_},
  });
  REQUIRE(exhausted.has_value());
  CHECK_FALSE(exhausted->has_value());

  auto untouched = activities.find(blocked->id_);
  REQUIRE(untouched.has_value());
  CHECK((**untouched).status_ == centurion::store::activity_status::pending);
  CHECK((**untouched).attempt_count_ == 0U);

  auto unavailable = activities.unavailable_contracts({resolvable->id_});
  REQUIRE(unavailable.has_value());
  REQUIRE(unavailable->size() == 1U);
  CHECK(unavailable->front().contract_.identity_.qualified_name_ == "acme.ship@7");
  CHECK(unavailable->front().blocked_activities_ == 1U);

  // Once the host can resolve everything, nothing is reported as blocking.
  auto resolved = activities.unavailable_contracts({resolvable->id_, stranded->id_});
  REQUIRE(resolved.has_value());
  CHECK(resolved->empty());
}
