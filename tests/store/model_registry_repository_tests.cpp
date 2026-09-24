/**
 * @file
 * @brief Verifies qualified model registry generations and console selection.
 *
 * The suite exercises atomic refresh, exact candidates, health evidence, Auto and pin selection, revision fences,
 * fallback inputs, adapter metadata, and replay-safe mutations.
 */
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

class registry_workspace {
  std::filesystem::path _path;

public:
  registry_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-model-registry-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~registry_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

auto open_migrated(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open({.path_ = path});
  REQUIRE(database.has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(*database);
  INFO((applied ? std::string{} : std::string(applied.error().message())));
  REQUIRE(applied.has_value());
  return std::move(*database);
}

auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query{};
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  const auto result = sqlite3_column_int64(query, 0);
  REQUIRE(sqlite3_finalize(query) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return result;
}

auto execute_raw_sql(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto result = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? std::string_view{} : std::string_view(message)));
  sqlite3_free(message);
  REQUIRE(result == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

auto raw_sql_is_rejected(const std::filesystem::path& path, std::string_view sql) -> bool {
  sqlite3* connection{};
  if (sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
    if (connection != nullptr) {
      sqlite3_close(connection);
    }
    return false;
  }
  char*      message{};
  const auto result = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  sqlite3_free(message);
  const auto closed = sqlite3_close(connection) == SQLITE_OK;
  return result != SQLITE_OK && closed;
}

class sqlite_trigger_fault {
  std::filesystem::path _path;
  std::string           _name;
  bool                  _armed{true};

public:
  sqlite_trigger_fault(std::filesystem::path path, std::string name, std::string_view sql)
      : _path(std::move(path)), _name(std::move(name)) {
    execute_raw_sql(_path, sql);
  }

  ~sqlite_trigger_fault() {
    if (_armed) {
      execute_raw_sql(_path, std::format("DROP TRIGGER {}", _name));
    }
  }

  sqlite_trigger_fault(const sqlite_trigger_fault&)                    = delete;
  auto operator=(const sqlite_trigger_fault&) -> sqlite_trigger_fault& = delete;

  auto disarm() -> void {
    execute_raw_sql(_path, std::format("DROP TRIGGER {}", _name));
    _armed = false;
  }
};

auto at(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp{std::chrono::milliseconds{1'800'000'000'000LL + offset}};
}

constexpr std::string_view digest = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

auto seed() -> centurion::store::model_registry_entry {
  return {
      .id_                       = "019d0000-0000-7000-8000-000000000801",
      .provider_                 = "openai",
      .model_                    = "gpt-5.4-mini",
      .registry_generation_      = "centurion-1",
      .entry_version_            = "1",
      .endpoint_adapter_         = "openai-chat-completions-v1",
      .streaming_chat_           = true,
      .tool_calls_               = true,
      .structured_output_        = false,
      .streaming_review_         = centurion::store::model_capability_review::supported,
      .tool_calls_review_        = centurion::store::model_capability_review::supported,
      .structured_output_review_ = centurion::store::model_capability_review::not_reviewed,
      .context_limit_            = 128'000,
      .output_limit_             = 16'384,
      .priority_                 = 10,
      .status_                   = centurion::store::model_registry_status::active,
      .chat_support_status_      = centurion::store::model_chat_support::supported,
      .interaction_mode_         = centurion::store::model_interaction_mode::text_chat,
      .model_family_             = "gpt-5.4",
      .support_reason_           = "compatibility_contract_passed",
      .seed_digest_              = std::string(digest),
      .created_at_               = at(),
      .retired_at_               = std::nullopt,
  };
}

TEST_CASE("registry preserves not-reviewed separately from reviewed-unsupported capability facts",
          "[store][model-registry][seed][capabilities]") {
  registry_workspace                          workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  auto                                        not_reviewed = seed();
  not_reviewed.streaming_chat_                             = false;
  not_reviewed.tool_calls_                                 = false;
  not_reviewed.structured_output_                          = false;
  not_reviewed.streaming_review_                           = centurion::store::model_capability_review::not_reviewed;
  not_reviewed.tool_calls_review_                          = centurion::store::model_capability_review::not_reviewed;
  not_reviewed.structured_output_review_                   = centurion::store::model_capability_review::not_reviewed;
  auto unsupported                                         = not_reviewed;
  unsupported.id_                                          = "019d0000-0000-7000-8000-000000000802";
  unsupported.model_                                       = "gpt-5.4-reviewed-unsupported";
  unsupported.streaming_review_                            = centurion::store::model_capability_review::unsupported;
  unsupported.tool_calls_review_                           = centurion::store::model_capability_review::unsupported;
  unsupported.structured_output_review_                    = centurion::store::model_capability_review::unsupported;
  unsupported.seed_digest_                                 = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
  const auto reviewed                                      = std::array{not_reviewed, unsupported};
  REQUIRE(repository.reconcile(reviewed).has_value());
  const auto persisted = repository.registry_entries(not_reviewed.registry_generation_);
  REQUIRE(persisted.has_value());
  REQUIRE(persisted->size() == 2U);
  const auto first  = std::ranges::find(*persisted, not_reviewed.model_, &centurion::store::model_registry_entry::model_);
  const auto second = std::ranges::find(*persisted, unsupported.model_, &centurion::store::model_registry_entry::model_);
  REQUIRE(first != persisted->end());
  REQUIRE(second != persisted->end());
  CHECK(first->streaming_review_ == centurion::store::model_capability_review::not_reviewed);
  CHECK(first->tool_calls_review_ == centurion::store::model_capability_review::not_reviewed);
  CHECK(first->structured_output_review_ == centurion::store::model_capability_review::not_reviewed);
  CHECK(second->streaming_review_ == centurion::store::model_capability_review::unsupported);
  CHECK(second->tool_calls_review_ == centurion::store::model_capability_review::unsupported);
  CHECK(second->structured_output_review_ == centurion::store::model_capability_review::unsupported);
}

auto refresh(std::string suffix = "1") -> centurion::store::successful_model_refresh {
  const auto snapshot_id   = std::format("019d0000-0000-7000-8000-00000000081{}", suffix);
  const auto generation_id = std::format("019d0000-0000-7000-8000-00000000082{}", suffix);
  return {
      .snapshot_ =
          {
              .id_                = snapshot_id,
              .source_            = centurion::store::model_discovery_source::startup,
              .principal_         = std::nullopt,
              .request_id_        = std::nullopt,
              .status_            = centurion::store::model_discovery_status::succeeded,
              .failure_class_     = std::nullopt,
              .catalog_digest_    = std::string(digest),
              .discovered_count_  = 2,
              .qualified_count_   = 1,
              .unqualified_count_ = 1,
              .started_at_        = at(1),
              .completed_at_      = at(2),
          },
      .entries_ =
          {
              {.snapshot_id_          = snapshot_id,
               .ordinal_              = 1,
               .provider_             = "openai",
               .model_                = "gpt-5.4-mini",
               .qualification_status_ = centurion::store::model_qualification_status::qualified,
               .qualification_reason_ = "registry_match"},
              {.snapshot_id_          = snapshot_id,
               .ordinal_              = 2,
               .provider_             = "unknown",
               .model_                = "inventory-only",
               .qualification_status_ = centurion::store::model_qualification_status::unqualified,
               .qualification_reason_ = "unknown_model"},
          },
      .generation_ =
          {
              .id_                       = generation_id,
              .snapshot_id_              = snapshot_id,
              .registry_generation_      = "centurion-1",
              .qualification_version_    = "exact-v1",
              .qualification_set_digest_ = std::string(digest),
              .active_                   = true,
              .created_at_               = at(2),
              .activated_at_             = at(2),
          },
      .routes_ =
          {
              {.generation_id_           = generation_id,
               .ordinal_                 = 1,
               .registry_entry_id_       = seed().id_,
               .discovery_entry_ordinal_ = 1,
               .provider_                = "openai",
               .model_                   = "gpt-5.4-mini",
               .endpoint_adapter_        = "openai-chat-completions-v1",
               .qualification_hash_      = std::string(digest)},
          },
  };
}

auto interactive_definition() -> centurion::store::workflow_definition {
  return {
      .id_                    = std::string(centurion::store::interactive_chat_workflow_definition_id),
      .name_                  = std::string(centurion::store::interactive_chat_workflow_name),
      .version_               = centurion::store::interactive_chat_workflow_version,
      .source_                = std::string(centurion::store::interactive_chat_workflow_source),
      .source_sha256_         = std::string(centurion::store::interactive_chat_workflow_source_sha256),
      .lua_version_           = "5.5",
      .engine_version_        = "lua-durable-v1",
      .capabilities_json_     = std::string(centurion::store::interactive_chat_workflow_capabilities),
      .default_policy_json_   = std::string(centurion::store::interactive_chat_workflow_default_policy),
      .origin_                = centurion::store::workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = at(),
  };
}

auto turn_admission(std::string console_id, std::string turn_id, std::string entry_id, std::string run_id, std::int64_t offset)
    -> centurion::store::console_turn_admission {
  return {
      .principal_                  = "centurion:test:owner",
      .input_entry_                = {.id_                 = std::move(entry_id),
                                      .console_session_id_ = std::move(console_id),
                                      .kind_               = centurion::store::console_entry_kind::user_input,
                                      .commit_key_         = std::nullopt,
                                      .content_json_       = R"json({"text":"route me"})json",
                                      .created_at_         = at(offset)},
      .turn_id_                    = std::move(turn_id),
      .response_commit_key_        = std::format("response:{}", offset),
      .terminal_notice_commit_key_ = std::format("notice:{}", offset),
      .run_ =
          {.id_                    = std::move(run_id),
           .definition_id_         = std::string(centurion::store::interactive_chat_workflow_definition_id),
           .parent_run_id_         = std::nullopt,
           .root_run_id_           = std::nullopt,
           .continued_from_run_id_ = std::nullopt,
           .history_generation_    = 0,
           .parent_command_key_    = std::nullopt,
           .input_json_            = R"json({"input":"route me"})json",
           .policy_snapshot_json_ =
               R"json({"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json",
           .budget_snapshot_json_ =
               R"json({"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000})json",
           .auto_resume_          = true,
           .event_id_             = std::format("019d0000-0000-7000-8000-00000000087{}", offset),
           .correlation_id_       = std::format("019d0000-0000-7000-8000-00000000088{}", offset),
           .started_payload_json_ = R"json({"schema_version":1})json",
           .created_at_           = at(offset)},
  };
}

