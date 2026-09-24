/**
 * @file
 * @brief Verifies workflow definitions, runs, history, commands, and recovery queries.
 *
 * The suite covers immutable versioned definitions, admission, event sequencing, command idempotency, ownership fences,
 * terminal outcomes, cancellation, leases, and replay reconstruction.
 */
#include <catch2/catch_test_macros.hpp>

import centurion.store;
import centurion.crypto;
import std;

namespace {

class repository_workspace {
  std::filesystem::path _path;

public:
  explicit repository_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~repository_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  repository_workspace(const repository_workspace&)                    = delete;
  auto operator=(const repository_workspace&) -> repository_workspace& = delete;

  [[nodiscard]] auto path() const noexcept -> const std::filesystem::path& {
    return _path;
  }
};

constexpr auto test_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'750'000'000'000 + offset));
}

auto open_database(const std::filesystem::path& path, bool create = true) -> centurion::store::database {
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = path, .create_ = create});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto migrate_database(centurion::store::database& connection) -> void {
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

auto sample_definition(std::string id = "01980000-0000-7000-8000-000000000001", std::uint64_t version = 1)
    -> centurion::store::workflow_definition {
  return centurion::store::workflow_definition{
      .id_                    = std::move(id),
      .name_                  = "coding-loop",
      .version_               = version,
      .source_                = "return workflow.complete({ ok = true })\n",
      .source_sha256_         = std::string(64, 'a'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = R"json({"activities":["fake"]})json",
      .default_policy_json_   = R"json({"auto_resume":true})json",
      .origin_                = centurion::store::workflow_origin::file,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = test_time(),
  };
}

auto sample_run(std::string id = "01980000-0000-7000-8000-000000000010") -> centurion::store::new_workflow_run {
  return centurion::store::new_workflow_run{
      .id_                    = std::move(id),
      .definition_id_         = "01980000-0000-7000-8000-000000000001",
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = R"json({"goal":"prove durability"})json",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = "01980000-0000-7000-8000-000000000011",
      .correlation_id_        = "01980000-0000-7000-8000-000000000012",
      .started_payload_json_  = R"json({"schema_version":1})json",
      .created_at_            = test_time(1),
  };
}

auto admission_snapshots(std::uint64_t input_bytes = 1'048'576U, std::uint64_t result_bytes = 1'048'576U,
                         std::uint64_t evidence_bytes = 1'048'576U, std::uint64_t activity_concurrency = 4U,
                         std::uint64_t attempt_ceiling = 16U, std::uint64_t run_deadline_ms = 1'800'000U,
                         std::uint64_t startup_timeout_ms = 30'000U, std::uint64_t idle_grace_ms = 60'000U,
                         std::uint64_t graceful_shutdown_ms = 30'000U, std::uint64_t force_stop_grace_ms = 5'000U)
    -> std::pair<std::string, std::string> {
  const auto canonical =
      std::format("startup_timeout={};idle_grace={};graceful_shutdown={};force_stop_grace={};input_bytes={};result_bytes={};"
                  "evidence_bytes={};activity_concurrency={};attempt_ceiling={};run_deadline={};token_limit=none;",
                  startup_timeout_ms, idle_grace_ms, graceful_shutdown_ms, force_stop_grace_ms, input_bytes, result_bytes,
                  evidence_bytes, activity_concurrency, attempt_ceiling, run_deadline_ms);
  return {
      std::format(
          R"json({{"fingerprint":"{}","force_stop_grace_ms":{},"graceful_shutdown_ms":{},"idle_grace_ms":{},"provenance":{{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"}},"startup_timeout_ms":{},"version":1}})json",
          centurion::crypto::sha256_hex(canonical), force_stop_grace_ms, graceful_shutdown_ms, idle_grace_ms, startup_timeout_ms),
      std::format(
          R"json({{"activity_concurrency":{},"attempt_ceiling":{},"evidence_bytes":{},"input_bytes":{},"result_bytes":{},"run_deadline_ms":{}}})json",
          activity_concurrency, attempt_ceiling, evidence_bytes, input_bytes, result_bytes, run_deadline_ms),
  };
}

auto transition_to(centurion::store::run_status expected_status, std::uint64_t expected_sequence,
                   centurion::store::run_status target_status, std::string event_id, std::string event_type,
                   std::int64_t time_offset) -> centurion::store::run_transition {
  return centurion::store::run_transition{
      .run_id_             = "01980000-0000-7000-8000-000000000010",
      .expected_status_    = expected_status,
      .expected_sequence_  = expected_sequence,
      .target_status_      = target_status,
      .result_json_        = target_status == centurion::store::run_status::completed
                                 ? std::optional<std::string>(R"json({"ok":true})json")
                                 : std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = std::move(event_id),
      .event_type_         = std::move(event_type),
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = "01980000-0000-7000-8000-000000000012",
      .payload_json_       = R"json({"schema_version":1})json",
      .created_at_         = test_time(time_offset),
  };
}

} // namespace

