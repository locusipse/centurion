/**
 * @file
 * @brief Verifies serialized model discovery and registry refresh.
 *
 * The suite exercises refresh coordination, provider failures, qualification, atomic generation commits, health
 * evidence, redaction, and concurrent requests across refresh and store layers.
 */
#include <catch2/catch_test_macros.hpp>
#include <chat_prerequisites.hpp>

import centurion.daemon.model;
import centurion.store;
import std;

namespace {

class refresh_workspace {
  std::filesystem::path _path;

public:
  refresh_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-model-refresh-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~refresh_workspace() {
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

struct service_fixture {
  centurion::store::database                  database_;
  centurion::store::model_registry_repository repository_;
  centurion::service::chat_prerequisite_gate  gate_;
  std::atomic<std::uint64_t>                  next_id_{930U};
  std::atomic<std::int64_t>                   next_time_{1};
  centurion::daemon::model_refresh_service    service_;

  explicit service_fixture(const std::filesystem::path& path)
      : database_(open_migrated(path)), repository_(database_),
        service_(
            repository_, gate_, [this] { return std::format("019d0000-0000-7000-8000-{:012}", next_id_.fetch_add(1)); },
            [this] { return at(next_time_.fetch_add(1)); }) {
    REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(repository_, at()).has_value());
  }
};

constexpr auto catalog = R"json({"object":"list","data":[
  {"id":"gpt-5.4-mini","object":"model","owned_by":"openai"},
  {"id":"inventory-only","object":"model","owned_by":"unknown"}
]})json";

auto startup_request() -> centurion::daemon::model_refresh_request {
  return {.source_         = centurion::store::model_discovery_source::startup,
          .principal_      = std::nullopt,
          .request_id_     = std::nullopt,
          .request_sha256_ = std::nullopt};
}

auto manual_request(std::string request_id, char hash) -> centurion::daemon::model_refresh_request {
  return {.source_         = centurion::store::model_discovery_source::manual,
          .principal_      = "operator-1",
          .request_id_     = std::move(request_id),
          .request_sha256_ = std::string(64U, hash)};
}

} // namespace

TEST_CASE("manual model refresh replays one durable result after service restart", "[daemon][model][refresh][replay]") {
  refresh_workspace workspace;
  std::string       snapshot;
  std::uint64_t     catalog_revision{};
  std::string       readiness_state;
  std::string       readiness_reason;
  {
    service_fixture fixture(workspace.database_path());
    auto            result = fixture.service_.refresh(manual_request("019d0000-0000-7000-8000-000000000941", 'a'), [] {
      return std::expected<std::string, centurion::daemon::model_discovery_failure>{catalog};
    });
    REQUIRE(result.has_value());
    CHECK(result->qualified_count_ == 1U);
    REQUIRE(result->generation_id_.has_value());
    CHECK(result->unqualified_count_ == 1U);
    CHECK_FALSE(result->replayed_);
    CHECK(result->catalog_revision_source_ == centurion::store::model_catalog_revision_source::refresh_succeeded);
    CHECK_FALSE(result->availability_stale_);
    catalog_revision = result->catalog_revision_;
    readiness_state  = result->readiness_state_;
    readiness_reason = result->readiness_reason_;
    snapshot         = result->snapshot_id_;
    REQUIRE(fixture.gate_.runtime_evidence().has_value());
  }

  service_fixture restarted(workspace.database_path());
  restarted.next_id_.store(950U);
  auto later = restarted.service_.refresh(
      startup_request(), []() -> std::expected<std::string, centurion::daemon::model_discovery_failure> {
        return std::unexpected(centurion::daemon::model_discovery_failure{.failure_class_ = "transport_failure",
                                                                          .detail_        = "later redacted provider outage"});
      });
  REQUIRE(later.has_value());
  CHECK(later->catalog_revision_ > catalog_revision);
  CHECK(later->availability_stale_);
  bool discovered = false;
  auto replayed   = restarted.service_.refresh(manual_request("019d0000-0000-7000-8000-000000000941", 'a'), [&]() {
    discovered = true;
    return std::expected<std::string, centurion::daemon::model_discovery_failure>{catalog};
  });
  REQUIRE(replayed.has_value());
  CHECK(replayed->replayed_);
  CHECK(replayed->snapshot_id_ == snapshot);
  REQUIRE(replayed->generation_id_.has_value());
  CHECK(replayed->catalog_revision_ == catalog_revision);
  CHECK(replayed->catalog_revision_source_ == centurion::store::model_catalog_revision_source::refresh_succeeded);
  CHECK_FALSE(replayed->availability_stale_);
  CHECK(replayed->readiness_state_ == readiness_state);
  CHECK(replayed->readiness_reason_ == readiness_reason);
  CHECK_FALSE(discovered);
  auto conflict = restarted.service_.refresh(manual_request("019d0000-0000-7000-8000-000000000941", 'b'), [] {
    return std::expected<std::string, centurion::daemon::model_discovery_failure>{catalog};
  });
  CHECK_FALSE(conflict.has_value());
}