auto submit_identity(std::string request_id) -> centurion::store::rpc_request_identity {
  return {.principal_      = "centurion:test:owner",
          .request_id_     = std::move(request_id),
          .api_version_    = "centurion.v1",
          .service_        = "centurion.v1.ConsoleService",
          .method_         = "SubmitConsoleInput",
          .request_sha256_ = std::string(digest)};
}

} // namespace

TEST_CASE("trusted registry and real-shaped discovery persist without trusting unknown inventory",
          "[store][model-registry][transaction]") {
  registry_workspace                          workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);

  const auto trusted = seed();
  REQUIRE(repository.reconcile(std::span{&trusted, 1}).has_value());
  REQUIRE(repository.reconcile(std::span{&trusted, 1}).has_value());
  auto entries = repository.registry_entries("centurion-1");
  REQUIRE(entries.has_value());
  REQUIRE(entries->size() == 1);
  CHECK(entries->front().model_ == "gpt-5.4-mini");

  const auto discovered = refresh();
  REQUIRE(repository.activate_refresh(discovered).has_value());
  auto active = repository.active_generation();
  REQUIRE(active.has_value());
  REQUIRE(active->has_value());
  CHECK((*active)->id_ == discovered.generation_.id_);
  auto routes = repository.qualified_routes((*active)->id_);
  REQUIRE(routes.has_value());
  REQUIRE(routes->size() == 1);
  CHECK(routes->front().provider_ == "openai");
  CHECK(routes->front().model_ == "gpt-5.4-mini");

  auto retired        = trusted;
  retired.status_     = centurion::store::model_registry_status::retired;
  retired.retired_at_ = at(3);
  REQUIRE(repository.reconcile(std::span{&retired, 1}).has_value());
  auto retired_entries = repository.registry_entries("centurion-1");
  REQUIRE(retired_entries.has_value());
  CHECK(retired_entries->front().status_ == centurion::store::model_registry_status::retired);
  CHECK(retired_entries->front().retired_at_ == at(3));
}

TEST_CASE("failed refresh atomically disables admission but preserves prior generation audit",
          "[store][model-registry][failure]") {
  registry_workspace                          workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  const auto                                  trusted = seed();
  REQUIRE(repository.reconcile(std::span{&trusted, 1}).has_value());
  const auto succeeded = refresh();
  REQUIRE(repository.activate_refresh(succeeded).has_value());

  const centurion::store::model_discovery_snapshot failed{
      .id_                = "019d0000-0000-7000-8000-000000000899",
      .source_            = centurion::store::model_discovery_source::startup,
      .principal_         = std::nullopt,
      .request_id_        = std::nullopt,
      .status_            = centurion::store::model_discovery_status::failed,
      .failure_class_     = "transport_unavailable",
      .catalog_digest_    = std::nullopt,
      .discovered_count_  = 0,
      .qualified_count_   = 0,
      .unqualified_count_ = 0,
      .started_at_        = at(3),
      .completed_at_      = at(4),
  };
  REQUIRE(repository.record_failed_refresh(failed).has_value());
  auto active = repository.active_generation();
  REQUIRE(active.has_value());
  CHECK_FALSE(active->has_value());
  auto audit_routes = repository.qualified_routes(succeeded.generation_.id_);
  REQUIRE(audit_routes.has_value());
  CHECK(audit_routes->size() == 1);

  REQUIRE(database.close().has_value());
  auto                                        reopened = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository after_restart(reopened);
  auto                                        restarted_active = after_restart.active_generation();
  REQUIRE(restarted_active.has_value());
  CHECK_FALSE(restarted_active->has_value());
  REQUIRE(after_restart.qualified_routes(succeeded.generation_.id_)->size() == 1);
}

TEST_CASE("invalid replacement rolls back without mixing or deactivating generations", "[store][model-registry][rollback]") {
  registry_workspace                          workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  const auto                                  trusted = seed();
  REQUIRE(repository.reconcile(std::span{&trusted, 1}).has_value());
  const auto first = refresh("1");
  REQUIRE(repository.activate_refresh(first).has_value());

  auto invalid                   = refresh("2");
  invalid.routes_.front().model_ = "forged-model";
  auto rejected                  = repository.activate_refresh(invalid);
  REQUIRE_FALSE(rejected.has_value());
  auto active = repository.active_generation();
  REQUIRE(active.has_value());
  REQUIRE(active->has_value());
  CHECK((*active)->id_ == first.generation_.id_);
  CHECK(repository.qualified_routes(invalid.generation_.id_)->empty());
}

TEST_CASE("registry reconciliation rejects incomplete and conflicting generation sets", "[store][model-registry][seed]") {
  registry_workspace                          workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  CHECK_FALSE(repository.reconcile({}).has_value());
  auto first              = seed();
  auto second             = seed();
  second.id_              = "019d0000-0000-7000-8000-000000000802";
  auto duplicate_identity = std::array{first, second};
  CHECK_FALSE(repository.reconcile(duplicate_identity).has_value());
  second.model_               = "gpt-5.4";
  second.registry_generation_ = "centurion-2";
  auto mixed_generation       = std::array{first, second};
  CHECK_FALSE(repository.reconcile(mixed_generation).has_value());
  auto inconsistent_capability              = first;
  inconsistent_capability.streaming_review_ = centurion::store::model_capability_review::unsupported;
  CHECK_FALSE(repository.reconcile(std::span{&inconsistent_capability, 1}).has_value());
  CHECK(repository.registry_entries("centurion-1")->empty());
}

TEST_CASE("console model selections are durable owner-authorized revision-fenced ledger mutations",
          "[store][model-registry][selection]") {
  registry_workspace                          workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::console_repository        consoles(database);
  centurion::store::model_registry_repository models(database);
  REQUIRE(consoles
              .create_session({.id_              = "019d0000-0000-7000-8000-000000000850",
                               .owner_principal_ = "centurion:test:owner",
                               .title_           = std::nullopt,
                               .created_at_      = at()})
              .has_value());
  auto initial = models.current_console_selection("centurion:test:owner", "019d0000-0000-7000-8000-000000000850");
  REQUIRE(initial.has_value());
  CHECK(initial->mode_ == centurion::store::console_model_selection_mode::automatic);
  CHECK(initial->revision_ == 1U);
  CHECK_FALSE(models.current_console_selection("centurion:test:other", initial->console_session_id_).has_value());

  const auto trusted = seed();
  REQUIRE(models.reconcile(std::span{&trusted, 1}).has_value());
  const centurion::store::rpc_request_identity         rpc{.principal_      = "centurion:test:owner",
                                                           .request_id_     = "019d0000-0000-7000-8000-000000000851",
                                                           .api_version_    = "centurion.v1",
                                                           .service_        = "ConsoleService",
                                                           .method_         = "SelectConsoleModel",
                                                           .request_sha256_ = std::string(digest)};
  const centurion::store::select_console_model_request request{.selection_id_       = "019d0000-0000-7000-8000-000000000852",
                                                               .console_session_id_ = initial->console_session_id_,
                                                               .expected_revision_  = 1U,
                                                               .mode_ = centurion::store::console_model_selection_mode::pinned,
                                                               .provider_   = "openai",
                                                               .model_      = "gpt-5.4-mini",
                                                               .created_at_ = at(2)};
  auto                                                 selected = models.select_console_model(request, rpc);
  REQUIRE(selected.has_value());
  CHECK(selected->revision_ == 2U);
  CHECK(selected->selected_registry_entry_id_ == trusted.id_);
  auto replayed = models.select_console_model(request, rpc);
  REQUIRE(replayed.has_value());
  CHECK(replayed->id_ == selected->id_);
  auto stale_rpc        = rpc;
  stale_rpc.request_id_ = "019d0000-0000-7000-8000-000000000853";
  auto stale            = request;
  stale.selection_id_   = "019d0000-0000-7000-8000-000000000854";
  auto stale_failure    = models.select_console_model(stale, stale_rpc);
  REQUIRE_FALSE(stale_failure.has_value());
  CHECK(stale_failure.error().code() == centurion::store::error_code::conflict);
  CHECK(stale_failure.error().message() == "console model selection revision is stale");
  auto stale_replay = models.select_console_model(stale, stale_rpc);
  REQUIRE_FALSE(stale_replay.has_value());
  CHECK(stale_replay.error().code() == stale_failure.error().code());
  CHECK(stale_replay.error().message() == stale_failure.error().message());

  auto conflicting_rpc            = stale_rpc;
  conflicting_rpc.request_sha256_ = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
  auto request_id_conflict        = models.select_console_model(stale, conflicting_rpc);
  REQUIRE_FALSE(request_id_conflict.has_value());
  CHECK(request_id_conflict.error().code() == centurion::store::error_code::conflict);

  auto unauthorized_rpc           = rpc;
  unauthorized_rpc.principal_     = "centurion:test:other";
  unauthorized_rpc.request_id_    = "019d0000-0000-7000-8000-000000000855";
  auto unauthorized               = request;
  unauthorized.selection_id_      = "019d0000-0000-7000-8000-000000000856";
  unauthorized.expected_revision_ = 2U;
  auto unauthorized_failure       = models.select_console_model(unauthorized, unauthorized_rpc);
  REQUIRE_FALSE(unauthorized_failure.has_value());
  CHECK(unauthorized_failure.error().code() == centurion::store::error_code::not_found);
  auto unauthorized_replay = models.select_console_model(unauthorized, unauthorized_rpc);
  REQUIRE_FALSE(unauthorized_replay.has_value());
  CHECK(unauthorized_replay.error().message() == unauthorized_failure.error().message());

  auto nonselectable_rpc        = rpc;
  nonselectable_rpc.request_id_ = "019d0000-0000-7000-8000-000000000857";
  auto nonselectable            = unauthorized;
  nonselectable.selection_id_   = "019d0000-0000-7000-8000-000000000858";
  nonselectable.provider_       = "unknown";
  nonselectable.model_          = "inventory-only";
  auto nonselectable_failure    = models.select_console_model(nonselectable, nonselectable_rpc);
  REQUIRE_FALSE(nonselectable_failure.has_value());
  CHECK(nonselectable_failure.error().code() == centurion::store::error_code::invalid_data);
  auto nonselectable_replay = models.select_console_model(nonselectable, nonselectable_rpc);
  REQUIRE_FALSE(nonselectable_replay.has_value());
  CHECK(nonselectable_replay.error().message() == nonselectable_failure.error().message());

  REQUIRE(consoles.close_session("centurion:test:owner", initial->console_session_id_, at(10)).has_value());
  auto closed_rpc        = rpc;
  closed_rpc.request_id_ = "019d0000-0000-7000-8000-000000000859";
  auto closed            = unauthorized;
  closed.selection_id_   = "019d0000-0000-7000-8000-00000000085a";
  auto closed_failure    = models.select_console_model(closed, closed_rpc);
  REQUIRE_FALSE(closed_failure.has_value());
  CHECK(closed_failure.error().code() == centurion::store::error_code::invalid_state);
  auto closed_replay = models.select_console_model(closed, closed_rpc);
  REQUIRE_FALSE(closed_replay.has_value());
  CHECK(closed_replay.error().message() == closed_failure.error().message());
  REQUIRE(database.close().has_value());
  auto                                        reopened = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository after_restart(reopened);
  auto                                        durable_replay = after_restart.select_console_model(closed, closed_rpc);
  REQUIRE_FALSE(durable_replay.has_value());
  CHECK(durable_replay.error().code() == closed_failure.error().code());
  CHECK(durable_replay.error().message() == closed_failure.error().message());
}