TEST_CASE("workflow-core migration is reversible and idempotent", "[store][workflow][migration]") {
  repository_workspace workspace("workflow-migration");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  auto                 migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());

  auto applied = migrations->run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  CHECK(*applied == 32U);

  auto repeated = migrations->run(connection);
  REQUIRE(repeated.has_value());
  CHECK(*repeated == 0U);

  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations->revert(connection) == 32);
  REQUIRE(**migrations->revert(connection) == 31);
  REQUIRE(**migrations->revert(connection) == 30);
  REQUIRE(**migrations->revert(connection) == 29);
  REQUIRE(**migrations->revert(connection) == 28);
  auto reverted_bundle_authorization = migrations->revert(connection);
  REQUIRE(reverted_bundle_authorization.has_value());
  REQUIRE(reverted_bundle_authorization->has_value());
  CHECK(**reverted_bundle_authorization == 27);
  auto reverted_workflow_bundles = migrations->revert(connection);
  REQUIRE(reverted_workflow_bundles.has_value());
  REQUIRE(reverted_workflow_bundles->has_value());
  CHECK(**reverted_workflow_bundles == 26);
  auto reverted_effect_records = migrations->revert(connection);
  REQUIRE(reverted_effect_records.has_value());
  REQUIRE(reverted_effect_records->has_value());
  CHECK(**reverted_effect_records == 25);

  auto reverted_contract_references = migrations->revert(connection);
  REQUIRE(reverted_contract_references.has_value());
  REQUIRE(reverted_contract_references->has_value());
  CHECK(**reverted_contract_references == 24);

  auto reverted_twenty_two = migrations->revert(connection);
  REQUIRE(reverted_twenty_two.has_value());
  REQUIRE(reverted_twenty_two->has_value());
  CHECK(**reverted_twenty_two == 23);

  auto reverted_twenty_one = migrations->revert(connection);
  REQUIRE(reverted_twenty_one.has_value());
  REQUIRE(reverted_twenty_one->has_value());
  CHECK(**reverted_twenty_one == 22);

  auto reverted_twenty = migrations->revert(connection);
  REQUIRE(reverted_twenty.has_value());
  REQUIRE(reverted_twenty->has_value());
  CHECK(**reverted_twenty == 21);

  auto reverted_resource_projection = migrations->revert(connection);
  REQUIRE(reverted_resource_projection.has_value());
  REQUIRE(reverted_resource_projection->has_value());
  CHECK(**reverted_resource_projection == 20);

  auto reverted_nineteen = migrations->revert(connection);
  REQUIRE(reverted_nineteen.has_value());
  REQUIRE(reverted_nineteen->has_value());
  CHECK(**reverted_nineteen == 19);

  auto reverted_eighteen = migrations->revert(connection);
  REQUIRE(reverted_eighteen.has_value());
  REQUIRE(reverted_eighteen->has_value());
  CHECK(**reverted_eighteen == 18);

  auto reverted_seventeen = migrations->revert(connection);
  REQUIRE(reverted_seventeen.has_value());
  REQUIRE(reverted_seventeen->has_value());
  CHECK(**reverted_seventeen == 17);

  auto reverted_sixteen = migrations->revert(connection);
  REQUIRE(reverted_sixteen.has_value());
  REQUIRE(reverted_sixteen->has_value());
  CHECK(**reverted_sixteen == 16);

  auto reverted_fifteen = migrations->revert(connection);
  INFO((reverted_fifteen.has_value() ? std::string_view{} : reverted_fifteen.error().message()));
  REQUIRE(reverted_fifteen.has_value());
  REQUIRE(reverted_fifteen->has_value());
  CHECK(**reverted_fifteen == 15);

  auto reverted_fourteen = migrations->revert(connection);
  INFO((reverted_fourteen.has_value() ? std::string_view{} : reverted_fourteen.error().message()));
  REQUIRE(reverted_fourteen.has_value());
  REQUIRE(reverted_fourteen->has_value());
  CHECK(**reverted_fourteen == 14);

  auto reverted_thirteen = migrations->revert(connection);
  INFO((reverted_thirteen.has_value() ? std::string_view{} : reverted_thirteen.error().message()));
  REQUIRE(reverted_thirteen.has_value());
  REQUIRE(reverted_thirteen->has_value());
  CHECK(**reverted_thirteen == 13);

  auto reverted_twelve = migrations->revert(connection);
  INFO((reverted_twelve.has_value() ? std::string_view{} : reverted_twelve.error().message()));
  REQUIRE(reverted_twelve.has_value());
  REQUIRE(reverted_twelve->has_value());
  CHECK(**reverted_twelve == 12);

  auto reverted_eleven = migrations->revert(connection);
  INFO((reverted_eleven.has_value() ? std::string_view{} : reverted_eleven.error().message()));
  REQUIRE(reverted_eleven.has_value());
  REQUIRE(reverted_eleven->has_value());
  CHECK(**reverted_eleven == 11);

  auto reverted_ten = migrations->revert(connection);
  INFO((reverted_ten.has_value() ? std::string_view{} : reverted_ten.error().message()));
  REQUIRE(reverted_ten.has_value());
  REQUIRE(reverted_ten->has_value());
  CHECK(**reverted_ten == 10);

  auto reverted_nine = migrations->revert(connection);
  INFO((reverted_nine.has_value() ? std::string_view{} : reverted_nine.error().message()));
  REQUIRE(reverted_nine.has_value());
  REQUIRE(reverted_nine->has_value());
  CHECK(**reverted_nine == 9);

  auto reverted_eight = migrations->revert(connection);
  INFO((reverted_eight.has_value() ? std::string_view{} : reverted_eight.error().message()));
  REQUIRE(reverted_eight.has_value());
  REQUIRE(reverted_eight->has_value());
  CHECK(**reverted_eight == 8);

  auto reverted_seven = migrations->revert(connection);
  INFO((reverted_seven.has_value() ? std::string_view{} : reverted_seven.error().message()));
  REQUIRE(reverted_seven.has_value());
  REQUIRE(reverted_seven->has_value());
  CHECK(**reverted_seven == 7);

  auto reverted_six = migrations->revert(connection);
  INFO((reverted_six.has_value() ? std::string_view{} : reverted_six.error().message()));
  REQUIRE(reverted_six.has_value());
  REQUIRE(reverted_six->has_value());
  CHECK(**reverted_six == 6);

  auto reverted_five = migrations->revert(connection);
  INFO((reverted_five.has_value() ? std::string_view{} : reverted_five.error().message()));
  REQUIRE(reverted_five.has_value());
  REQUIRE(reverted_five->has_value());
  CHECK(**reverted_five == 5);

  auto reverted_four = migrations->revert(connection);
  INFO((reverted_four.has_value() ? std::string_view{} : reverted_four.error().message()));
  REQUIRE(reverted_four.has_value());
  REQUIRE(reverted_four->has_value());
  CHECK(**reverted_four == 4);

  auto reverted_three = migrations->revert(connection);
  INFO((reverted_three.has_value() ? std::string_view{} : reverted_three.error().message()));
  REQUIRE(reverted_three.has_value());
  REQUIRE(reverted_three->has_value());
  CHECK(**reverted_three == 3);

  auto reverted_two = migrations->revert(connection);
  INFO((reverted_two.has_value() ? std::string_view{} : reverted_two.error().message()));
  REQUIRE(reverted_two.has_value());
  REQUIRE(reverted_two->has_value());
  CHECK(**reverted_two == 2);

  auto reverted_one = migrations->revert(connection);
  INFO((reverted_one.has_value() ? std::string_view{} : reverted_one.error().message()));
  REQUIRE(reverted_one.has_value());
  REQUIRE(reverted_one->has_value());
  CHECK(**reverted_one == 1);

  auto reapplied = migrations->run(connection);
  INFO((reapplied.has_value() ? std::string_view{} : reapplied.error().message()));
  REQUIRE(reapplied.has_value());
  CHECK(*reapplied == 32U);
}

