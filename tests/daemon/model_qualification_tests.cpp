#include <catch2/catch_test_macros.hpp>

import centurion.daemon.model_qualification;
import centurion.store;
import std;

namespace {

class qualification_workspace {
  std::filesystem::path _path;

public:
  qualification_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-model-qualification-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~qualification_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

auto at(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp{std::chrono::milliseconds{1'800'000'000'000LL + offset}};
}

auto open_migrated(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open({.path_ = path});
  REQUIRE(database.has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  REQUIRE(migrations->run(*database).has_value());
  return std::move(*database);
}

auto context(std::string suffix = "1") -> centurion::daemon::model_qualification_context {
  return {.snapshot_id_   = std::format("019d0000-0000-7000-8000-00000000091{}", suffix),
          .generation_id_ = std::format("019d0000-0000-7000-8000-00000000092{}", suffix),
          .started_at_    = at(1),
          .completed_at_  = at(2)};
}

} // namespace

TEST_CASE("compiled model seeds reconcile idempotently with exact preferred and fallback identities",
          "[daemon][model][registry][seed]") {
  qualification_workspace                     workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);

  REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(repository, at()).has_value());
  REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(repository, at(100)).has_value());
  auto entries = repository.registry_entries(centurion::daemon::interactive_chat_registry_generation);
  REQUIRE(entries.has_value());
  REQUIRE(entries->size() == 2U);
  CHECK(entries->at(0).provider_ == "openai");
  CHECK(entries->at(0).model_ == "gpt-5.4-mini");
  CHECK(entries->at(1).model_ == "gpt-5.4");
  CHECK(std::ranges::all_of(*entries, [](const auto& entry) {
    return entry.streaming_chat_ && entry.tool_calls_ && centurion::daemon::compiled_model_adapter(entry.endpoint_adapter_);
  }));
}

TEST_CASE("capability-free inventory qualifies trusted matches and persists unknown models unqualified",
          "[daemon][model][qualification][inventory]") {
  qualification_workspace                     workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(repository, at()).has_value());
  auto entries = repository.registry_entries(centurion::daemon::interactive_chat_registry_generation);
  REQUIRE(entries.has_value());

  const auto catalog   = R"json({"object":"list","data":[
    {"id":"untrusted-model","object":"model","owned_by":"other","capabilities":{"chat_completions":true}},
    {"id":"gpt-5.4-mini","object":"model","owned_by":"openai"}
  ]})json";
  auto       qualified = centurion::daemon::qualify_model_catalog(catalog, *entries, context());
  REQUIRE(qualified.has_value());
  REQUIRE(qualified->entries_.size() == 2U);
  REQUIRE(qualified->routes_.size() == 1U);
  CHECK(qualified->routes_.front().model_ == "gpt-5.4-mini");
  CHECK(qualified->entries_.front().qualification_status_ == centurion::store::model_qualification_status::qualified);
  CHECK(qualified->entries_.back().qualification_status_ == centurion::store::model_qualification_status::unqualified);
  CHECK(qualified->entries_.back().qualification_reason_ == "unknown_model");
  CHECK(qualified->snapshot_.unqualified_count_ == 1U);
  REQUIRE(repository.activate_refresh(*qualified).has_value());
  auto active = repository.active_generation();
  REQUIRE(active.has_value());
  REQUIRE(active->has_value());
  CHECK((*active)->qualification_set_digest_ == qualified->generation_.qualification_set_digest_);
}

TEST_CASE("preferred route and seeded fallback ordering remain deterministic for tool-capable models",
          "[daemon][model][qualification][order][zero-tool]") {
  qualification_workspace                     workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(repository, at()).has_value());
  auto entries = repository.registry_entries(centurion::daemon::interactive_chat_registry_generation);
  REQUIRE(entries.has_value());

  auto provider_tie      = entries->at(1);
  provider_tie.id_       = "019d0000-0000-7000-8000-000000000904";
  provider_tie.provider_ = "another-openai-compatible";
  provider_tie.model_    = "provider-tie";
  auto model_tie         = entries->at(1);
  model_tie.id_          = "019d0000-0000-7000-8000-000000000905";
  model_tie.model_       = "gpt-5.4-z";
  entries->push_back(provider_tie);
  entries->push_back(model_tie);

  const auto all_catalog = R"json({"data":[
    {"id":"gpt-5.4-z","owned_by":"openai"},
    {"id":"provider-tie","owned_by":"another-openai-compatible"},
    {"id":"gpt-5.4-mini","owned_by":"openai","capabilities":{"tool_calls":false}},
    {"id":"gpt-5.4","owned_by":"openai"}
  ]})json";
  auto       all         = centurion::daemon::qualify_model_catalog(all_catalog, *entries, context("2"));
  REQUIRE(all.has_value());
  REQUIRE(all->routes_.size() == 4U);
  CHECK(all->routes_.at(0).model_ == "gpt-5.4-mini");
  CHECK(all->routes_.at(1).provider_ == "another-openai-compatible");
  CHECK(all->routes_.at(2).model_ == "gpt-5.4");
  CHECK(all->routes_.at(3).model_ == "gpt-5.4-z");

  const auto fallback_catalog =
      R"json({"data":[{"id":"gpt-5.4-z","owned_by":"openai"},{"id":"provider-tie","owned_by":"another-openai-compatible"},{"id":"gpt-5.4","owned_by":"openai"}]})json";
  auto fallback = centurion::daemon::qualify_model_catalog(fallback_catalog, *entries, context("3"));
  REQUIRE(fallback.has_value());
  REQUIRE(fallback->routes_.size() == 3U);
  CHECK(fallback->routes_.at(0).provider_ == "another-openai-compatible");
  CHECK(fallback->routes_.at(1).model_ == "gpt-5.4");
  CHECK(fallback->routes_.at(2).model_ == "gpt-5.4-z");
  CHECK(fallback->generation_.qualification_set_digest_.size() == 64U);

  auto empty = centurion::daemon::qualify_model_catalog(R"json({"data":[]})json", *entries, context("6"));
  REQUIRE(empty.has_value());
  CHECK(empty->snapshot_.catalog_digest_ == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(empty->generation_.qualification_set_digest_ == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST_CASE("unknown compiled adapter and duplicate discovery identity fail closed",
          "[daemon][model][qualification][allowlist][error]") {
  qualification_workspace                     workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(repository, at()).has_value());
  auto entries = repository.registry_entries(centurion::daemon::interactive_chat_registry_generation);
  REQUIRE(entries.has_value());

  entries->front().endpoint_adapter_ = "stored-url-or-code";
  auto unsupported = centurion::daemon::qualify_model_catalog(R"json({"data":[{"id":"gpt-5.4-mini","owned_by":"openai"}]})json",
                                                              *entries, context("4"));
  REQUIRE_FALSE(unsupported.has_value());
  CHECK(unsupported.error().find("unsupported compiled adapter") != std::string::npos);

  entries = repository.registry_entries(centurion::daemon::interactive_chat_registry_generation);
  REQUIRE(entries.has_value());
  auto duplicate = centurion::daemon::qualify_model_catalog(
      R"json({"data":[{"id":"gpt-5.4-mini","owned_by":"openai"},{"id":"gpt-5.4-mini","owned_by":"openai"}]})json", *entries,
      context("5"));
  REQUIRE_FALSE(duplicate.has_value());
  CHECK(duplicate.error().find("duplicate identity") != std::string::npos);
}