TEST_CASE("selection faults roll back the request ledger and replay exactly after restart",
          "[store][model-registry][selection][fault-matrix][restart]") {
  struct fault_case {
    std::string_view name_;
    std::string_view trigger_name_;
    std::string_view trigger_sql_;
  };
  constexpr auto faults = std::array{
      fault_case{"selection append", "fault_selection_append",
                 R"sql(CREATE TRIGGER fault_selection_append BEFORE INSERT ON console_model_selections
                       BEGIN SELECT RAISE(ABORT, 'injected selection append fault'); END)sql"},
      fault_case{"request completion", "fault_selection_ledger",
                 R"sql(CREATE TRIGGER fault_selection_ledger BEFORE UPDATE ON rpc_requests
                       WHEN NEW.status = 'completed'
                       BEGIN SELECT RAISE(ABORT, 'injected selection ledger fault'); END)sql"},
  };

  for (const auto& fault : faults) {
    DYNAMIC_SECTION(fault.name_) {
      registry_workspace                          workspace;
      auto                                        database = open_migrated(workspace.database_path());
      centurion::store::console_repository        consoles(database);
      centurion::store::model_registry_repository models(database);
      REQUIRE(consoles
                  .create_session({.id_              = "019d0000-0000-7000-8000-000000000850",
                                   .owner_principal_ = "centurion:test:owner",
                                   .title_           = std::nullopt,
                                   .created_at_      = at()})
                  .has_value());
      const auto trusted = seed();
      REQUIRE(models.reconcile(std::span{&trusted, 1}).has_value());
      const centurion::store::rpc_request_identity         rpc{.principal_      = "centurion:test:owner",
                                                               .request_id_     = "019d0000-0000-7000-8000-000000000851",
                                                               .api_version_    = "centurion.v1",
                                                               .service_        = "ConsoleService",
                                                               .method_         = "SelectConsoleModel",
                                                               .request_sha256_ = std::string(digest)};
      const centurion::store::select_console_model_request request{.selection_id_       = "019d0000-0000-7000-8000-000000000852",
                                                                   .console_session_id_ = "019d0000-0000-7000-8000-000000000850",
                                                                   .expected_revision_  = 1U,
                                                                   .mode_ =
                                                                       centurion::store::console_model_selection_mode::pinned,
                                                                   .provider_   = trusted.provider_,
                                                                   .model_      = trusted.model_,
                                                                   .created_at_ = at(2)};
      sqlite_trigger_fault injected(workspace.database_path(), std::string(fault.trigger_name_), fault.trigger_sql_);
      const auto           failed = models.select_console_model(request, rpc);
      REQUIRE_FALSE(failed.has_value());
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM console_model_selections") == 1);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM rpc_requests") == 0);

      injected.disarm();
      REQUIRE(database.close().has_value());
      auto                                        restarted_database = open_migrated(workspace.database_path());
      centurion::store::model_registry_repository restarted(restarted_database);
      const auto                                  selected = restarted.select_console_model(request, rpc);
      REQUIRE(selected.has_value());
      CHECK(selected->revision_ == 2U);
      const auto replayed = restarted.select_console_model(request, rpc);
      REQUIRE(replayed.has_value());
      CHECK(replayed->id_ == selected->id_);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM console_model_selections") == 2);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM rpc_requests") == 1);
    }
  }
}

TEST_CASE("concurrent selection writers admit one revision and durably replay both outcomes",
          "[store][model-registry][selection][concurrency][replay]") {
  registry_workspace                          workspace;
  auto                                        owner = open_migrated(workspace.database_path());
  centurion::store::console_repository        consoles(owner);
  centurion::store::model_registry_repository models(owner);
  REQUIRE(consoles
              .create_session({.id_              = "019d0000-0000-7000-8000-000000000850",
                               .owner_principal_ = "centurion:test:owner",
                               .title_           = std::nullopt,
                               .created_at_      = at()})
              .has_value());
  const auto trusted = seed();
  REQUIRE(models.reconcile(std::span{&trusted, 1}).has_value());
  auto first_connection  = centurion::store::database::open({.path_ = workspace.database_path(), .create_ = false});
  auto second_connection = centurion::store::database::open({.path_ = workspace.database_path(), .create_ = false});
  REQUIRE(first_connection.has_value());
  REQUIRE(second_connection.has_value());
  std::barrier             start(3);
  std::atomic<std::size_t> successes{};
  std::atomic<std::size_t> conflicts{};
  const auto               writer = [&](centurion::store::database& connection, std::string selection_id, std::string request_id,
                                        centurion::store::console_model_selection_mode mode) {
    centurion::store::model_registry_repository          repository(connection);
    const centurion::store::rpc_request_identity         rpc{.principal_      = "centurion:test:owner",
                                                             .request_id_     = std::move(request_id),
                                                             .api_version_    = "centurion.v1",
                                                             .service_        = "ConsoleService",
                                                             .method_         = "SelectConsoleModel",
                                                             .request_sha256_ = std::string(digest)};
    const centurion::store::select_console_model_request request{
        .selection_id_       = std::move(selection_id),
        .console_session_id_ = "019d0000-0000-7000-8000-000000000850",
        .expected_revision_  = 1U,
        .mode_               = mode,
        .provider_           = mode == centurion::store::console_model_selection_mode::pinned
                                   ? std::optional<std::string>{trusted.provider_}
                                   : std::nullopt,
        .model_      = mode == centurion::store::console_model_selection_mode::pinned ? std::optional<std::string>{trusted.model_}
                                                                                      : std::nullopt,
        .created_at_ = at(2)};
    start.arrive_and_wait();
    const auto result = repository.select_console_model(request, rpc);
    if (result) {
      successes.fetch_add(1);
    } else if (result.error().code() == centurion::store::error_code::conflict) {
      conflicts.fetch_add(1);
    }
    const auto replayed = repository.select_console_model(request, rpc);
    CHECK(replayed.has_value() == result.has_value());
    if (result && replayed) {
      CHECK(replayed->id_ == result->id_);
    } else if (!result && !replayed) {
      CHECK(replayed.error().message() == result.error().message());
    }
  };
  std::jthread first(writer, std::ref(*first_connection), "019d0000-0000-7000-8000-000000000851",
                     "019d0000-0000-7000-8000-000000000852", centurion::store::console_model_selection_mode::pinned);
  std::jthread second(writer, std::ref(*second_connection), "019d0000-0000-7000-8000-000000000853",
                      "019d0000-0000-7000-8000-000000000854", centurion::store::console_model_selection_mode::automatic);
  start.arrive_and_wait();
  first.join();
  second.join();
  CHECK(successes.load() == 1U);
  CHECK(conflicts.load() == 1U);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM console_model_selections") == 2);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM rpc_requests") == 2);
  auto current = models.current_console_selection("centurion:test:owner", "019d0000-0000-7000-8000-000000000850");
  REQUIRE(current.has_value());
  CHECK(current->revision_ == 2U);
}