TEST_CASE("workflow definitions are immutable and uniquely versioned", "[store][workflow]") {
  using centurion::store::error_code;

  repository_workspace workspace("workflow-definition");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);

  auto definition = sample_definition();
  REQUIRE(repository.insert_definition(definition).has_value());

  auto loaded = repository.definition(definition.id_);
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->has_value());
  CHECK((**loaded).source_ == definition.source_);
  CHECK((**loaded).origin_ == centurion::store::workflow_origin::file);

  auto duplicate = sample_definition("01980000-0000-7000-8000-000000000002");
  auto rejected  = repository.insert_definition(duplicate);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::already_exists);

  auto invalid_id = sample_definition("not-a-uuidv7", 2);
  auto bad_id     = repository.insert_definition(invalid_id);
  REQUIRE_FALSE(bad_id.has_value());
  CHECK(bad_id.error().code() == error_code::invalid_data);

  auto invalid_hash           = sample_definition("01980000-0000-7000-8000-000000000003", 2);
  invalid_hash.source_sha256_ = "not-a-sha256";
  auto invalid                = repository.insert_definition(invalid_hash);
  REQUIRE_FALSE(invalid.has_value());
  CHECK(invalid.error().code() == error_code::invalid_data);
}

TEST_CASE("workflow definition summary pages are bounded ordered and cursor stable",
          "[store][workflow][query][pagination][bounds]") {
  repository_workspace workspace("workflow-definition-page");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);

  auto empty = repository.definitions_page(std::nullopt, 2U);
  REQUIRE(empty.has_value());
  CHECK(empty->empty());

  auto zeta       = sample_definition("01980000-0000-7000-8000-000000000003", 1U);
  zeta.name_      = "zeta";
  auto alpha_two  = sample_definition("01980000-0000-7000-8000-000000000002", 2U);
  alpha_two.name_ = "alpha";
  auto alpha_one  = sample_definition("01980000-0000-7000-8000-000000000001", 1U);
  alpha_one.name_ = "alpha";
  REQUIRE(repository.insert_definition(zeta).has_value());
  REQUIRE(repository.insert_definition(alpha_two).has_value());
  REQUIRE(repository.insert_definition(alpha_one).has_value());

  auto first = repository.definitions_page(std::nullopt, 2U);
  REQUIRE(first.has_value());
  REQUIRE(first->size() == 2U);
  CHECK((*first)[0].id_ == alpha_one.id_);
  CHECK((*first)[1].id_ == alpha_two.id_);
  CHECK((*first)[0].source_sha256_ == alpha_one.source_sha256_);
  CHECK((*first)[0].origin_ == alpha_one.origin_);

  auto second = repository.definitions_page((*first)[1].id_, 2U);
  REQUIRE(second.has_value());
  REQUIRE(second->size() == 1U);
  CHECK(second->front().id_ == zeta.id_);
  auto exhausted = repository.definitions_page(second->front().id_, 2U);
  REQUIRE(exhausted.has_value());
  CHECK(exhausted->empty());

  auto missing = repository.definitions_page("01980000-0000-7000-8000-000000000099", 2U);
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == centurion::store::error_code::invalid_data);
  CHECK(repository.definitions_page(std::nullopt, 0U).error().code() == centurion::store::error_code::invalid_data);
  CHECK(repository.definitions_page(std::nullopt, 102U).error().code() == centurion::store::error_code::invalid_data);
}

