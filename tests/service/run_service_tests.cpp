#include "run_service.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.notify;
import centurion.store;

#include <barrier>
#include <chrono>
#include <expected>
#include <filesystem>
#include <format>
#include <latch>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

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

// ---------------------------------------------------------------------------
// follow test helpers
// ---------------------------------------------------------------------------

// Definition for follow tests uses a distinct id so it can coexist in
// isolated per-test databases without conflicting with the service tests above.
constexpr std::string_view follow_definition_id = "01981000-0000-7000-8000-000000000001";
constexpr std::string_view follow_run_id        = "01981000-0000-7000-8000-000000000010";
constexpr std::string_view follow_run_id_2      = "01981000-0000-7000-8000-000000000011";
constexpr std::string_view follow_run_id_3      = "01981000-0000-7000-8000-000000000012";

auto insert_follow_definition(centurion::store::workflow_repository& repository) -> void {
  auto inserted = repository.insert_definition(centurion::store::workflow_definition{
      .id_                    = std::string(follow_definition_id),
      .name_                  = "follow-test",
      .version_               = 1,
      .source_                = "return true\n",
      .source_sha256_         = std::string(64, 'f'),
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

auto create_follow_run(centurion::store::workflow_repository& repository, std::string_view run_id, std::string_view event_id)
    -> void {
  auto created = repository.create_run(centurion::store::new_workflow_run{
      .id_                    = std::string(run_id),
      .definition_id_         = std::string(follow_definition_id),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = std::string(event_id),
      .correlation_id_        = std::string(run_id),
      .started_payload_json_  = "{}",
      .created_at_            = fixed_time(),
  });
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
}

auto commit_status_changed(centurion::store::workflow_repository& repository, std::string_view run_id,
                           centurion::store::run_status from, centurion::store::run_status to, std::uint64_t expected_seq,
                           std::string_view event_id) -> void {
  auto result = repository.transition_run(centurion::store::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = from,
      .expected_sequence_  = expected_seq,
      .target_status_      = to,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = std::string(event_id),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::string(run_id),
      .payload_json_       = "{}",
      .created_at_         = fixed_time() + std::chrono::milliseconds(static_cast<int>(expected_seq)),
  });
  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
}

// Commit a terminal event from `running` status.  Only `running` allows
// transitions to completed/failed/cancelled (transition_allowed enforces this).
auto commit_terminal(centurion::store::workflow_repository& repository, std::string_view run_id,
                     centurion::store::run_status terminal, std::uint64_t expected_seq, std::string_view event_id) -> void {
  const auto [event_type, result_json,
              error_json] = [terminal]() -> std::tuple<std::string, std::optional<std::string>, std::optional<std::string>> {
    switch (terminal) {
    case centurion::store::run_status::completed:
      return {"workflow.completed", R"json({"ok":true})json", std::nullopt};
    case centurion::store::run_status::failed:
      return {"workflow.failed", std::nullopt, R"json({"code":"ERROR_CODE_INTERNAL","message":"test"})json"};
    case centurion::store::run_status::cancelled:
      return {"workflow.cancelled", std::nullopt, std::nullopt};
    default:
      return {"workflow.completed", R"json({"ok":true})json", std::nullopt};
    }
  }();
  const auto payload = terminal == centurion::store::run_status::completed ? R"json({"result":{"ok":true}})json"
                       : terminal == centurion::store::run_status::failed
                           ? R"json({"error":{"code":"ERROR_CODE_INTERNAL","message":"test"}})json"
                           : R"json({})json";
  auto       trans   = repository.transition_run(centurion::store::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = centurion::store::run_status::running,
      .expected_sequence_  = expected_seq,
      .target_status_      = terminal,
      .result_json_        = result_json,
      .error_json_         = error_json,
      .event_id_           = std::string(event_id),
      .event_type_         = event_type,
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::string(run_id),
      .payload_json_       = payload,
      .created_at_         = fixed_time() + std::chrono::milliseconds(static_cast<int>(expected_seq) + 10),
  });
  INFO((trans.has_value() ? std::string_view{} : trans.error().message()));
  REQUIRE(trans.has_value());
}

// Advance a run from pending through running to a terminal state, appending
// three events: pending→runnable (at expected_seq), runnable→running (at
// expected_seq+1), running→terminal (at expected_seq+2).  Returns the
// sequence of the terminal event.
auto advance_to_terminal(centurion::store::workflow_repository& repository, std::string_view run_id, std::uint64_t expected_seq,
                         std::string_view             id_prefix,
                         centurion::store::run_status terminal = centurion::store::run_status::completed) -> std::uint64_t {
  commit_status_changed(repository, run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable,
                        expected_seq, std::format("{}1", id_prefix));
  commit_status_changed(repository, run_id, centurion::store::run_status::runnable, centurion::store::run_status::running,
                        expected_seq + 1, std::format("{}2", id_prefix));
  commit_terminal(repository, run_id, terminal, expected_seq + 2, std::format("{}3", id_prefix));
  return expected_seq + 3;
}

auto watch_request(std::string_view run_id, std::uint64_t after_sequence = 0) -> centurion::service::watch_run_request {
  centurion::service::watch_run_request req;
  req.set_run_id(std::string(run_id));
  req.set_after_sequence(after_sequence);
  return req;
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

TEST_CASE("run service rejects invalid and missing requests", "[service][run][validation]") {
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
}

// ===========================================================================
// Scenario 1506 — follow_run on an unknown run id returns not_found before
// any sink delivery.
// ===========================================================================
TEST_CASE("follow_run on unknown run id returns not_found before any sink delivery", "[service][follow][error]") {
  service_workspace workspace("follow-not-found");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  centurion::service::run_service       service(repo, fixed_time);

  bool             sink_called = false;
  std::stop_source stop;
  auto             result = service.follow_run(
      watch_request("01981000-0000-7000-8000-000000009999"), [&](const auto&) { sink_called = true; }, stop.get_token());

  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == centurion::service::error_code::not_found);
  CHECK_FALSE(sink_called);
}

TEST_CASE("follow_run validates its request and polling configuration before delivery", "[service][follow][validation]") {
  service_workspace workspace("follow-validation");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-000000009001");

  bool                                  sink_called = false;
  std::stop_source                      stop;
  centurion::service::watch_run_request empty_request;
  centurion::service::run_service       service(repo, fixed_time);
  auto empty = service.follow_run(empty_request, [&](const auto&) { sink_called = true; }, stop.get_token());
  REQUIRE_FALSE(empty.has_value());
  CHECK(empty.error().code() == centurion::service::error_code::invalid_argument);

  auto missing_sink = service.follow_run(watch_request(follow_run_id), {}, stop.get_token());
  REQUIRE_FALSE(missing_sink.has_value());
  CHECK(missing_sink.error().code() == centurion::service::error_code::invalid_argument);

  centurion::service::run_service invalid_poll(repo, fixed_time, nullptr, std::chrono::milliseconds::zero());
  auto                            invalid_interval =
      invalid_poll.follow_run(watch_request(follow_run_id), [&](const auto&) { sink_called = true; }, stop.get_token());
  REQUIRE_FALSE(invalid_interval.has_value());
  CHECK(invalid_interval.error().code() == centurion::service::error_code::invalid_argument);
  CHECK_FALSE(sink_called);
}

// ===========================================================================
// Scenario 1505 — run already terminal before follow starts: delivers full
// history including terminal event and returns immediately without waiting.
//
// Lifecycle (4 events): seq 1 (started), seq 2 (pending→runnable), seq 3
// (runnable→running), seq 4 (running→completed, terminal).
// ===========================================================================
TEST_CASE("follow_run on already-terminal run delivers full history and returns", "[service][follow][terminal]") {
  service_workspace workspace("follow-already-terminal");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-0000000000a1");
  // seq 2 (pending→runnable), seq 3 (runnable→running), seq 4 (running→completed)
  advance_to_terminal(repo, follow_run_id, 1, "01981000-0000-7000-8000-0000000000b");

  centurion::service::run_service service(repo, fixed_time);

  std::vector<std::uint64_t> seqs;
  std::stop_source           stop;
  auto                       result = service.follow_run(
      watch_request(follow_run_id), [&](const auto& r) { seqs.push_back(r.event().sequence()); }, stop.get_token());

  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  // 4 events: started + pending→runnable + runnable→running + running→completed
  REQUIRE(seqs.size() == 4U);
  CHECK(seqs[0] == 1U);
  CHECK(seqs[1] == 2U);
  CHECK(seqs[2] == 3U);
  CHECK(seqs[3] == 4U);
}

TEST_CASE("follow_run at a terminal head returns without waiting or delivery", "[service][follow][terminal][cursor]") {
  service_workspace workspace("follow-terminal-head");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-000000009101");
  advance_to_terminal(repo, follow_run_id, 1, "01981000-0000-7000-8000-00000000911");

  bool                            sink_called = false;
  std::stop_source                stop;
  centurion::service::run_service service(repo, fixed_time);
  auto result = service.follow_run(watch_request(follow_run_id, 4), [&](const auto&) { sink_called = true; }, stop.get_token());

  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  CHECK_FALSE(sink_called);
}

// ===========================================================================
// Scenario 1504 — follow_run returns after delivering the terminal event
// without requiring the stop token.
//
// Lifecycle: seq 1 (started) pre-seeded; then live: seq 2 (pending→runnable),
// seq 3 (runnable→running), seq 4 (running→completed, terminal).
// ===========================================================================
TEST_CASE("follow_run returns after delivering the terminal event", "[service][follow][terminal]") {
  service_workspace workspace("follow-terminal-exit");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  centurion::notify::run_notifier       notifier;
  auto hook = [&notifier](std::string_view run_id, std::uint64_t seq) { notifier.publish(run_id, seq); };
  centurion::store::workflow_repository writer(db, hook);
  insert_follow_definition(writer);
  create_follow_run(writer, follow_run_id, "01981000-0000-7000-8000-000000001001");

  // Reader connection for the follower.
  auto                                  follower_db = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository follower_repo(follower_db);
  centurion::service::run_service       follower_service(follower_repo, fixed_time, &notifier);

  std::vector<std::uint64_t>                                    seqs;
  std::stop_source                                              stop;
  std::latch                                                    started(1);
  std::optional<std::expected<void, centurion::service::error>> follow_result;

  std::jthread follow_thread([&](std::stop_token) {
    started.count_down();
    follow_result = follower_service.follow_run(
        watch_request(follow_run_id), [&](const auto& r) { seqs.push_back(r.event().sequence()); }, stop.get_token());
  });

  // Wait for the follower thread to start (initial replay will deliver seq 1).
  started.wait();
  // Give the follower a moment to subscribe and enter wait().
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  // Commit non-terminal and then terminal transitions.
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01981000-0000-7000-8000-000000001002");
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01981000-0000-7000-8000-000000001003");
  commit_terminal(writer, follow_run_id, centurion::store::run_status::completed, 3, "01981000-0000-7000-8000-000000001004");

  follow_thread.join();
  REQUIRE(follow_result.has_value());
  INFO((follow_result->has_value() ? std::string_view{} : follow_result->error().message()));
  REQUIRE(follow_result->has_value());

  // All four events must be delivered in sequence order.
  REQUIRE(seqs.size() == 4U);
  CHECK(seqs[0] == 1U);
  CHECK(seqs[1] == 2U);
  CHECK(seqs[2] == 3U);
  CHECK(seqs[3] == 4U);
}

// ===========================================================================
// Scenario 1501 — follow replays from cursor then streams live events in
// sequence order without gaps or duplicates across the handoff.
//
// Lifecycle: seq 1 pre-seeded; live after initial replay done: seq 2
// (pending→runnable), seq 3 (runnable→running), seq 4 (running→completed).
// ===========================================================================
TEST_CASE("follow_run delivers history then live events in sequence order", "[service][follow][ordering]") {
  service_workspace workspace("follow-replay-then-live");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  centurion::notify::run_notifier       notifier;
  auto hook = [&notifier](std::string_view run_id, std::uint64_t seq) { notifier.publish(run_id, seq); };
  centurion::store::workflow_repository writer(db, hook);
  insert_follow_definition(writer);
  create_follow_run(writer, follow_run_id, "01981000-0000-7000-8000-000000002001");
  // seq 1 (started) is pre-seeded before follow starts.

  // Follower uses its own connection.
  auto                                  follower_db = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository follower_repo(follower_db);
  centurion::service::run_service       follower_service(follower_repo, fixed_time, &notifier);

  std::vector<std::uint64_t>                                    seqs;
  std::mutex                                                    seqs_mutex;
  std::latch                                                    initial_replay_done(1);
  std::stop_source                                              stop;
  std::optional<std::expected<void, centurion::service::error>> follow_result;

  std::jthread follow_thread([&](std::stop_token) {
    follow_result = follower_service.follow_run(
        watch_request(follow_run_id),
        [&](const auto& r) {
          std::scoped_lock lock(seqs_mutex);
          seqs.push_back(r.event().sequence());
          if (seqs.size() == 1U) {
            // Initial replay of seq 1 complete; signal main thread to commit more.
            initial_replay_done.count_down();
          }
        },
        stop.get_token());
  });

  initial_replay_done.wait();
  // Commit live events after the initial replay: seq 2, seq 3, seq 4 (terminal).
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01981000-0000-7000-8000-000000002002");
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01981000-0000-7000-8000-000000002003");
  commit_terminal(writer, follow_run_id, centurion::store::run_status::completed, 3, "01981000-0000-7000-8000-000000002004");

  follow_thread.join();
  REQUIRE(follow_result.has_value());
  INFO((follow_result->has_value() ? std::string_view{} : follow_result->error().message()));
  REQUIRE(follow_result->has_value());

  std::scoped_lock lock(seqs_mutex);
  REQUIRE(seqs.size() == 4U);
  CHECK(seqs[0] == 1U);
  CHECK(seqs[1] == 2U);
  CHECK(seqs[2] == 3U);
  CHECK(seqs[3] == 4U);
}

// ===========================================================================
// Scenario 1502 — events committed during the replay phase are delivered
// exactly once (no gaps, no duplicates) across the subscribe/replay handoff.
//
// All transitions are pre-committed before follow_run is called so events
// may arrive during the initial replay.  Cursor arithmetic guarantees
// exactly-once delivery regardless of the replay/live boundary.
// ===========================================================================
TEST_CASE("follow_run delivers events exactly once across subscribe-replay handoff", "[service][follow][exactly-once]") {
  service_workspace workspace("follow-exactly-once");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  centurion::notify::run_notifier       notifier;
  auto hook = [&notifier](std::string_view run_id, std::uint64_t seq) { notifier.publish(run_id, seq); };
  centurion::store::workflow_repository writer(db, hook);
  insert_follow_definition(writer);
  create_follow_run(writer, follow_run_id, "01981000-0000-7000-8000-000000003001");

  // Follower uses its own read connection.
  auto                                  follower_db = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository follower_repo(follower_db);
  centurion::service::run_service       follower_service(follower_repo, fixed_time, &notifier);

  // Pre-commit all transitions before follow_run is called.
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01981000-0000-7000-8000-000000003002");
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01981000-0000-7000-8000-000000003003");
  commit_terminal(writer, follow_run_id, centurion::store::run_status::completed, 3, "01981000-0000-7000-8000-000000003004");

  std::vector<std::uint64_t> seqs;
  std::stop_source           stop;
  auto                       result = follower_service.follow_run(
      watch_request(follow_run_id), [&](const auto& r) { seqs.push_back(r.event().sequence()); }, stop.get_token());

  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  // All 4 events delivered: no gaps, no duplicates.
  REQUIRE(seqs.size() == 4U);
  CHECK(seqs[0] == 1U);
  CHECK(seqs[1] == 2U);
  CHECK(seqs[2] == 3U);
  CHECK(seqs[3] == 4U);
  // Verify strictly increasing (no duplicates).
  for (std::size_t i = 1; i < seqs.size(); ++i) {
    CHECK(seqs[i] > seqs[i - 1]);
  }
}

// ===========================================================================
// Scenario 1503 — in-process follower on its own connection is race-free
// against the executing supervisor (connection isolation).
//
// Lifecycle: seq 1 (started) pre-seeded; live: seq 2 (pending→runnable),
// seq 3 (runnable→running), seq 4 (running→completed, terminal).
// ===========================================================================
TEST_CASE("in-process follower on separate connection is race-free with concurrent writer", "[service][follow][concurrency]") {
  service_workspace workspace("follow-connection-isolation");
  auto              owner_db = open_database(workspace.path() / "centurion.db");
  prepare_database(owner_db);

  centurion::notify::run_notifier notifier;
  auto hook = [&notifier](std::string_view run_id, std::uint64_t seq) { notifier.publish(run_id, seq); };

  // Writer connection (simulates supervisor).
  centurion::store::workflow_repository writer(owner_db, hook);
  insert_follow_definition(writer);
  create_follow_run(writer, follow_run_id_2, "01981000-0000-7000-8000-000000004001");

  // Follower uses an independent connection to the same file (WAL allows
  // concurrent readers).
  auto                                  follower_db = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository follower_repo(follower_db);
  centurion::service::run_service       follower_service(follower_repo, fixed_time, &notifier);

  std::vector<std::uint64_t>                                    seqs;
  std::stop_source                                              stop;
  std::latch                                                    follow_started(1);
  std::optional<std::expected<void, centurion::service::error>> follow_result;

  // Follower thread.
  std::jthread follow_thread([&](std::stop_token) {
    follow_started.count_down();
    follow_result = follower_service.follow_run(
        watch_request(follow_run_id_2), [&](const auto& r) { seqs.push_back(r.event().sequence()); }, stop.get_token());
  });

  follow_started.wait();
  std::this_thread::sleep_for(std::chrono::milliseconds(10));

  // Writer: simulate supervisor committing transitions.
  commit_status_changed(writer, follow_run_id_2, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01981000-0000-7000-8000-000000004002");
  commit_status_changed(writer, follow_run_id_2, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01981000-0000-7000-8000-000000004003");
  commit_terminal(writer, follow_run_id_2, centurion::store::run_status::completed, 3, "01981000-0000-7000-8000-000000004004");

  follow_thread.join();
  REQUIRE(follow_result.has_value());
  INFO((follow_result->has_value() ? std::string_view{} : follow_result->error().message()));
  REQUIRE(follow_result->has_value());

  REQUIRE(seqs.size() == 4U);
  for (std::size_t i = 0; i < seqs.size(); ++i) {
    CHECK(seqs[i] == i + 1U);
  }
}

// ===========================================================================
// Scenario 1507 — stop at head delivers nothing and returns cleanly.
// ===========================================================================
TEST_CASE("follow_run stopped at head delivers nothing and returns cleanly", "[service][follow][empty]") {
  service_workspace workspace("follow-stop-at-head");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id_3, "01981000-0000-7000-8000-000000005001");
  // Run has seq 1 only; cursor set to 1 (already at head).
  centurion::service::run_service service(repo, fixed_time);

  bool             sink_called = false;
  std::stop_source stop;
  stop.request_stop(); // stop immediately — no new events will ever come

  auto result = service.follow_run(watch_request(follow_run_id_3, 1), [&](const auto&) { sink_called = true; }, stop.get_token());

  // Clean return, no error, no deliveries.
  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  CHECK_FALSE(sink_called);
}

TEST_CASE("follow_run stops between replayed events when its sink requests cancellation", "[service][follow][cancel]") {
  service_workspace workspace("follow-stop-during-replay");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-000000009201");
  advance_to_terminal(repo, follow_run_id, 1, "01981000-0000-7000-8000-00000000921");

  std::vector<std::uint64_t>      sequences;
  std::stop_source                stop;
  centurion::service::run_service service(repo, fixed_time);
  auto                            result = service.follow_run(
      watch_request(follow_run_id),
      [&](const auto& response) {
        sequences.push_back(response.event().sequence());
        stop.request_stop();
      },
      stop.get_token());

  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  REQUIRE(sequences.size() == 1U);
  CHECK(sequences.front() == 1U);
}

// ===========================================================================
// Scenario 1508 — poll-fallback follower observes another connection's
// commits within the configured interval.
//
// No notifier — the follower polls every 50 ms.  The writer commits three
// transitions after the first poll cycle; the follower sees all of them.
// Lifecycle: seq 1 pre-seeded; live: seq 2 (pending→runnable), seq 3
// (runnable→running), seq 4 (running→completed, terminal).
// ===========================================================================
TEST_CASE("poll-fallback follower observes commits from another connection within the interval", "[service][follow][poll]") {
  service_workspace workspace("follow-poll-fallback");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository writer(db);
  insert_follow_definition(writer);
  create_follow_run(writer, follow_run_id, "01981000-0000-7000-8000-000000006001");

  // Follower: separate connection, NO notifier — purely poll-based.
  auto                                  follower_db = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository follower_repo(follower_db);
  // Short poll interval (50 ms) so the test is fast.
  centurion::service::run_service follower_service(follower_repo, fixed_time, nullptr, std::chrono::milliseconds{50});

  std::vector<std::uint64_t>                                    seqs;
  std::stop_source                                              stop;
  std::latch                                                    follow_started(1);
  std::optional<std::expected<void, centurion::service::error>> follow_result;

  std::jthread follow_thread([&](std::stop_token) {
    follow_started.count_down();
    follow_result = follower_service.follow_run(
        watch_request(follow_run_id), [&](const auto& r) { seqs.push_back(r.event().sequence()); }, stop.get_token());
  });

  follow_started.wait();
  // Give the follower one poll cycle to deliver seq 1 and re-enter the wait.
  std::this_thread::sleep_for(std::chrono::milliseconds(80));

  // Commit three transitions from the writer connection.
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01981000-0000-7000-8000-000000006002");
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01981000-0000-7000-8000-000000006003");
  commit_terminal(writer, follow_run_id, centurion::store::run_status::completed, 3, "01981000-0000-7000-8000-000000006004");

  follow_thread.join();
  REQUIRE(follow_result.has_value());
  INFO((follow_result->has_value() ? std::string_view{} : follow_result->error().message()));
  REQUIRE(follow_result->has_value());

  REQUIRE(seqs.size() == 4U);
  CHECK(seqs[0] == 1U);
  CHECK(seqs[1] == 2U);
  CHECK(seqs[2] == 3U);
  CHECK(seqs[3] == 4U);
}

// ===========================================================================
// Scenario 1509 — watch_run live mode collects the follow stream instead of
// returning failed_precondition.
//
// The run is already terminal before watch_run is called so follow_run exits
// after the initial replay.  All 4 events are collected and the terminal
// event is a RunCompletedEvent, not an error.
// ===========================================================================
TEST_CASE("watch_run live mode collects the follow stream instead of failing", "[service][follow][watch]") {
  service_workspace workspace("watch-live-delegation");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-000000007000");
  // seq 2 (pending→runnable), seq 3 (runnable→running), seq 4 (running→completed)
  advance_to_terminal(repo, follow_run_id, 1, "01981000-0000-7000-8000-00000000700");

  // Service without a notifier: watch_run(replay_only=false) uses poll
  // fallback, but since the run is already terminal the initial replay delivers
  // all events and follow_run returns immediately.
  centurion::service::run_service service(repo, fixed_time, nullptr, std::chrono::milliseconds{50});

  auto request = watch_request(follow_run_id);
  request.set_replay_only(false);

  auto result = service.watch_run(request);
  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  REQUIRE(result->size() == 4U);
  CHECK((*result)[0].event().sequence() == 1U);
  CHECK((*result)[1].event().sequence() == 2U);
  CHECK((*result)[2].event().sequence() == 3U);
  CHECK((*result)[3].event().sequence() == 4U);
  // The terminal event payload is workflow.completed, not failed_precondition.
  CHECK((*result)[3].event().payload_case() == ::centurion::v1::RunEvent::kCompleted);
}