TEST_CASE("registry and refresh catalog commit faults preserve the prior projection",
          "[store][model-registry][catalog][fault-matrix][rollback]") {
  registry_workspace                          workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  const auto                                  trusted = seed();
  {
    sqlite_trigger_fault fault(workspace.database_path(), "fault_manifest_revision",
                               R"sql(CREATE TRIGGER fault_manifest_revision BEFORE INSERT ON model_catalog_revisions
                                     BEGIN SELECT RAISE(ABORT, 'injected manifest revision fault'); END)sql");
    CHECK_FALSE(repository.reconcile(std::span{&trusted, 1}).has_value());
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_registry_entries") == 0);
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_catalog_revisions") == 0);
  }
  REQUIRE(repository.reconcile(std::span{&trusted, 1}).has_value());

  const auto succeeded = refresh();
  {
    sqlite_trigger_fault fault(workspace.database_path(), "fault_refresh_revision",
                               R"sql(CREATE TRIGGER fault_refresh_revision BEFORE INSERT ON model_catalog_revisions
                                     BEGIN SELECT RAISE(ABORT, 'injected refresh revision fault'); END)sql");
    CHECK_FALSE(repository.activate_refresh(succeeded).has_value());
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_discovery_snapshots") == 0);
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_route_generations") == 0);
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_catalog_revisions") == 1);
  }
  REQUIRE(repository.activate_refresh(succeeded).has_value());
  auto active = repository.active_generation();
  REQUIRE(active.has_value());
  REQUIRE(active->has_value());
  CHECK((*active)->id_ == succeeded.generation_.id_);

  const centurion::store::model_discovery_snapshot failed{.id_                = "019d0000-0000-7000-8000-000000000899",
                                                          .source_            = centurion::store::model_discovery_source::startup,
                                                          .principal_         = std::nullopt,
                                                          .request_id_        = std::nullopt,
                                                          .status_            = centurion::store::model_discovery_status::failed,
                                                          .failure_class_     = "transport_unavailable",
                                                          .catalog_digest_    = std::nullopt,
                                                          .discovered_count_  = 0,
                                                          .qualified_count_   = 0,
                                                          .unqualified_count_ = 0,
                                                          .started_at_        = at(3),
                                                          .completed_at_      = at(4)};
  {
    sqlite_trigger_fault fault(workspace.database_path(), "fault_failed_refresh_revision",
                               R"sql(CREATE TRIGGER fault_failed_refresh_revision BEFORE INSERT ON model_catalog_revisions
                                     BEGIN SELECT RAISE(ABORT, 'injected failed-refresh revision fault'); END)sql");
    CHECK_FALSE(repository.record_failed_refresh(failed).has_value());
    active = repository.active_generation();
    REQUIRE(active.has_value());
    REQUIRE(active->has_value());
    CHECK((*active)->id_ == succeeded.generation_.id_);
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_discovery_snapshots") == 1);
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_catalog_revisions") == 2);
  }
  REQUIRE(repository.record_failed_refresh(failed).has_value());
  active = repository.active_generation();
  REQUIRE(active.has_value());
  CHECK_FALSE(active->has_value());
  auto stale = repository.explain_model("unknown", "inventory-only");
  REQUIRE(stale.has_value());
  REQUIRE(stale->has_value());
  CHECK((*stale)->entry_.availability_stale_);
  CHECK((*stale)->snapshot_.last_successful_discovery_snapshot_id_ == succeeded.snapshot_.id_);
  CHECK(repository.qualified_routes(succeeded.generation_.id_)->size() == 1U);
}