TEST_CASE("builtin interactive chat workflow registration is exact and restart-safe", "[store][workflow][chat][builtin]") {
  repository_workspace workspace("interactive-chat-definition");
  const auto           database_path = workspace.path() / "centurion.db";
  {
    auto connection = open_database(database_path);
    migrate_database(connection);
    centurion::store::workflow_repository repository(connection);
    REQUIRE(centurion::store::ensure_interactive_chat_workflow_definition(repository, test_time()).has_value());
    REQUIRE(centurion::store::ensure_interactive_chat_workflow_definition(repository, test_time(1)).has_value());

    auto retained = repository.definition(centurion::store::interactive_chat_workflow_v1_definition_id);
    REQUIRE(retained.has_value());
    REQUIRE(retained->has_value());
    CHECK((**retained).name_ == centurion::store::interactive_chat_workflow_name);
    CHECK((**retained).version_ == centurion::store::interactive_chat_workflow_v1_version);
    CHECK((**retained).source_ == centurion::store::interactive_chat_workflow_source);
    CHECK((**retained).source_sha256_ == centurion::store::interactive_chat_workflow_source_sha256);
    CHECK((**retained).default_policy_json_ == centurion::store::interactive_chat_workflow_v1_default_policy);
    CHECK((**retained).created_at_ == test_time());

    auto retained_v2 = repository.definition(centurion::store::interactive_chat_workflow_v2_definition_id);
    REQUIRE(retained_v2.has_value());
    REQUIRE(retained_v2->has_value());
    CHECK((**retained_v2).version_ == centurion::store::interactive_chat_workflow_v2_version);
    CHECK((**retained_v2).source_ == centurion::store::interactive_chat_workflow_source);
    CHECK((**retained_v2).source_sha256_ == centurion::store::interactive_chat_workflow_source_sha256);
    CHECK((**retained_v2).default_policy_json_ == centurion::store::interactive_chat_workflow_v2_default_policy);

    auto definition = repository.definition(centurion::store::interactive_chat_workflow_definition_id);
    REQUIRE(definition.has_value());
    REQUIRE(definition->has_value());
    CHECK((**definition).name_ == centurion::store::interactive_chat_workflow_name);
    CHECK((**definition).version_ == centurion::store::interactive_chat_workflow_version);
    CHECK((**definition).source_ == centurion::store::interactive_chat_workflow_source);
    CHECK((**definition).source_sha256_ == centurion::store::interactive_chat_workflow_source_sha256);
    CHECK((**definition).lua_version_ == "5.5");
    CHECK((**definition).engine_version_ == "lua-5.5-v1");
    CHECK((**definition).capabilities_json_ == centurion::store::interactive_chat_workflow_capabilities);
    CHECK((**definition).default_policy_json_ == centurion::store::interactive_chat_workflow_default_policy);
    CHECK((**definition).origin_ == centurion::store::workflow_origin::builtin);
    CHECK((**definition).created_at_ == test_time());
    CHECK((**definition).id_ == "00000000-0000-7000-8000-0000000000c4");
  }
  {
    auto                                  connection = open_database(database_path, false);
    centurion::store::workflow_repository repository(connection);
    REQUIRE(centurion::store::ensure_interactive_chat_workflow_definition(repository, test_time(2)).has_value());
    auto definition = repository.definition(centurion::store::interactive_chat_workflow_definition_id);
    REQUIRE(definition.has_value());
    REQUIRE(definition->has_value());
    CHECK((**definition).created_at_ == test_time());
  }
}

TEST_CASE("builtin workflow agent versions preserve legacy bytes and select the generalized contract",
          "[store][workflow][agent][builtin][compatibility]") {
  repository_workspace workspace("workflow-agent-definitions");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);
  REQUIRE(centurion::store::ensure_workflow_agent_run_definition(repository, test_time()).has_value());

  auto retained = repository.definition(centurion::store::workflow_agent_run_v1_definition_id);
  REQUIRE(retained.has_value());
  REQUIRE(retained->has_value());
  CHECK((**retained).version_ == centurion::store::workflow_agent_run_v1_version);
  CHECK((**retained).source_ == centurion::store::workflow_agent_run_source);
  CHECK((**retained).source_sha256_ == centurion::store::workflow_agent_run_source_sha256);
  CHECK((**retained).default_policy_json_ == centurion::store::workflow_agent_run_v1_default_policy);

  auto generalized = repository.definition(centurion::store::workflow_agent_run_definition_id);
  REQUIRE(generalized.has_value());
  REQUIRE(generalized->has_value());
  CHECK((**generalized).version_ == centurion::store::workflow_agent_run_version);
  CHECK((**generalized).source_ == centurion::store::workflow_agent_run_source);
  CHECK((**generalized).source_sha256_ == centurion::store::workflow_agent_run_source_sha256);
  CHECK((**generalized).default_policy_json_ == centurion::store::workflow_agent_run_default_policy);
  CHECK((**generalized).id_ == "00000000-0000-7000-8000-0000000000c5");
}

