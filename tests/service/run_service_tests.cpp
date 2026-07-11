#include "run_service.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.store;

#include <barrier>
#include <chrono>
#include <expected>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace {

class service_workspace {
  std::filesystem::path _path;

public:
  explicit service_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-service-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~service_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  service_workspace(const service_workspace&)                    = delete;
  auto operator=(const service_workspace&) -> service_workspace& = delete;

  [[nodiscard]] auto path() const noexcept -> const std::filesystem::path& {
    return _path;
  }
};

constexpr auto fixed_time() -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'750'000'000'123));
}

auto open_database(const std::filesystem::path& path, bool create = true) -> centurion::store::database {
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = path, .create_ = create});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto prepare_database(centurion::store::database& connection) -> void {
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

auto insert_definition(centurion::store::workflow_repository& repository) -> void {
  auto inserted = repository.insert_definition(centurion::store::workflow_definition{
      .id_                    = "01980000-0000-7000-8000-000000001001",
      .name_                  = "embedded-service",
      .version_               = 1,
      .source_                = "return workflow.complete({ ok = true })\n",
      .source_sha256_         = std::string(64, 'b'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = centurion::store::workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = fixed_time(),
  });
  INFO((inserted.has_value() ? std::string_view{} : inserted.error().message()));
  REQUIRE(inserted.has_value());
}

auto start_request(std::string request_id = "01980000-0000-7000-8000-000000001010") -> centurion::service::start_run_request {
  centurion::service::start_run_request request;
  request.set_request_id(std::move(request_id));
  request.set_workflow_definition_id("01980000-0000-7000-8000-000000001001");
  (*request.mutable_input()->mutable_fields())["goal"].set_string_value("test embedded adapter");
  request.set_auto_resume(true);
  return request;
}

} // namespace

TEST_CASE("embedded service starts, gets, and replays a run", "[service][run]") {
  service_workspace workspace("start-get-watch");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  auto started = service.start_run(start_request());
  INFO((started.has_value() ? std::string_view{} : started.error().message()));
  REQUIRE(started.has_value());
  CHECK(started->run().id() == "01980000-0000-7000-8000-000000001010");
  CHECK(started->run().workflow().id() == "01980000-0000-7000-8000-000000001001");
  CHECK(started->run().status() == ::centurion::v1::RUN_STATUS_PENDING);
  CHECK(started->run().last_event_sequence() == 1U);
  CHECK(started->run().created_at().seconds() == 1'750'000'000);
  CHECK(started->run().created_at().nanos() == 123'000'000);

  centurion::service::get_run_request get;
  get.set_run_id(started->run().id());
  auto loaded = service.get_run(get);
  REQUIRE(loaded.has_value());
  CHECK(loaded->run().input().fields().at("goal").string_value() == "test embedded adapter");

  centurion::service::watch_run_request watch;
  watch.set_run_id(started->run().id());
  watch.set_replay_only(true);
  auto replay = service.watch_run(watch);
  INFO((replay.has_value() ? std::string_view{} : replay.error().message()));
  REQUIRE(replay.has_value());
  REQUIRE(replay->size() == 1U);
  CHECK(replay->front().event().sequence() == 1U);
  CHECK(replay->front().event().payload_case() == ::centurion::v1::RunEvent::kStarted);
  CHECK(replay->front().event().started().workflow().id() == started->run().workflow().id());

  watch.set_after_sequence(1);
  auto tail = service.watch_run(watch);
  REQUIRE(tail.has_value());
  CHECK(tail->empty());
}

TEST_CASE("start run retries are idempotent and semantic conflicts fail", "[service][run][idempotency]") {
  service_workspace workspace("idempotency");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  auto request = start_request();
  auto first   = service.start_run(request);
  REQUIRE(first.has_value());

  auto                                  resumed_connection = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository resumed_repository(resumed_connection);
  centurion::service::run_service       resumed_service(resumed_repository, fixed_time);
  auto                                  repeated = resumed_service.start_run(request);
  REQUIRE(repeated.has_value());
  CHECK(repeated->run().id() == first->run().id());

  auto events = repository.events(first->run().id());
  REQUIRE(events.has_value());
  CHECK(events->size() == 1U);

  (*request.mutable_input()->mutable_fields())["goal"].set_string_value("different semantics");
  auto conflict = resumed_service.start_run(request);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::service::error_code::conflict);
  CHECK(conflict.error().detail().code() == ::centurion::v1::ERROR_CODE_CONFLICT);
}

TEST_CASE("concurrent identical start requests create one durable run", "[service][run][concurrency]") {
  service_workspace workspace("concurrent-start");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              owner         = open_database(database_path);
  prepare_database(owner);
  centurion::store::workflow_repository owner_repository(owner);
  insert_definition(owner_repository);

  auto                                  first_connection  = open_database(database_path, false);
  auto                                  second_connection = open_database(database_path, false);
  centurion::store::workflow_repository first_repository(first_connection);
  centurion::store::workflow_repository second_repository(second_connection);
  centurion::service::run_service       first_service(first_repository, fixed_time);
  centurion::service::run_service       second_service(second_repository, fixed_time);
  const auto                            request = start_request();
  std::barrier                          gate(3);
  std::optional<std::expected<centurion::service::start_run_response, centurion::service::error>> first_result;
  std::optional<std::expected<centurion::service::start_run_response, centurion::service::error>> second_result;

  std::jthread first([&] {
    gate.arrive_and_wait();
    first_result = first_service.start_run(request);
  });
  std::jthread second([&] {
    gate.arrive_and_wait();
    second_result = second_service.start_run(request);
  });
  gate.arrive_and_wait();
  first.join();
  second.join();

  REQUIRE(first_result.has_value());
  REQUIRE(second_result.has_value());
  REQUIRE(first_result->has_value());
  REQUIRE(second_result->has_value());
  CHECK(first_result->value().run().id() == second_result->value().run().id());

  auto events = owner_repository.events(request.request_id());
  REQUIRE(events.has_value());
  CHECK(events->size() == 1U);
}

TEST_CASE("run event replay maps durable activity payloads", "[service][run][activity]") {
  service_workspace workspace("activity-replay");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  centurion::store::activity_repository activities(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  auto started = service.start_run(start_request());
  REQUIRE(started.has_value());
  const auto run_id         = started->run().id();
  const auto correlation_id = run_id;
  auto       runnable       = repository.transition_run(centurion::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::store::run_status::pending,
      .expected_sequence_  = 1,
      .target_status_      = centurion::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "01980000-0000-7000-8000-000000001020",
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = correlation_id,
      .payload_json_       = "{}",
      .created_at_         = fixed_time() + std::chrono::milliseconds(1),
  });
  REQUIRE(runnable.has_value());
  auto running = repository.transition_run(centurion::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "01980000-0000-7000-8000-000000001021",
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = correlation_id,
      .payload_json_       = "{}",
      .created_at_         = fixed_time() + std::chrono::milliseconds(2),
  });
  REQUIRE(running.has_value());

  auto scheduled = activities.schedule(centurion::store::schedule_activity_request{
      .id_                         = "01980000-0000-7000-8000-000000001030",
      .run_id_                     = run_id,
      .command_key_                = "service-fake",
      .activity_type_              = "fake.activity",
      .effect_                     = centurion::store::activity_effect::pure,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = R"json({"action":"succeed"})json",
      .input_sha256_               = std::string(64, '5'),
      .retry_policy_json_          = "{}",
      .timeout_at_                 = fixed_time() + std::chrono::seconds(10),
      .expected_run_status_        = centurion::store::run_status::running,
      .expected_run_sequence_      = 3,
      .event_id_                   = "01980000-0000-7000-8000-000000001031",
      .correlation_id_             = correlation_id,
      .event_payload_json_ =
          R"json({"schema_version":1,"activity_id":"01980000-0000-7000-8000-000000001030","activity_type":"fake.activity","effect":"ACTIVITY_EFFECT_PURE","command_key":"service-fake","input":{"action":"succeed"}})json",
      .created_at_ = fixed_time() + std::chrono::milliseconds(3),
  });
  REQUIRE(scheduled.has_value());
  auto claim = activities.claim_next(centurion::store::claim_activity_request{
      .worker_id_        = "service-worker",
      .attempt_id_       = "01980000-0000-7000-8000-000000001032",
      .now_              = fixed_time() + std::chrono::milliseconds(4),
      .lease_expires_at_ = fixed_time() + std::chrono::seconds(5),
  });
  REQUIRE(claim.has_value());
  REQUIRE(claim->has_value());
  auto completed = activities.complete(centurion::store::complete_activity_request{
      .activity_id_      = (**claim).activity_.id_,
      .attempt_id_       = (**claim).attempt_.id_,
      .worker_id_        = (**claim).attempt_.worker_id_,
      .lease_generation_ = (**claim).activity_.lease_generation_,
      .result_json_      = R"json({"value":"done"})json",
      .event_id_         = "01980000-0000-7000-8000-000000001033",
      .correlation_id_   = correlation_id,
      .event_payload_json_ =
          R"json({"schema_version":1,"activity_id":"01980000-0000-7000-8000-000000001030","attempt_id":"01980000-0000-7000-8000-000000001032","lease_generation":"1","result":{"value":"done"}})json",
      .completed_at_ = fixed_time() + std::chrono::seconds(1),
  });
  REQUIRE(completed.has_value());

  centurion::service::watch_run_request watch;
  watch.set_run_id(run_id);
  watch.set_replay_only(true);
  auto replay = service.watch_run(watch);
  INFO((replay.has_value() ? std::string_view{} : replay.error().message()));
  REQUIRE(replay.has_value());
  REQUIRE(replay->size() == 5U);
  CHECK((*replay)[3].event().payload_case() == ::centurion::v1::RunEvent::kActivityScheduled);
  CHECK((*replay)[3].event().activity_scheduled().command_key() == "service-fake");
  CHECK((*replay)[4].event().payload_case() == ::centurion::v1::RunEvent::kActivityCompleted);
  CHECK((*replay)[4].event().activity_completed().attempt_id() == (**claim).attempt_.id_);
}

TEST_CASE("run service rejects invalid, missing, and unsupported requests", "[service][run][validation]") {
  using centurion::service::error_code;

  service_workspace workspace("validation");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  centurion::service::run_service       service(repository, fixed_time);

  auto missing_definition = service.start_run(start_request());
  REQUIRE_FALSE(missing_definition.has_value());
  CHECK(missing_definition.error().code() == error_code::not_found);

  insert_definition(repository);
  auto invalid_id = service.start_run(start_request("not-a-uuidv7"));
  REQUIRE_FALSE(invalid_id.has_value());
  CHECK(invalid_id.error().code() == error_code::invalid_argument);

  auto started = service.start_run(start_request());
  REQUIRE(started.has_value());

  centurion::service::get_run_request missing;
  missing.set_run_id("01980000-0000-7000-8000-000000001099");
  auto absent = service.get_run(missing);
  REQUIRE_FALSE(absent.has_value());
  CHECK(absent.error().code() == error_code::not_found);

  centurion::service::watch_run_request live;
  live.set_run_id(started->run().id());
  live.set_replay_only(false);
  auto unsupported = service.watch_run(live);
  REQUIRE_FALSE(unsupported.has_value());
  CHECK(unsupported.error().code() == error_code::failed_precondition);
}