TEST_CASE("catalog union retains exact inventory and durable revision replay across failure",
          "[store][model-registry][catalog]") {
  registry_workspace                          workspace;
  auto                                        database = open_migrated(workspace.database_path());
  std::vector<std::uint64_t>                  notified_sequences;
  centurion::store::model_registry_repository repository(database,
                                                         [&](std::uint64_t sequence) { notified_sequences.push_back(sequence); });
  auto                                        trusted = seed();
  REQUIRE(repository.reconcile(std::span{&trusted, 1}).has_value());
  CHECK(notified_sequences == std::vector<std::uint64_t>{1U});
  REQUIRE(repository.reconcile(std::span{&trusted, 1}).has_value());
  CHECK(notified_sequences == std::vector<std::uint64_t>{1U});
  auto succeeded = refresh();
  REQUIRE(repository.activate_refresh(succeeded).has_value());
  CHECK(notified_sequences == std::vector<std::uint64_t>{1U, 2U});
  auto compatible =
      repository.compatible_routes(succeeded.generation_.id_, {.tools_required_            = true,
                                                               .context_tokens_            = 1'024U,
                                                               .output_tokens_             = 512U,
                                                               .allowed_endpoint_adapters_ = {"openai-chat-completions-v1"},
                                                               .pinned_provider_           = std::nullopt,
                                                               .pinned_model_              = std::nullopt});
  REQUIRE(compatible.has_value());
  REQUIRE(compatible->size() == 1U);
  CHECK(compatible->front().provider_ == "openai");
  auto page = repository.catalog(1U);
  REQUIRE(page.has_value());
  CHECK(page->entries_.size() == 1U);
  REQUIRE(page->next_page_token_.has_value());
  const auto& projected = page->entries_.front();
  CHECK(projected.model_family_ == trusted.model_family_);
  CHECK(projected.chat_support_status_ == centurion::store::model_chat_support::supported);
  CHECK(projected.interaction_mode_ == centurion::store::model_interaction_mode::text_chat);
  CHECK(projected.streaming_review_ == centurion::store::model_capability_review::supported);
  CHECK(projected.tool_calls_review_ == centurion::store::model_capability_review::supported);
  CHECK(projected.structured_output_review_ == centurion::store::model_capability_review::not_reviewed);
  CHECK(projected.context_limit_ == trusted.context_limit_);
  CHECK(projected.output_limit_ == trusted.output_limit_);
  CHECK(projected.priority_ == trusted.priority_);
  CHECK(projected.selection_eligible_);
  CHECK(projected.selection_reason_ == "selectable");
  CHECK(projected.registry_generation_ == trusted.registry_generation_);
  CHECK(projected.registry_entry_version_ == trusted.entry_version_);
  CHECK(projected.discovery_provider_ == trusted.provider_);
  CHECK(projected.discovery_model_ == trusted.model_);
  CHECK(projected.discovery_qualification_status_ == centurion::store::model_qualification_status::qualified);
  CHECK(projected.discovery_qualification_reason_ == "registry_match");
  CHECK(projected.route_generation_id_ == succeeded.generation_.id_);
  CHECK(projected.qualification_hash_ == digest);
  CHECK_FALSE(repository.catalog(1U, *page->next_page_token_, "unknown").has_value());
  auto second = repository.catalog(1U, *page->next_page_token_);
  REQUIRE(second.has_value());
  CHECK(second->entries_.size() == 1U);
  auto inventory = repository.explain_model("unknown", "inventory-only");
  REQUIRE(inventory.has_value());
  REQUIRE(inventory->has_value());
  CHECK((*inventory)->entry_.state_ == centurion::store::model_catalog_state::inventory_only);
  CHECK_FALSE((*inventory)->entry_.selection_eligible_);
  CHECK((*inventory)->entry_.selection_reason_ == "inventory_only");
  CHECK_FALSE((*inventory)->entry_.model_family_.has_value());
  CHECK_FALSE((*inventory)->entry_.streaming_review_.has_value());
  CHECK((*inventory)->snapshot_.catalog_revision_ == 2U);
  CHECK((*inventory)->snapshot_.catalog_source_ == centurion::store::model_catalog_revision_source::refresh_succeeded);
  CHECK((*inventory)->snapshot_.refresh_revision_ == 2U);
  CHECK((*inventory)->snapshot_.refresh_outcome_ == centurion::store::model_catalog_revision_source::refresh_succeeded);
  CHECK((*inventory)->snapshot_.catalog_discovery_snapshot_id_ == succeeded.snapshot_.id_);
  CHECK((*inventory)->snapshot_.refresh_discovery_snapshot_id_ == succeeded.snapshot_.id_);
  CHECK((*inventory)->snapshot_.last_successful_discovery_snapshot_id_ == succeeded.snapshot_.id_);
  CHECK((*inventory)->snapshot_.readiness_state_ == "executable_generation");
  CHECK((*inventory)->snapshot_.readiness_reason_ == "refresh_succeeded");

  const auto replacement = refresh("2");
  REQUIRE(repository.activate_refresh(replacement).has_value());
  CHECK(notified_sequences == std::vector<std::uint64_t>{1U, 2U, 3U});
  auto replaced_page = repository.catalog(256U);
  REQUIRE(replaced_page.has_value());
  CHECK(replaced_page->entries_.size() == 2U);

  const centurion::store::model_discovery_snapshot failed{.id_                = "019d0000-0000-7000-8000-000000000898",
                                                          .source_            = centurion::store::model_discovery_source::startup,
                                                          .principal_         = std::nullopt,
                                                          .request_id_        = std::nullopt,
                                                          .status_            = centurion::store::model_discovery_status::failed,
                                                          .failure_class_     = "transport_unavailable",
                                                          .catalog_digest_    = std::nullopt,
                                                          .discovered_count_  = 0,
                                                          .qualified_count_   = 0,
                                                          .unqualified_count_ = 0,
                                                          .started_at_        = at(3),
                                                          .completed_at_      = at(4)};
  REQUIRE(repository.record_failed_refresh(failed).has_value());
  CHECK(notified_sequences == std::vector<std::uint64_t>{1U, 2U, 3U, 4U});
  auto stale = repository.explain_model("unknown", "inventory-only");
  REQUIRE(stale.has_value());
  REQUIRE(stale->has_value());
  CHECK((*stale)->entry_.availability_stale_);
  CHECK((*stale)->snapshot_.catalog_revision_ == 4U);
  CHECK((*stale)->snapshot_.catalog_source_ == centurion::store::model_catalog_revision_source::refresh_failed);
  CHECK((*stale)->snapshot_.catalog_discovery_snapshot_id_ == failed.id_);
  CHECK((*stale)->snapshot_.refresh_revision_ == 4U);
  CHECK((*stale)->snapshot_.refresh_outcome_ == centurion::store::model_catalog_revision_source::refresh_failed);
  CHECK((*stale)->snapshot_.refresh_discovery_snapshot_id_ == failed.id_);
  CHECK((*stale)->snapshot_.last_successful_discovery_snapshot_id_ == replacement.snapshot_.id_);
  CHECK((*stale)->snapshot_.readiness_state_ == "refresh_failed");
  CHECK((*stale)->snapshot_.readiness_reason_ == "transport_unavailable");
  auto stale_page = repository.catalog(1U);
  REQUIRE(stale_page.has_value());
  REQUIRE(stale_page->next_page_token_.has_value());
  CHECK(stale_page->snapshot_.refresh_outcome_ == centurion::store::model_catalog_revision_source::refresh_failed);
  CHECK(stale_page->snapshot_.refresh_revision_ == 4U);
  CHECK(stale_page->snapshot_.catalog_revision_ == 4U);
  auto revisions = repository.catalog_revisions_after(0U, 10U);
  REQUIRE(revisions.has_value());
  REQUIRE(revisions->size() == 4U);
  CHECK(revisions->at(0).source_ == centurion::store::model_catalog_revision_source::manifest_reconciled);
  CHECK(revisions->at(1).source_ == centurion::store::model_catalog_revision_source::refresh_succeeded);
  CHECK(revisions->at(2).source_ == centurion::store::model_catalog_revision_source::refresh_succeeded);
  CHECK(revisions->at(3).source_ == centurion::store::model_catalog_revision_source::refresh_failed);
  CHECK(std::ranges::equal(notified_sequences, *revisions, {}, std::identity{},
                           &centurion::store::model_catalog_revision::sequence_));

  auto manifest_replacement                 = trusted;
  manifest_replacement.id_                  = "019d0000-0000-7000-8000-000000000899";
  manifest_replacement.model_               = "gpt-5.4";
  manifest_replacement.registry_generation_ = "centurion-2";
  manifest_replacement.seed_digest_         = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
  manifest_replacement.created_at_          = at(5);
  REQUIRE(repository.reconcile(std::span{&manifest_replacement, 1}).has_value());
  CHECK(notified_sequences == std::vector<std::uint64_t>{1U, 2U, 3U, 4U, 5U});
  auto after_manifest = repository.catalog(256U);
  REQUIRE(after_manifest.has_value());
  CHECK(after_manifest->snapshot_.catalog_revision_ == 5U);
  CHECK(after_manifest->snapshot_.catalog_source_ == centurion::store::model_catalog_revision_source::manifest_reconciled);
  CHECK_FALSE(after_manifest->snapshot_.catalog_discovery_snapshot_id_.has_value());
  CHECK(after_manifest->snapshot_.refresh_revision_ == 4U);
  CHECK(after_manifest->snapshot_.refresh_outcome_ == centurion::store::model_catalog_revision_source::refresh_failed);
  CHECK(after_manifest->snapshot_.refresh_discovery_snapshot_id_ == failed.id_);
  CHECK(after_manifest->snapshot_.last_successful_discovery_snapshot_id_ == replacement.snapshot_.id_);
  CHECK(after_manifest->snapshot_.readiness_state_ == "manifest_changed");
  CHECK(after_manifest->snapshot_.readiness_reason_ == "reviewed_manifest_reconciled");
  auto manifest_explain = repository.explain_model("openai", "gpt-5.4-mini");
  REQUIRE(manifest_explain.has_value());
  REQUIRE(manifest_explain->has_value());
  CHECK((*manifest_explain)->entry_.state_ == centurion::store::model_catalog_state::retired);
  CHECK((*manifest_explain)->snapshot_.catalog_revision_ == after_manifest->snapshot_.catalog_revision_);
  CHECK((*manifest_explain)->snapshot_.catalog_source_ == after_manifest->snapshot_.catalog_source_);
  CHECK((*manifest_explain)->snapshot_.catalog_discovery_snapshot_id_ ==
        after_manifest->snapshot_.catalog_discovery_snapshot_id_);
  CHECK((*manifest_explain)->snapshot_.refresh_revision_ == after_manifest->snapshot_.refresh_revision_);
  CHECK((*manifest_explain)->snapshot_.refresh_outcome_ == after_manifest->snapshot_.refresh_outcome_);
  CHECK((*manifest_explain)->snapshot_.refresh_discovery_snapshot_id_ ==
        after_manifest->snapshot_.refresh_discovery_snapshot_id_);
  CHECK((*manifest_explain)->snapshot_.last_successful_discovery_snapshot_id_ ==
        after_manifest->snapshot_.last_successful_discovery_snapshot_id_);
  CHECK((*manifest_explain)->snapshot_.readiness_state_ == after_manifest->snapshot_.readiness_state_);
  CHECK((*manifest_explain)->snapshot_.readiness_reason_ == after_manifest->snapshot_.readiness_reason_);
  CHECK(std::ranges::all_of(after_manifest->entries_, &centurion::store::model_catalog_entry::availability_stale_));
  CHECK(std::ranges::any_of(after_manifest->entries_, [](const auto& entry) {
    return entry.provider_ == "openai" && entry.model_ == "gpt-5.4-mini" &&
           entry.state_ == centurion::store::model_catalog_state::retired;
  }));
  auto retired_only = repository.catalog(256U, std::nullopt, std::nullopt, centurion::store::model_catalog_state::retired);
  REQUIRE(retired_only.has_value());
  REQUIRE(retired_only->entries_.size() == 1U);
  CHECK(retired_only->entries_.front().model_ == "gpt-5.4-mini");
  CHECK_FALSE(repository.catalog(1U, *stale_page->next_page_token_).has_value());
}