TEST_CASE("builtin interactive chat workflow refuses a conflicting frozen source", "[store][workflow][chat][immutable]") {
  using centurion::store::error_code;

  repository_workspace workspace("interactive-chat-conflict");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);
  auto conflicting                   = sample_definition(std::string(centurion::store::interactive_chat_workflow_definition_id));
  conflicting.name_                  = std::string(centurion::store::interactive_chat_workflow_name);
  conflicting.version_               = centurion::store::interactive_chat_workflow_version;
  conflicting.source_                = "workflow.complete({})";
  conflicting.source_sha256_         = std::string(64, 'b');
  conflicting.engine_version_        = "lua-5.5-v1";
  conflicting.origin_                = centurion::store::workflow_origin::builtin;
  conflicting.created_by_session_id_ = std::nullopt;
  REQUIRE(repository.insert_definition(conflicting).has_value());

  auto rejected = centurion::store::ensure_interactive_chat_workflow_definition(repository, test_time(1));
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::conflict);
}

TEST_CASE("builtin interactive chat workflow refuses a conflicting retained version 1 contract",
          "[store][workflow][chat][immutable][compatibility]") {
  using centurion::store::error_code;

  repository_workspace workspace("interactive-chat-v1-conflict");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);
  auto conflicting                 = sample_definition(std::string(centurion::store::interactive_chat_workflow_v1_definition_id));
  conflicting.name_                = std::string(centurion::store::interactive_chat_workflow_name);
  conflicting.version_             = centurion::store::interactive_chat_workflow_v1_version;
  conflicting.source_              = std::string(centurion::store::interactive_chat_workflow_source);
  conflicting.source_sha256_       = std::string(centurion::store::interactive_chat_workflow_source_sha256);
  conflicting.engine_version_      = "lua-5.5-v1";
  conflicting.capabilities_json_   = std::string(centurion::store::interactive_chat_workflow_capabilities);
  conflicting.default_policy_json_ = R"json({"max_tool_calls":8})json";
  conflicting.origin_              = centurion::store::workflow_origin::builtin;
  conflicting.created_by_session_id_ = std::nullopt;
  REQUIRE(repository.insert_definition(conflicting).has_value());

  auto rejected = centurion::store::ensure_interactive_chat_workflow_definition(repository, test_time(1));
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::conflict);
}

TEST_CASE("authenticated ledger compares the complete operation identity tuple", "[store][workflow][ledger]") {
  repository_workspace workspace("ledger-operation-conflict");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());

  const auto identity = centurion::store::rpc_request_identity{
      .principal_      = "centurion:test:principal",
      .request_id_     = "01980000-0000-7000-8000-000000000099",
      .api_version_    = "centurion.v1",
      .service_        = "centurion.v1.RunService",
      .method_         = "StartRun",
      .request_sha256_ = std::string(64, 'a'),
  };
  auto created = repository.create_run(sample_run(), identity);
  REQUIRE(created.has_value());

  auto conflicting_identity    = identity;
  conflicting_identity.method_ = "CancelRun";
  auto conflict                = repository.create_run(sample_run(), conflicting_identity);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::store::error_code::conflict);

  auto replayed = repository.create_run(sample_run(), identity);
  REQUIRE(replayed.has_value());
  CHECK(replayed->id_ == created->id_);
  auto events = repository.events(created->id_);
  REQUIRE(events.has_value());
  CHECK(events->size() == 1U);
}

TEST_CASE("authenticated ledger isolates one request id by principal", "[store][workflow][ledger][principal]") {
  repository_workspace workspace("ledger-principal-isolation");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());

  auto identity = centurion::store::rpc_request_identity{
      .principal_      = "centurion:test:alice",
      .request_id_     = "01980000-0000-7000-8000-000000000097",
      .api_version_    = "centurion.v1",
      .service_        = "centurion.v1.RunService",
      .method_         = "StartRun",
      .request_sha256_ = std::string(64, 'c'),
  };
  auto alice_request      = sample_run("01980000-0000-7000-8000-000000000020");
  alice_request.event_id_ = "01980000-0000-7000-8000-000000000021";
  auto alice              = repository.create_run(alice_request, identity);
  REQUIRE(alice.has_value());

  identity.principal_         = "centurion:test:bob";
  auto bob_request            = sample_run("01980000-0000-7000-8000-000000000022");
  bob_request.event_id_       = "01980000-0000-7000-8000-000000000023";
  bob_request.correlation_id_ = bob_request.id_;
  auto bob                    = repository.create_run(bob_request, identity);
  REQUIRE(bob.has_value());
  CHECK(alice->id_ != bob->id_);

  auto alice_events = repository.events(alice->id_);
  auto bob_events   = repository.events(bob->id_);
  REQUIRE(alice_events.has_value());
  REQUIRE(bob_events.has_value());
  CHECK(alice_events->size() == 1U);
  CHECK(bob_events->size() == 1U);
}