TEST_CASE("failed refresh durably disables new chat while preserving prior audit generation",
          "[daemon][model][refresh][failure][readiness]") {
  refresh_workspace workspace;
  service_fixture   fixture(workspace.database_path());
  REQUIRE(fixture.service_.refresh(
      startup_request(), [] { return std::expected<std::string, centurion::daemon::model_discovery_failure>{catalog}; }));
  auto prior = fixture.repository_.active_generation();
  REQUIRE(prior.has_value());
  REQUIRE(prior->has_value());

  auto failed =
      fixture.service_.refresh(startup_request(), []() -> std::expected<std::string, centurion::daemon::model_discovery_failure> {
        return std::unexpected(centurion::daemon::model_discovery_failure{.failure_class_ = "transport_failure",
                                                                          .detail_        = "redacted provider outage"});
      });
  REQUIRE(failed.has_value());
  CHECK(failed->status_ == centurion::store::model_discovery_status::failed);
  CHECK_FALSE(fixture.gate_.runtime_evidence().has_value());
  CHECK_FALSE(fixture.service_.health().ready_);
  auto active = fixture.repository_.active_generation();
  REQUIRE(active.has_value());
  CHECK_FALSE(active->has_value());
  auto historical = fixture.repository_.qualified_routes((*prior)->id_);
  REQUIRE(historical.has_value());
  CHECK(historical->size() == 1U);
}

TEST_CASE("concurrent refresh calls serialize discovery and publish only complete generations",
          "[daemon][model][refresh][concurrency]") {
  refresh_workspace workspace;
  service_fixture   fixture(workspace.database_path());
  std::atomic<int>  active_discoveries{};
  std::atomic<int>  maximum_discoveries{};
  const auto        discover = [&]() -> std::expected<std::string, centurion::daemon::model_discovery_failure> {
    const auto active = active_discoveries.fetch_add(1) + 1;
    maximum_discoveries.store(std::max(maximum_discoveries.load(), active));
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    active_discoveries.fetch_sub(1);
    return std::string(catalog);
  };
  std::optional<std::expected<centurion::daemon::model_refresh_result, std::string>> first;
  std::optional<std::expected<centurion::daemon::model_refresh_result, std::string>> second;
  std::jthread one([&] { first = fixture.service_.refresh(startup_request(), discover); });
  std::jthread two([&] { second = fixture.service_.refresh(startup_request(), discover); });
  one.join();
  two.join();
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  REQUIRE(first->has_value());
  REQUIRE(second->has_value());
  CHECK(maximum_discoveries.load() == 1);
  auto evidence = fixture.gate_.runtime_evidence();
  REQUIRE(evidence.has_value());
  REQUIRE(evidence->routes_.size() == 1U);
  CHECK((evidence->routes_.front().discovery_snapshot_id_ == (*first)->snapshot_id_ ||
         evidence->routes_.front().discovery_snapshot_id_ == (*second)->snapshot_id_));
}