TEST_CASE("exact pins survive registry generations while turns freeze the executing entry",
          "[store][model-registry][selection][generation][routing-snapshot][restart]") {
  registry_workspace                          workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::workflow_repository       workflows(database);
  centurion::store::console_repository        consoles(database);
  centurion::store::model_registry_repository models(database);
  REQUIRE(workflows.insert_definition(interactive_definition()).has_value());
  REQUIRE(consoles
              .create_session({.id_              = "019d0000-0000-7000-8000-000000000850",
                               .owner_principal_ = "centurion:test:owner",
                               .title_           = std::nullopt,
                               .created_at_      = at()})
              .has_value());
  const auto first_entry = seed();
  REQUIRE(models.reconcile(std::span{&first_entry, 1}).has_value());
  const auto first_refresh = refresh("1");
  REQUIRE(models.activate_refresh(first_refresh).has_value());
  const centurion::store::rpc_request_identity         select_rpc{.principal_      = "centurion:test:owner",
                                                                  .request_id_     = "019d0000-0000-7000-8000-000000000851",
                                                                  .api_version_    = "centurion.v1",
                                                                  .service_        = "ConsoleService",
                                                                  .method_         = "SelectConsoleModel",
                                                                  .request_sha256_ = std::string(digest)};
  const centurion::store::select_console_model_request pin{.selection_id_       = "019d0000-0000-7000-8000-000000000852",
                                                           .console_session_id_ = "019d0000-0000-7000-8000-000000000850",
                                                           .expected_revision_  = 1U,
                                                           .mode_       = centurion::store::console_model_selection_mode::pinned,
                                                           .provider_   = first_entry.provider_,
                                                           .model_      = first_entry.model_,
                                                           .created_at_ = at(2)};
  const auto                                           selected = models.select_console_model(pin, select_rpc);
  REQUIRE(selected.has_value());
  CHECK(selected->selected_registry_entry_id_ == first_entry.id_);

  auto replacement                 = first_entry;
  replacement.id_                  = "019d0000-0000-7000-8000-000000000853";
  replacement.registry_generation_ = "centurion-2";
  replacement.entry_version_       = "2";
  replacement.seed_digest_         = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
  replacement.created_at_          = at(3);
  REQUIRE(models.reconcile(std::span{&replacement, 1}).has_value());
  auto second_refresh                               = refresh("2");
  second_refresh.generation_.registry_generation_   = replacement.registry_generation_;
  second_refresh.routes_.front().registry_entry_id_ = replacement.id_;
  REQUIRE(models.activate_refresh(second_refresh).has_value());
  auto candidates =
      models.compatible_routes(second_refresh.generation_.id_, {.tools_required_            = false,
                                                                .context_tokens_            = 1'024U,
                                                                .output_tokens_             = 512U,
                                                                .allowed_endpoint_adapters_ = {"openai-chat-completions-v1"},
                                                                .pinned_provider_           = first_entry.provider_,
                                                                .pinned_model_              = first_entry.model_});
  REQUIRE(candidates.has_value());
  REQUIRE(candidates->size() == 1U);
  CHECK(candidates->front().registry_entry_id_ == replacement.id_);

  auto admission = turn_admission(pin.console_session_id_, "019d0000-0000-7000-8000-000000000854",
                                  "019d0000-0000-7000-8000-000000000855", "019d0000-0000-7000-8000-000000000856", 4);
  centurion::store::console_turn_routing_snapshot snapshot{
      .id_                     = "019d0000-0000-7000-8000-000000000857",
      .turn_id_                = admission.turn_id_,
      .selection_id_           = selected->id_,
      .selection_revision_     = selected->revision_,
      .selection_mode_         = selected->mode_,
      .route_generation_id_    = second_refresh.generation_.id_,
      .routing_policy_version_ = "interactive-v1",
      .candidate_set_digest_   = centurion::store::console_turn_route_candidate_set_digest(*candidates),
      .created_at_             = at(4),
      .candidates_             = *candidates};
  REQUIRE(consoles.admit_turn(admission, submit_identity("019d0000-0000-7000-8000-000000000858"), &snapshot).has_value());
  REQUIRE(database.close().has_value());
  auto                                        restarted_database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository restarted(restarted_database);
  const auto durable_selection = restarted.current_console_selection("centurion:test:owner", pin.console_session_id_);
  REQUIRE(durable_selection.has_value());
  CHECK(durable_selection->selected_registry_entry_id_ == first_entry.id_);
  const auto durable_snapshot = restarted.turn_routing_snapshot(admission.turn_id_);
  REQUIRE(durable_snapshot.has_value());
  REQUIRE(durable_snapshot->has_value());
  REQUIRE((**durable_snapshot).candidates_.size() == 1U);
  CHECK((**durable_snapshot).candidates_.front().registry_entry_id_ == replacement.id_);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_registry_entries") == 2);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_catalog_revisions") == 4);
  CHECK(
      raw_sql_is_rejected(workspace.database_path(),
                          "UPDATE console_model_selections SET revision = 99 WHERE id = '019d0000-0000-7000-8000-000000000852'"));
  CHECK(raw_sql_is_rejected(workspace.database_path(),
                            "DELETE FROM console_model_selections WHERE id = '019d0000-0000-7000-8000-000000000852'"));
  CHECK(raw_sql_is_rejected(workspace.database_path(),
                            "UPDATE console_turn_routing_snapshots SET routing_policy_version = 'forged' WHERE id = "
                            "'019d0000-0000-7000-8000-000000000857'"));
  CHECK(raw_sql_is_rejected(workspace.database_path(),
                            "DELETE FROM console_turn_routing_snapshots WHERE id = '019d0000-0000-7000-8000-000000000857'"));
  CHECK(raw_sql_is_rejected(workspace.database_path(),
                            "UPDATE console_turn_route_candidates SET qualification_hash = '"
                            "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc' WHERE routing_snapshot_id = "
                            "'019d0000-0000-7000-8000-000000000857'"));
  CHECK(raw_sql_is_rejected(workspace.database_path(), "DELETE FROM model_catalog_revisions WHERE sequence = 4"));
}