TEST_CASE("RPC run creation rolls back ledger and domain mutation together", "[store][workflow][ledger][transaction]") {
  repository_workspace workspace("ledger-atomic-rollback");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());

  const auto identity = centurion::store::rpc_request_identity{
      .principal_      = "centurion:test:rollback",
      .request_id_     = "01980000-0000-7000-8000-000000000098",
      .api_version_    = "centurion.v1",
      .service_        = "centurion.v1.RunService",
      .method_         = "StartRun",
      .request_sha256_ = std::string(64, 'b'),
  };
  auto request = sample_run(identity.request_id_);
  auto failed  = repository.create_run(
      request, identity, [](const centurion::store::workflow_definition&) -> std::expected<std::string, centurion::store::error> {
        return std::unexpected(centurion::store::error(centurion::store::error_code::invalid_data, "injected payload failure"));
      });
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == centurion::store::error_code::invalid_data);
  auto absent = repository.run(request.id_);
  REQUIRE(absent.has_value());
  CHECK_FALSE(absent->has_value());

  auto retried = repository.create_run(
      request, identity, [](const centurion::store::workflow_definition&) -> std::expected<std::string, centurion::store::error> {
        return R"json({"schema_version":1})json";
      });
  REQUIRE(retried.has_value());
  CHECK(retried->id_ == request.id_);
  auto events = repository.events(request.id_);
  REQUIRE(events.has_value());
  CHECK(events->size() == 1U);
}

TEST_CASE("run creation and event history survive database reopen", "[store][workflow][recovery]") {
  repository_workspace workspace("workflow-reopen");
  const auto           database_path = workspace.path() / "centurion.db";

  {
    auto connection = open_database(database_path);
    migrate_database(connection);
    centurion::store::workflow_repository repository(connection);
    REQUIRE(repository.insert_definition(sample_definition()).has_value());

    auto created = repository.create_run(sample_run());
    INFO((created.has_value() ? std::string_view{} : created.error().message()));
    REQUIRE(created.has_value());
    CHECK(created->status_ == centurion::store::run_status::pending);
    CHECK(created->root_run_id_ == created->id_);
    CHECK(created->last_event_sequence_ == 1U);
  }

  auto                                  reopened = open_database(database_path, false);
  centurion::store::workflow_repository repository(reopened);
  auto                                  run = repository.run("01980000-0000-7000-8000-000000000010");
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::pending);
  CHECK((**run).input_json_ == R"json({"goal":"prove durability"})json");

  auto events = repository.events((**run).id_);
  REQUIRE(events.has_value());
  REQUIRE(events->size() == 1U);
  CHECK(events->front().sequence_ == 1U);
  CHECK(events->front().event_type_ == "workflow.started");
}

TEST_CASE("child and continuation runs inherit their durable root", "[store][workflow][lineage]") {
  using centurion::store::error_code;

  repository_workspace workspace("workflow-lineage");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  auto root = repository.create_run(sample_run());
  REQUIRE(root.has_value());

  auto child                = sample_run("01980000-0000-7000-8000-000000000100");
  child.parent_run_id_      = root->id_;
  child.parent_command_key_ = "child-one";
  child.event_id_           = "01980000-0000-7000-8000-000000000101";
  child.correlation_id_     = "01980000-0000-7000-8000-000000000102";
  auto created_child        = repository.create_run(child);
  INFO((created_child.has_value() ? std::string_view{} : created_child.error().message()));
  REQUIRE(created_child.has_value());
  CHECK(created_child->root_run_id_ == root->id_);
  CHECK(created_child->policy_snapshot_json_ == root->policy_snapshot_json_);
  CHECK(created_child->budget_snapshot_json_ == root->budget_snapshot_json_);

  auto continuation                   = sample_run("01980000-0000-7000-8000-000000000110");
  continuation.continued_from_run_id_ = root->id_;
  continuation.history_generation_    = 1;
  continuation.event_id_              = "01980000-0000-7000-8000-000000000111";
  continuation.correlation_id_        = "01980000-0000-7000-8000-000000000112";
  auto created_continuation           = repository.create_run(continuation);
  REQUIRE(created_continuation.has_value());
  CHECK(created_continuation->root_run_id_ == root->id_);
  CHECK(created_continuation->policy_snapshot_json_ == root->policy_snapshot_json_);
  CHECK(created_continuation->budget_snapshot_json_ == root->budget_snapshot_json_);

  auto forged_child                  = sample_run("01980000-0000-7000-8000-000000000130");
  forged_child.parent_run_id_        = root->id_;
  forged_child.parent_command_key_   = "child-forged";
  forged_child.policy_snapshot_json_ = "forged-policy";
  forged_child.budget_snapshot_json_ = "forged-budget";
  forged_child.event_id_             = "01980000-0000-7000-8000-000000000131";
  forged_child.correlation_id_       = "01980000-0000-7000-8000-000000000132";
  auto rejected_child                = repository.create_run(forged_child);
  REQUIRE_FALSE(rejected_child.has_value());
  CHECK(rejected_child.error().code() == error_code::invalid_data);

  auto forged_continuation                   = sample_run("01980000-0000-7000-8000-000000000140");
  forged_continuation.continued_from_run_id_ = root->id_;
  forged_continuation.history_generation_    = 1;
  forged_continuation.policy_snapshot_json_  = "forged-policy";
  forged_continuation.budget_snapshot_json_  = "forged-budget";
  forged_continuation.event_id_              = "01980000-0000-7000-8000-000000000141";
  forged_continuation.correlation_id_        = "01980000-0000-7000-8000-000000000142";
  auto rejected_continuation                 = repository.create_run(forged_continuation);
  REQUIRE_FALSE(rejected_continuation.has_value());
  CHECK(rejected_continuation.error().code() == error_code::invalid_data);

  auto invalid_continuation                   = sample_run("01980000-0000-7000-8000-000000000120");
  invalid_continuation.continued_from_run_id_ = root->id_;
  invalid_continuation.event_id_              = "01980000-0000-7000-8000-000000000121";
  invalid_continuation.correlation_id_        = "01980000-0000-7000-8000-000000000122";
  auto rejected                               = repository.create_run(invalid_continuation);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::invalid_data);
}

