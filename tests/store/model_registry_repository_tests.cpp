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
      .run_                        = {.id_                    = std::move(run_id),
                                      .definition_id_         = std::string(centurion::store::interactive_chat_workflow_definition_id),
                                      .parent_run_id_         = std::nullopt,
                                      .root_run_id_           = std::nullopt,
                                      .continued_from_run_id_ = std::nullopt,
                                      .history_generation_    = 0,
                                      .parent_command_key_    = std::nullopt,
                                      .input_json_            = R"json({"input":"route me"})json",
                                      .policy_snapshot_json_  = "{}",
                                      .budget_snapshot_json_  = "{}",
                                      .auto_resume_           = true,
                                      .event_id_              = std::format("019d0000-0000-7000-8000-00000000087{}", offset),
                                      .correlation_id_        = std::format("019d0000-0000-7000-8000-00000000088{}", offset),
                                      .started_payload_json_  = R"json({"schema_version":1})json",
                                      .created_at_            = at(offset)},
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
  CHECK(*reapplied == 1U);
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