TEST_CASE("turn routing snapshots persist complete same-console selection and qualified parent lineage",
          "[store][model-registry][routing-snapshot]") {
  registry_workspace                          workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::workflow_repository       workflows(database);
  centurion::store::console_repository        consoles(database);
  centurion::store::model_registry_repository models(database);
  REQUIRE(workflows.insert_definition(interactive_definition()).has_value());

  const auto create_console = [&](std::string id, std::int64_t offset) {
    return consoles.create_session(
        {.id_ = std::move(id), .owner_principal_ = "centurion:test:owner", .title_ = std::nullopt, .created_at_ = at(offset)});
  };
  REQUIRE(create_console("019d0000-0000-7000-8000-000000000850", 1).has_value());
  REQUIRE(create_console("019d0000-0000-7000-8000-000000000851", 2).has_value());

  const auto trusted                    = seed();
  auto       fallback                   = trusted;
  fallback.id_                          = "019d0000-0000-7000-8000-000000000802";
  fallback.model_                       = "gpt-5.4";
  fallback.priority_                    = 20U;
  fallback.seed_digest_                 = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
  const auto reviewed                   = std::array{trusted, fallback};
  auto       succeeded                  = refresh();
  succeeded.snapshot_.discovered_count_ = 3U;
  succeeded.snapshot_.qualified_count_  = 2U;
  succeeded.entries_.push_back({.snapshot_id_          = succeeded.snapshot_.id_,
                                .ordinal_              = 3U,
                                .provider_             = "openai",
                                .model_                = "gpt-5.4",
                                .qualification_status_ = centurion::store::model_qualification_status::qualified,
                                .qualification_reason_ = "registry_match"});
  succeeded.routes_.push_back({.generation_id_           = succeeded.generation_.id_,
                               .ordinal_                 = 2U,
                               .registry_entry_id_       = fallback.id_,
                               .discovery_entry_ordinal_ = 3U,
                               .provider_                = fallback.provider_,
                               .model_                   = fallback.model_,
                               .endpoint_adapter_        = fallback.endpoint_adapter_,
                               .qualification_hash_      = std::string(digest)});
  REQUIRE(models.reconcile(reviewed).has_value());
  REQUIRE(models.activate_refresh(succeeded).has_value());
  auto selection = models.current_console_selection("centurion:test:owner", "019d0000-0000-7000-8000-000000000850");
  REQUIRE(selection.has_value());
  auto candidates =
      models.compatible_routes(succeeded.generation_.id_, {.tools_required_            = false,
                                                           .context_tokens_            = 1'024U,
                                                           .output_tokens_             = 512U,
                                                           .allowed_endpoint_adapters_ = {"openai-chat-completions-v1"},
                                                           .pinned_provider_           = std::nullopt,
                                                           .pinned_model_              = std::nullopt});
  REQUIRE(candidates.has_value());
  REQUIRE(candidates->size() == 2U);

  auto admitted = turn_admission("019d0000-0000-7000-8000-000000000850", "019d0000-0000-7000-8000-000000000860",
                                 "019d0000-0000-7000-8000-000000000861", "019d0000-0000-7000-8000-000000000862", 3);
  centurion::store::console_turn_routing_snapshot snapshot{
      .id_                     = "019d0000-0000-7000-8000-000000000864",
      .turn_id_                = admitted.turn_id_,
      .selection_id_           = selection->id_,
      .selection_revision_     = selection->revision_,
      .selection_mode_         = selection->mode_,
      .route_generation_id_    = succeeded.generation_.id_,
      .routing_policy_version_ = "interactive-v1",
      .candidate_set_digest_   = centurion::store::console_turn_route_candidate_set_digest(*candidates),
      .created_at_             = at(4),
      .candidates_             = *candidates};
  auto mismatched_digest                  = snapshot;
  mismatched_digest.candidate_set_digest_ = std::string(digest);
  const auto submit                       = submit_identity("019d0000-0000-7000-8000-000000000863");
  CHECK_FALSE(consoles.admit_turn(admitted, submit, &mismatched_digest).has_value());
  auto absent_after_rollback = consoles.replay_turn(submit, admitted.input_entry_.console_session_id_);
  REQUIRE(absent_after_rollback.has_value());
  CHECK_FALSE(absent_after_rollback->has_value());
  constexpr auto routing_faults = std::array{
      std::pair{"fault_routing_snapshot",
                R"sql(CREATE TRIGGER fault_routing_snapshot BEFORE INSERT ON console_turn_routing_snapshots
                      BEGIN SELECT RAISE(ABORT, 'injected routing snapshot fault'); END)sql"},
      std::pair{"fault_routing_candidate",
                R"sql(CREATE TRIGGER fault_routing_candidate BEFORE INSERT ON console_turn_route_candidates
                      BEGIN SELECT RAISE(ABORT, 'injected routing candidate fault'); END)sql"},
  };
  for (const auto& [name, sql] : routing_faults) {
    DYNAMIC_SECTION(name) {
      sqlite_trigger_fault fault(workspace.database_path(), name, sql);
      CHECK_FALSE(consoles.admit_turn(admitted, submit, &snapshot).has_value());
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM rpc_requests") == 0);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM console_entries") == 0);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM workflow_runs") == 0);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM console_turns") == 0);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM console_turn_routing_snapshots") == 0);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM console_turn_route_candidates") == 0);
    }
  }
  REQUIRE(consoles.admit_turn(admitted, submit, &snapshot).has_value());
  auto persisted = models.turn_routing_snapshot(admitted.turn_id_);
  REQUIRE(persisted.has_value());
  REQUIRE(persisted->has_value());
  CHECK((**persisted).selection_id_ == selection->id_);
  CHECK((**persisted).route_generation_id_ == succeeded.generation_.id_);
  REQUIRE((**persisted).candidates_.size() == 2U);
  CHECK((**persisted).candidates_.front().registry_entry_id_ == trusted.id_);
  CHECK((**persisted).candidates_.front().discovery_snapshot_id_ == succeeded.snapshot_.id_);
  CHECK((**persisted).candidate_set_digest_ == snapshot.candidate_set_digest_);

  const centurion::store::rpc_request_identity         select_rpc{.principal_      = "centurion:test:owner",
                                                                  .request_id_     = "019d0000-0000-7000-8000-00000000086c",
                                                                  .api_version_    = "centurion.v1",
                                                                  .service_        = "ConsoleService",
                                                                  .method_         = "SelectConsoleModel",
                                                                  .request_sha256_ = std::string(digest)};
  const centurion::store::select_console_model_request pin{.selection_id_       = "019d0000-0000-7000-8000-00000000086d",
                                                           .console_session_id_ = "019d0000-0000-7000-8000-000000000850",
                                                           .expected_revision_  = 1U,
                                                           .mode_       = centurion::store::console_model_selection_mode::pinned,
                                                           .provider_   = trusted.provider_,
                                                           .model_      = trusted.model_,
                                                           .created_at_ = at(5)};
  REQUIRE(models.select_console_model(pin, select_rpc).has_value());
  const centurion::store::model_catalog_explain_context explain_context{.console_session_id_     = pin.console_session_id_,
                                                                        .principal_              = "centurion:test:owner",
                                                                        .include_historical_use_ = true,
                                                                        .historical_use_limit_   = 4U};
  auto explained = models.explain_model(trusted.provider_, trusted.model_, explain_context);
  REQUIRE(explained.has_value());
  REQUIRE(explained->has_value());
  CHECK((**explained).entry_.selected_in_console_);
  CHECK((**explained).entry_.console_selection_mode_ == centurion::store::console_model_selection_mode::pinned);
  CHECK((**explained).entry_.console_selection_revision_ == 2U);
  REQUIRE((**explained).entry_.historical_frozen_uses_.size() == 1U);
  CHECK((**explained).entry_.historical_frozen_uses_.front().turn_id_ == admitted.turn_id_);
  CHECK((**explained).entry_.historical_frozen_uses_.front().registry_entry_id_ == trusted.id_);
  CHECK((**explained).entry_.historical_frozen_uses_.front().discovery_snapshot_id_ == succeeded.snapshot_.id_);
  CHECK((**explained).entry_.historical_frozen_uses_.front().qualification_hash_ == digest);
  CHECK((**explained).snapshot_.catalog_revision_ == 2U);
  CHECK((**explained).snapshot_.catalog_source_ == centurion::store::model_catalog_revision_source::refresh_succeeded);
  CHECK((**explained).snapshot_.catalog_discovery_snapshot_id_ == succeeded.snapshot_.id_);
  CHECK((**explained).snapshot_.refresh_revision_ == 2U);
  CHECK((**explained).snapshot_.refresh_outcome_ == centurion::store::model_catalog_revision_source::refresh_succeeded);
  CHECK((**explained).snapshot_.refresh_discovery_snapshot_id_ == succeeded.snapshot_.id_);
  CHECK((**explained).snapshot_.last_successful_discovery_snapshot_id_ == succeeded.snapshot_.id_);
  CHECK((**explained).snapshot_.readiness_state_ == "executable_generation");
  CHECK((**explained).snapshot_.readiness_reason_ == "refresh_succeeded");
  auto unauthorized_context       = explain_context;
  unauthorized_context.principal_ = "centurion:test:other";
  auto unauthorized_explain       = models.explain_model(trusted.provider_, trusted.model_, unauthorized_context);
  REQUIRE_FALSE(unauthorized_explain.has_value());
  CHECK(unauthorized_explain.error().code() == centurion::store::error_code::not_found);
  auto unauthorized_unknown = models.explain_model("secret-provider", "secret-model", unauthorized_context);
  REQUIRE_FALSE(unauthorized_unknown.has_value());
  CHECK(unauthorized_unknown.error().code() == unauthorized_explain.error().code());
  CHECK(unauthorized_unknown.error().message() == unauthorized_explain.error().message());
  auto missing_context                = explain_context;
  missing_context.console_session_id_ = "019d0000-0000-7000-8000-000000000899";
  auto missing_explain                = models.explain_model(trusted.provider_, trusted.model_, missing_context);
  REQUIRE_FALSE(missing_explain.has_value());
  CHECK(missing_explain.error().code() == unauthorized_explain.error().code());
  CHECK(missing_explain.error().message() == unauthorized_explain.error().message());

  auto other_turn = turn_admission("019d0000-0000-7000-8000-000000000851", "019d0000-0000-7000-8000-000000000865",
                                   "019d0000-0000-7000-8000-000000000866", "019d0000-0000-7000-8000-000000000867", 5);
  REQUIRE(consoles.admit_turn(other_turn, submit_identity("019d0000-0000-7000-8000-000000000868")).has_value());
  auto other_selection = models.current_console_selection("centurion:test:owner", "019d0000-0000-7000-8000-000000000851");
  REQUIRE(other_selection.has_value());
  snapshot.id_                 = "019d0000-0000-7000-8000-000000000869";
  snapshot.turn_id_            = other_turn.turn_id_;
  snapshot.selection_id_       = other_selection->id_;
  snapshot.selection_revision_ = other_selection->revision_;
  std::ranges::reverse(snapshot.candidates_);
  snapshot.candidate_set_digest_ = centurion::store::console_turn_route_candidate_set_digest(snapshot.candidates_);
  CHECK_FALSE(models.create_turn_routing_snapshot(snapshot).has_value());
  CHECK_FALSE(models.turn_routing_snapshot(other_turn.turn_id_)->has_value());

  auto newer                        = refresh("2");
  newer.snapshot_.discovered_count_ = 3U;
  newer.snapshot_.qualified_count_  = 2U;
  newer.entries_.push_back({.snapshot_id_          = newer.snapshot_.id_,
                            .ordinal_              = 3U,
                            .provider_             = "openai",
                            .model_                = "gpt-5.4",
                            .qualification_status_ = centurion::store::model_qualification_status::qualified,
                            .qualification_reason_ = "registry_match"});
  newer.routes_.push_back({.generation_id_           = newer.generation_.id_,
                           .ordinal_                 = 2U,
                           .registry_entry_id_       = fallback.id_,
                           .discovery_entry_ordinal_ = 3U,
                           .provider_                = fallback.provider_,
                           .model_                   = fallback.model_,
                           .endpoint_adapter_        = fallback.endpoint_adapter_,
                           .qualification_hash_      = std::string(digest)});
  REQUIRE(models.activate_refresh(newer).has_value());
  snapshot.id_                   = "019d0000-0000-7000-8000-00000000086a";
  snapshot.route_generation_id_  = succeeded.generation_.id_;
  snapshot.candidates_           = *candidates;
  snapshot.candidate_set_digest_ = centurion::store::console_turn_route_candidate_set_digest(snapshot.candidates_);
  CHECK_FALSE(models.create_turn_routing_snapshot(snapshot).has_value());
  CHECK_FALSE(models.turn_routing_snapshot(other_turn.turn_id_)->has_value());

  auto newer_candidates =
      models.compatible_routes(newer.generation_.id_, {.tools_required_            = false,
                                                       .context_tokens_            = 1'024U,
                                                       .output_tokens_             = 512U,
                                                       .allowed_endpoint_adapters_ = {"openai-chat-completions-v1"},
                                                       .pinned_provider_           = std::nullopt,
                                                       .pinned_model_              = std::nullopt});
  REQUIRE(newer_candidates.has_value());
  REQUIRE(newer_candidates->size() == 2U);
  auto replacement = reviewed;
  for (std::size_t index = 0; index < replacement.size(); ++index) {
    replacement[index].id_                  = std::format("019d0000-0000-7000-8000-00000000087{}", index);
    replacement[index].registry_generation_ = "centurion-2";
    replacement[index].entry_version_       = "2";
    replacement[index].seed_digest_         = "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
    replacement[index].created_at_          = at(8);
  }
  REQUIRE(models.reconcile(replacement).has_value());
  snapshot.id_                   = "019d0000-0000-7000-8000-00000000086b";
  snapshot.route_generation_id_  = newer.generation_.id_;
  snapshot.candidates_           = *newer_candidates;
  snapshot.candidate_set_digest_ = centurion::store::console_turn_route_candidate_set_digest(snapshot.candidates_);
  CHECK_FALSE(models.create_turn_routing_snapshot(snapshot).has_value());
  CHECK_FALSE(models.turn_routing_snapshot(other_turn.turn_id_)->has_value());

  auto unsupported                 = seed();
  unsupported.id_                  = "019d0000-0000-7000-8000-000000000880";
  unsupported.model_               = "image-only";
  unsupported.registry_generation_ = "centurion-3";
  unsupported.chat_support_status_ = centurion::store::model_chat_support::unsupported;
  unsupported.seed_digest_         = "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
  unsupported.created_at_          = at(9);
  REQUIRE(models.reconcile(std::span{&unsupported, 1}).has_value());
  auto unsupported_refresh                               = refresh("3");
  unsupported_refresh.generation_.registry_generation_   = unsupported.registry_generation_;
  unsupported_refresh.entries_.front().model_            = unsupported.model_;
  unsupported_refresh.routes_.front().registry_entry_id_ = unsupported.id_;
  unsupported_refresh.routes_.front().model_             = unsupported.model_;
  CHECK_FALSE(models.activate_refresh(unsupported_refresh).has_value());
}