TEST_CASE("run admission rejects correctly fingerprinted policy values beyond resolver ceilings", "[store][workflow][budget]") {
  using centurion::store::error_code;

  const std::array requests{
      admission_snapshots(1'073'741'825U),
      admission_snapshots(1'048'576U, 1'048'576U, 1'048'576U, 65'537U),
      admission_snapshots(1'048'576U, 1'048'576U, 1'048'576U, 4U, 65'537U),
      admission_snapshots(1'048'576U, 1'048'576U, 1'048'576U, 4U, 16U, 86'400'001U),
      admission_snapshots(1'048'576U, 1'048'576U, 1'048'576U, 4U, 16U, 1'800'000U, 86'400'001U),
  };
  for (std::size_t index = 0; index < requests.size(); ++index) {
    repository_workspace workspace(std::format("workflow-admission-ceiling-{}", index));
    auto                 connection = open_database(workspace.path() / "centurion.db");
    migrate_database(connection);
    centurion::store::workflow_repository repository(connection);
    REQUIRE(repository.insert_definition(sample_definition()).has_value());
    auto request                  = sample_run(std::format("01980000-0000-7000-8000-{:012x}", 0x900U + index));
    request.policy_snapshot_json_ = requests[index].first;
    request.budget_snapshot_json_ = requests[index].second;
    request.event_id_             = std::format("01980000-0000-7000-8000-{:012x}", 0xa00U + index);
    request.correlation_id_       = std::format("01980000-0000-7000-8000-{:012x}", 0xb00U + index);
    auto rejected                 = repository.create_run(request);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == error_code::invalid_data);
  }
}

TEST_CASE("run projection and event append commit atomically", "[store][workflow][transaction]") {
  using centurion::store::error_code;

  repository_workspace workspace("workflow-atomicity");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());

  auto invalid_request                  = sample_run();
  invalid_request.started_payload_json_ = "not-json";
  auto rejected                         = repository.create_run(invalid_request);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::invalid_data);

  auto absent = repository.run(invalid_request.id_);
  REQUIRE(absent.has_value());
  CHECK_FALSE(absent->has_value());
  auto no_events = repository.events(invalid_request.id_);
  REQUIRE(no_events.has_value());
  CHECK(no_events->empty());
}

TEST_CASE("legal run transitions preserve ordered history", "[store][workflow][state-machine]") {
  using centurion::store::error_code;
  using centurion::store::run_status;

  repository_workspace workspace("workflow-transitions");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  REQUIRE(repository.create_run(sample_run()).has_value());

  auto runnable = repository.transition_run(
      transition_to(run_status::pending, 1, run_status::runnable, "01980000-0000-7000-8000-000000000020", "workflow.resumed", 2));
  INFO((runnable.has_value() ? std::string_view{} : runnable.error().message()));
  REQUIRE(runnable.has_value());
  CHECK(runnable->last_event_sequence_ == 2U);

  auto running = repository.transition_run(
      transition_to(run_status::runnable, 2, run_status::running, "01980000-0000-7000-8000-000000000021", "workflow.running", 3));
  REQUIRE(running.has_value());
  CHECK(running->started_at_ == test_time(3));

  auto completed = repository.transition_run(transition_to(run_status::running, 3, run_status::completed,
                                                           "01980000-0000-7000-8000-000000000022", "workflow.completed", 4));
  REQUIRE(completed.has_value());
  REQUIRE(completed->result_json_.has_value());
  CHECK(completed->completed_at_ == test_time(4));
  CHECK(completed->last_event_sequence_ == 4U);

  auto illegal = repository.transition_run(transition_to(run_status::completed, 4, run_status::runnable,
                                                         "01980000-0000-7000-8000-000000000023", "workflow.resumed", 5));
  REQUIRE_FALSE(illegal.has_value());
  CHECK(illegal.error().code() == error_code::invalid_state);

  auto tail = repository.events(completed->id_, 2);
  REQUIRE(tail.has_value());
  REQUIRE(tail->size() == 2U);
  CHECK((*tail)[0].sequence_ == 3U);
  CHECK((*tail)[1].sequence_ == 4U);
}

