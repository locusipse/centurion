#include <catch2/catch_test_macros.hpp>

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
  REQUIRE(migrations->run(*database).has_value());
  return std::move(*database);
}

auto at(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp{std::chrono::milliseconds{1'800'000'000'000LL + offset}};
}

constexpr std::string_view digest = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

auto seed() -> centurion::store::model_registry_entry {
  return {
      .id_                  = "019d0000-0000-7000-8000-000000000801",
      .provider_            = "openai",
      .model_               = "gpt-5.4-mini",
      .registry_generation_ = "centurion-1",
      .entry_version_       = "1",
      .endpoint_adapter_    = "openai-chat-completions-v1",
      .streaming_chat_      = true,
      .tool_calls_          = true,
      .structured_output_   = false,
      .context_limit_       = 128'000,
      .output_limit_        = 16'384,
      .priority_            = 10,
      .status_              = centurion::store::model_registry_status::active,
      .seed_digest_         = std::string(digest),
      .created_at_          = at(),
      .retired_at_          = std::nullopt,
  };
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