TEST_CASE("routing candidate digest binds every field and exact order", "[store][model-registry][routing-snapshot]") {
  auto first  = centurion::store::console_turn_route_candidate{.ordinal_                 = 1,
                                                               .qualified_generation_id_ = "019d0000-0000-7000-8000-000000000821",
                                                               .qualified_route_ordinal_ = 1,
                                                               .registry_entry_id_       = "019d0000-0000-7000-8000-000000000801",
                                                               .provider_                = "openai",
                                                               .model_                   = "gpt-5.4-mini",
                                                               .endpoint_adapter_        = "openai-chat-completions-v1",
                                                               .registry_entry_version_  = "1",
                                                               .registry_generation_     = "centurion-1",
                                                               .discovery_snapshot_id_   = "019d0000-0000-7000-8000-000000000811",
                                                               .qualification_hash_      = std::string(digest)};
  auto second = first;
  second.ordinal_                 = 2;
  second.model_                   = "gpt-5.4";
  auto       candidates           = std::vector{first, second};
  const auto frozen               = centurion::store::console_turn_route_candidate_set_digest(candidates);
  candidates[1].endpoint_adapter_ = "anthropic-via-openai-chat-completions-v1";
  CHECK(centurion::store::console_turn_route_candidate_set_digest(candidates) != frozen);
  candidates[1] = second;
  std::ranges::reverse(candidates);
  CHECK(centurion::store::console_turn_route_candidate_set_digest(candidates) != frozen);
}

TEST_CASE("migration 0015 downgrade and re-upgrade preserve populated qualified children",
          "[store][model-registry][migration][populated]") {
  registry_workspace                          workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  auto                                        trusted = seed();
  trusted.structured_output_                          = true;
  trusted.structured_output_review_                   = centurion::store::model_capability_review::supported;
  auto unsupported                                    = trusted;
  unsupported.id_                                     = "019d0000-0000-7000-8000-000000000802";
  unsupported.model_                                  = "gpt-5.4-reviewed-unsupported";
  unsupported.streaming_chat_                         = false;
  unsupported.tool_calls_                             = false;
  unsupported.structured_output_                      = false;
  unsupported.streaming_review_                       = centurion::store::model_capability_review::unsupported;
  unsupported.tool_calls_review_                      = centurion::store::model_capability_review::unsupported;
  unsupported.structured_output_review_               = centurion::store::model_capability_review::unsupported;
  unsupported.seed_digest_                            = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
  const auto reviewed                                 = std::array{trusted, unsupported};
  const auto succeeded                                = refresh();
  REQUIRE(repository.reconcile(reviewed).has_value());
  REQUIRE(repository.activate_refresh(succeeded).has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations->revert(database) == 32);
  REQUIRE(**migrations->revert(database) == 31);
  REQUIRE(**migrations->revert(database) == 30);
  REQUIRE(**migrations->revert(database) == 29);
  REQUIRE(**migrations->revert(database) == 28);
  REQUIRE(**migrations->revert(database) == 27);
  REQUIRE(**migrations->revert(database) == 26);
  REQUIRE(**migrations->revert(database) == 25);
  REQUIRE(**migrations->revert(database) == 24);
  REQUIRE(**migrations->revert(database) == 23);
  REQUIRE(**migrations->revert(database) == 22);
  REQUIRE(**migrations->revert(database) == 21);
  REQUIRE(**migrations->revert(database) == 20);
  REQUIRE(**migrations->revert(database) == 19);
  auto reverted_checkpoint_authority = migrations->revert(database);
  REQUIRE(reverted_checkpoint_authority.has_value());
  REQUIRE(reverted_checkpoint_authority->has_value());
  CHECK(**reverted_checkpoint_authority == 18);
  auto reverted_admission_lineage = migrations->revert(database);
  REQUIRE(reverted_admission_lineage.has_value());
  REQUIRE(reverted_admission_lineage->has_value());
  CHECK(**reverted_admission_lineage == 17);

  auto reverted_generalized = migrations->revert(database);
  REQUIRE(reverted_generalized.has_value());
  REQUIRE(reverted_generalized->has_value());
  CHECK(**reverted_generalized == 16);
  auto reverted = migrations->revert(database);
  INFO((reverted && reverted->has_value() ? std::string{}
        : reverted                        ? "nothing reverted"
                                          : std::string(reverted.error().message())));
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  CHECK(**reverted == 15);
  auto retained = repository.qualified_routes(succeeded.generation_.id_);
  REQUIRE(retained.has_value());
  CHECK(retained->size() == 1U);
  CHECK(scalar(workspace.database_path(), "SELECT streaming_chat FROM model_registry_entries WHERE model = 'gpt-5.4-mini'") == 1);
  CHECK(scalar(workspace.database_path(), "SELECT tool_calls FROM model_registry_entries WHERE model = 'gpt-5.4-mini'") == 1);
  CHECK(scalar(workspace.database_path(), "SELECT structured_output FROM model_registry_entries WHERE model = 'gpt-5.4-mini'") ==
        1);
  CHECK(scalar(workspace.database_path(),
               "SELECT streaming_chat FROM model_registry_entries WHERE model = 'gpt-5.4-reviewed-unsupported'") == 0);
  CHECK(scalar(workspace.database_path(),
               "SELECT tool_calls FROM model_registry_entries WHERE model = 'gpt-5.4-reviewed-unsupported'") == 0);
  CHECK(scalar(workspace.database_path(),
               "SELECT structured_output FROM model_registry_entries WHERE model = 'gpt-5.4-reviewed-unsupported'") == 0);
  auto reapplied = migrations->run(database);
  INFO((reapplied ? std::string{} : std::string(reapplied.error().message())));
  REQUIRE(reapplied.has_value());
  CHECK(*reapplied == 18U);
  retained = repository.qualified_routes(succeeded.generation_.id_);
  REQUIRE(retained.has_value());
  CHECK(retained->size() == 1U);
  const auto restored = repository.registry_entries(trusted.registry_generation_);
  REQUIRE(restored.has_value());
  REQUIRE(restored->size() == 2U);
  const auto restored_supported = std::ranges::find(*restored, trusted.model_, &centurion::store::model_registry_entry::model_);
  const auto restored_unsupported =
      std::ranges::find(*restored, unsupported.model_, &centurion::store::model_registry_entry::model_);
  REQUIRE(restored_supported != restored->end());
  REQUIRE(restored_unsupported != restored->end());
  CHECK(restored_supported->streaming_review_ == centurion::store::model_capability_review::supported);
  CHECK(restored_supported->tool_calls_review_ == centurion::store::model_capability_review::supported);
  CHECK(restored_supported->structured_output_review_ == centurion::store::model_capability_review::supported);
  CHECK(restored_unsupported->streaming_review_ == centurion::store::model_capability_review::not_reviewed);
  CHECK(restored_unsupported->tool_calls_review_ == centurion::store::model_capability_review::not_reviewed);
  CHECK(restored_unsupported->structured_output_review_ == centurion::store::model_capability_review::not_reviewed);
}

TEST_CASE("migration 0015 checked rebuild rolls back an injected populated-child mismatch",
          "[store][model-registry][migration][populated][fault-matrix]") {
  registry_workspace                          workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  const auto                                  trusted   = seed();
  const auto                                  succeeded = refresh();
  REQUIRE(repository.reconcile(std::span{&trusted, 1}).has_value());
  REQUIRE(repository.activate_refresh(succeeded).has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  // Prepended for migration 0028: its lifecycle slice is dropped first, and it refuses nothing
  // here because no database in this case withdrew a bundle version.
  REQUIRE(**migrations->revert(database) == 32);
  REQUIRE(**migrations->revert(database) == 31);
  REQUIRE(**migrations->revert(database) == 30);
  REQUIRE(**migrations->revert(database) == 29);
  REQUIRE(**migrations->revert(database) == 28);
  REQUIRE(**migrations->revert(database) == 27);
  REQUIRE(**migrations->revert(database) == 26);
  REQUIRE(**migrations->revert(database) == 25);
  REQUIRE(**migrations->revert(database) == 24);
  REQUIRE(**migrations->revert(database) == 23);
  REQUIRE(**migrations->revert(database) == 22);
  REQUIRE(**migrations->revert(database) == 21);
  REQUIRE(**migrations->revert(database) == 20);
  REQUIRE(**migrations->revert(database) == 19);
  const auto reverted_checkpoint_authority = migrations->revert(database);
  REQUIRE(reverted_checkpoint_authority.has_value());
  REQUIRE(reverted_checkpoint_authority->has_value());
  REQUIRE(**reverted_checkpoint_authority == 18);
  const auto reverted_admission_lineage = migrations->revert(database);
  REQUIRE(reverted_admission_lineage.has_value());
  REQUIRE(reverted_admission_lineage->has_value());
  REQUIRE(**reverted_admission_lineage == 17);

  const auto reverted_generalized = migrations->revert(database);
  REQUIRE(reverted_generalized.has_value());
  REQUIRE(reverted_generalized->has_value());
  REQUIRE(**reverted_generalized == 16);
  execute_raw_sql(workspace.database_path(),
                  R"sql(PRAGMA foreign_keys = OFF;
                        DROP TRIGGER model_qualified_routes_are_not_updated;
                        UPDATE model_qualified_routes
                        SET registry_entry_id = '019d0000-0000-7000-8000-0000000008ff'
                        WHERE generation_id = '019d0000-0000-7000-8000-000000000821';)sql");
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM pragma_foreign_key_check") == 1);
  const auto reverted = migrations->revert(database);
  REQUIRE_FALSE(reverted.has_value());
  CHECK(reverted.error().code() == centurion::store::error_code::invalid_migration);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM _sqlx_migrations WHERE version = 15") == 1);
  CHECK(scalar(workspace.database_path(),
               "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'console_model_selections'") == 1);
  CHECK(scalar(workspace.database_path(),
               "SELECT count(*) FROM pragma_table_info('model_registry_entries') WHERE name = 'streaming_review'") == 1);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_route_generations") == 1);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_qualified_routes") == 1);
}