TEST_CASE("startup scan returns only non-terminal workflow runs", "[store][workflow][recovery]") {
  using centurion::store::run_status;

  repository_workspace workspace("workflow-recovery-scan");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  REQUIRE(repository.create_run(sample_run()).has_value());

  auto pending = repository.non_terminal_runs();
  REQUIRE(pending.has_value());
  REQUIRE(pending->size() == 1U);
  CHECK(pending->front().status_ == run_status::pending);

  REQUIRE(repository
              .transition_run(transition_to(run_status::pending, 1, run_status::runnable, "01980000-0000-7000-8000-000000000040",
                                            "workflow.runnable", 2))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::runnable, 2, run_status::paused, "01980000-0000-7000-8000-000000000041",
                                            "workflow.paused", 3))
              .has_value());
  auto paused = repository.non_terminal_runs();
  REQUIRE(paused.has_value());
  REQUIRE(paused->size() == 1U);
  CHECK(paused->front().status_ == run_status::paused);

  REQUIRE(repository
              .transition_run(transition_to(run_status::paused, 3, run_status::cancelled, "01980000-0000-7000-8000-000000000042",
                                            "workflow.cancelled", 4))
              .has_value());
  auto terminal = repository.non_terminal_runs();
  REQUIRE(terminal.has_value());
  CHECK(terminal->empty());
}

TEST_CASE("resuming a suspended workflow increments its durable recovery count", "[store][workflow][recovery]") {
  using centurion::store::run_status;

  repository_workspace workspace("workflow-resume-count");
  auto                 connection = open_database(workspace.path() / "centurion.db");
  migrate_database(connection);
  centurion::store::workflow_repository repository(connection);
  REQUIRE(repository.insert_definition(sample_definition()).has_value());
  REQUIRE(repository.create_run(sample_run()).has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::pending, 1, run_status::runnable, "01980000-0000-7000-8000-000000000050",
                                            "workflow.runnable", 2))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::runnable, 2, run_status::running, "01980000-0000-7000-8000-000000000051",
                                            "workflow.running", 3))
              .has_value());
  REQUIRE(repository
              .transition_run(transition_to(run_status::running, 3, run_status::suspended, "01980000-0000-7000-8000-000000000052",
                                            "workflow.suspended", 4))
              .has_value());
  auto resumed = repository.transition_run(transition_to(run_status::suspended, 4, run_status::runnable,
                                                         "01980000-0000-7000-8000-000000000053", "workflow.resumed", 5));
  REQUIRE(resumed.has_value());
  CHECK(resumed->resume_count_ == 1U);
}

TEST_CASE("concurrent stale transitions accept exactly one writer", "[store][workflow][concurrency]") {
  using centurion::store::error_code;
  using centurion::store::run_status;

  repository_workspace workspace("workflow-concurrency");
  const auto           database_path = workspace.path() / "centurion.db";
  auto                 owner         = open_database(database_path);
  migrate_database(owner);
  centurion::store::workflow_repository owner_repository(owner);
  REQUIRE(owner_repository.insert_definition(sample_definition()).has_value());
  REQUIRE(owner_repository.create_run(sample_run()).has_value());

  auto         first_connection  = open_database(database_path, false);
  auto         second_connection = open_database(database_path, false);
  std::barrier gate(3);
  std::optional<std::expected<centurion::store::workflow_run, centurion::store::error>> first_result;
  std::optional<std::expected<centurion::store::workflow_run, centurion::store::error>> second_result;

  std::jthread first([&] {
    centurion::store::workflow_repository repository(first_connection);
    gate.arrive_and_wait();
    first_result = repository.transition_run(transition_to(run_status::pending, 1, run_status::runnable,
                                                           "01980000-0000-7000-8000-000000000030", "workflow.resumed", 2));
  });
  std::jthread second([&] {
    centurion::store::workflow_repository repository(second_connection);
    gate.arrive_and_wait();
    second_result = repository.transition_run(transition_to(run_status::pending, 1, run_status::runnable,
                                                            "01980000-0000-7000-8000-000000000031", "workflow.resumed", 2));
  });
  gate.arrive_and_wait();
  first.join();
  second.join();

  REQUIRE(first_result.has_value());
  REQUIRE(second_result.has_value());
  const auto accepted = static_cast<int>(first_result->has_value()) + static_cast<int>(second_result->has_value());
  CHECK(accepted == 1);
  if (!first_result->has_value()) {
    CHECK(first_result->error().code() == error_code::conflict);
  }
  if (!second_result->has_value()) {
    CHECK(second_result->error().code() == error_code::conflict);
  }

  auto run = owner_repository.run("01980000-0000-7000-8000-000000000010");
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == run_status::runnable);
  CHECK((**run).last_event_sequence_ == 2U);
  auto events = owner_repository.events((**run).id_);
  REQUIRE(events.has_value());
  CHECK(events->size() == 2U);
}
