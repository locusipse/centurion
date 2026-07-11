#include <catch2/catch_test_macros.hpp>

import centurion.async;
import centurion.store;
import centurion.workflow;
import std;

namespace {

class workflow_workspace {
  std::filesystem::path _path;

public:
  workflow_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-workflow-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~workflow_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  workflow_workspace(const workflow_workspace&)                    = delete;
  auto operator=(const workflow_workspace&) -> workflow_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto workflow_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'790'000'000'000 + offset));
}

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open(centurion::store::options{.path_ = path});
  INFO((database.has_value() ? std::string_view{} : database.error().message()));
  REQUIRE(database.has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  REQUIRE(migrations->run(*database).has_value());
  return std::move(*database);
}

auto seed_runnable(centurion::store::workflow_repository& repository, std::string engine_version = "fake-1") -> std::string {
  const auto definition_id = std::string("019d0000-0000-7000-8000-000000000001");
  const auto run_id        = std::string("019d0000-0000-7000-8000-000000000010");
  REQUIRE(repository
              .insert_definition(centurion::store::workflow_definition{
                  .id_                    = definition_id,
                  .name_                  = "fake-complete",
                  .version_               = 1,
                  .source_                = "fake.complete(input)",
                  .source_sha256_         = std::string(64, 'f'),
                  .lua_version_           = "none",
                  .engine_version_        = std::move(engine_version),
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = centurion::store::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = workflow_time(),
              })
              .has_value());
  auto created = repository.create_run(centurion::store::new_workflow_run{
      .id_                    = run_id,
      .definition_id_         = definition_id,
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = R"json({"value":42})json",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = "019d0000-0000-7000-8000-000000000011",
      .correlation_id_        = run_id,
      .started_payload_json_  = "{}",
      .created_at_            = workflow_time(1),
  });
  REQUIRE(created.has_value());
  auto runnable = repository.transition_run(centurion::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::store::run_status::pending,
      .expected_sequence_  = 1,
      .target_status_      = centurion::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "019d0000-0000-7000-8000-000000000012",
      .event_type_         = "workflow.runnable",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run_id,
      .payload_json_       = "{}",
      .created_at_         = workflow_time(2),
  });
  REQUIRE(runnable.has_value());
  return run_id;
}

class identifier_sequence {
  std::uint64_t _next{0x20};

public:
  auto operator()() -> std::string {
    return std::format("019d0000-0000-7000-8000-{:012x}", _next++);
  }
};

auto successful_evaluator(std::shared_ptr<std::atomic_size_t> calls) -> centurion::workflow::evaluator {
  return [calls = std::move(calls)](
             centurion::workflow::evaluation_context context) -> centurion::async::task<centurion::workflow::evaluation_result> {
    calls->fetch_add(1, std::memory_order_acq_rel);
    if (context.history_.size() != 2U) {
      throw std::runtime_error("evaluator did not receive the pre-claim history");
    }
    co_await centurion::async::reschedule();
    co_return centurion::workflow::evaluation_result{
        .status_            = centurion::workflow::evaluation_status::completed,
        .result_json_       = context.run_.input_json_,
        .error_json_        = std::nullopt,
        .replayed_commands_ = {},
        .activity_          = std::nullopt,
    };
  };
}

auto scheduling_evaluator() -> centurion::workflow::evaluator {
  return [](centurion::workflow::evaluation_context context) -> centurion::async::task<centurion::workflow::evaluation_result> {
    co_return centurion::workflow::evaluation_result{
        .status_            = centurion::workflow::evaluation_status::schedule_activity,
        .result_json_       = std::nullopt,
        .error_json_        = std::nullopt,
        .replayed_commands_ = {},
        .activity_ =
            centurion::workflow::activity_command{
                .command_key_                = "echo-once",
                .activity_type_              = "fake.echo",
                .effect_                     = centurion::store::activity_effect::pure,
                .idempotency_key_            = std::nullopt,
                .reconciliation_policy_json_ = "{}",
                .late_result_policy_json_    = "{}",
                .input_json_                 = context.run_.input_json_,
                .input_sha256_               = std::string(64, 'a'),
                .retry_policy_json_          = R"json({"max_attempts":1})json",
                .timeout_at_                 = std::nullopt,
            },
    };
  };
}

auto capture_supervisor(centurion::workflow::workflow_supervisor&                                       supervisor,
                        std::shared_ptr<std::optional<std::expected<void, centurion::workflow::error>>> outcome)
    -> centurion::async::task<void> {
  *outcome = co_await supervisor.run();
}

} // namespace

TEST_CASE("evaluator registry enforces one owner per engine version", "[workflow][registry]") {
  centurion::workflow::evaluator_registry registry;
  auto                                    calls = std::make_shared<std::atomic_size_t>(0);
  REQUIRE(registry
              .register_evaluator(centurion::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = successful_evaluator(calls),
              })
              .has_value());
  auto duplicate = registry.register_evaluator(centurion::workflow::evaluator_registration{
      .engine_version_ = "fake-1",
      .handler_        = successful_evaluator(calls),
  });
  REQUIRE_FALSE(duplicate.has_value());
  CHECK(duplicate.error().code() == centurion::workflow::error_code::duplicate_engine);
  CHECK(registry.size() == 1U);
}

TEST_CASE("workflow worker claims and completes one compatible runnable run", "[workflow][worker][durable]") {
  workflow_workspace                      workspace;
  auto                                    database = open_database(workspace.database_path());
  centurion::store::workflow_repository   repository(database);
  centurion::store::activity_repository   activities(database);
  const auto                              run_id = seed_runnable(repository);
  centurion::workflow::evaluator_registry registry;
  auto                                    calls = std::make_shared<std::atomic_size_t>(0);
  REQUIRE(registry
              .register_evaluator(centurion::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = successful_evaluator(calls),
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());
  centurion::async::manual_executor executor;
  centurion::async::task_scope      scope(executor);

  auto dispatched = worker->dispatch_one(scope);
  REQUIRE(dispatched.has_value());
  REQUIRE(*dispatched);
  auto joined = scope.join();
  CHECK(joined.failures_.empty());
  CHECK(worker->active() == 0U);
  CHECK(calls->load(std::memory_order_acquire) == 1U);

  auto run = repository.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::completed);
  CHECK((**run).result_json_ == R"json({"value":42})json");
  CHECK((**run).last_event_sequence_ == 4U);
  CHECK((**run).replay_count_ == 1U);
  auto redispatched = worker->dispatch_one(scope);
  REQUIRE(redispatched.has_value());
  CHECK_FALSE(*redispatched);
}

TEST_CASE("workflow worker leaves unsupported engine versions runnable", "[workflow][worker][compatibility]") {
  workflow_workspace                      workspace;
  auto                                    database = open_database(workspace.database_path());
  centurion::store::workflow_repository   repository(database);
  centurion::store::activity_repository   activities(database);
  const auto                              run_id = seed_runnable(repository, "lua-unknown");
  centurion::workflow::evaluator_registry registry;
  auto                                    calls = std::make_shared<std::atomic_size_t>(0);
  REQUIRE(registry
              .register_evaluator(centurion::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = successful_evaluator(calls),
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());
  centurion::async::manual_executor executor;
  centurion::async::task_scope      scope(executor);

  auto dispatched = worker->dispatch_one(scope);
  REQUIRE(dispatched.has_value());
  CHECK_FALSE(*dispatched);
  auto run = repository.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::runnable);
  CHECK((**run).last_event_sequence_ == 2U);
  CHECK(calls->load(std::memory_order_acquire) == 0U);
}

TEST_CASE("workflow evaluation atomically schedules one durable activity command", "[workflow][worker][command]") {
  workflow_workspace                      workspace;
  auto                                    database = open_database(workspace.database_path());
  centurion::store::workflow_repository   repository(database);
  centurion::store::activity_repository   activities(database);
  const auto                              run_id = seed_runnable(repository);
  centurion::workflow::evaluator_registry registry;
  REQUIRE(registry
              .register_evaluator(centurion::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = scheduling_evaluator(),
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());
  centurion::async::manual_executor executor;
  centurion::async::task_scope      scope(executor);

  auto dispatched = worker->dispatch_one(scope);
  REQUIRE(dispatched.has_value());
  REQUIRE(*dispatched);
  auto joined = scope.join();
  CHECK(joined.failures_.empty());

  auto run = repository.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::waiting_activity);
  CHECK((**run).last_event_sequence_ == 4U);
  CHECK((**run).replay_count_ == 1U);
  auto history = repository.events(run_id);
  REQUIRE(history.has_value());
  REQUIRE(history->size() == 4U);
  REQUIRE(history->back().activity_id_.has_value());
  CHECK(history->back().event_type_ == "activity.scheduled");
  CHECK(history->back().command_key_ == "echo-once");
  auto activity = activities.find(*history->back().activity_id_);
  REQUIRE(activity.has_value());
  REQUIRE(activity->has_value());
  CHECK((**activity).status_ == centurion::store::activity_status::pending);
  CHECK((**activity).input_json_ == R"json({"value":42})json");

  auto redispatched = worker->dispatch_one(scope);
  REQUIRE(redispatched.has_value());
  CHECK_FALSE(*redispatched);
  auto unchanged = repository.events(run_id);
  REQUIRE(unchanged.has_value());
  CHECK(unchanged->size() == 4U);
}

TEST_CASE("workflow command mismatch becomes nondeterministic without a new effect", "[workflow][replay][mismatch]") {
  workflow_workspace                    workspace;
  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository repository(database);
  centurion::store::activity_repository activities(database);
  const auto                            run_id  = seed_runnable(repository);
  auto                                  running = repository.transition_run(centurion::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "019d0000-0000-7000-8000-000000000030",
      .event_type_         = "workflow.running",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run_id,
      .payload_json_       = "{}",
      .created_at_         = workflow_time(3),
  });
  REQUIRE(running.has_value());
  const auto activity_id = std::string("019d0000-0000-7000-8000-000000000031");
  REQUIRE(activities
              .schedule(centurion::store::schedule_activity_request{
                  .id_                         = activity_id,
                  .run_id_                     = run_id,
                  .command_key_                = "echo-once",
                  .activity_type_              = "fake.echo",
                  .effect_                     = centurion::store::activity_effect::pure,
                  .idempotency_key_            = std::nullopt,
                  .reconciliation_policy_json_ = "{}",
                  .late_result_policy_json_    = "{}",
                  .input_json_                 = R"json({"value":42})json",
                  .input_sha256_               = std::string(64, 'a'),
                  .retry_policy_json_          = R"json({"max_attempts":1})json",
                  .timeout_at_                 = std::nullopt,
                  .expected_run_status_        = centurion::store::run_status::running,
                  .expected_run_sequence_      = running->last_event_sequence_,
                  .event_id_                   = "019d0000-0000-7000-8000-000000000032",
                  .correlation_id_             = run_id,
                  .event_payload_json_         = "{}",
                  .created_at_                 = workflow_time(4),
              })
              .has_value());
  auto claim = activities.claim_next(centurion::store::claim_activity_request{
      .worker_id_        = "workflow-replay-test",
      .attempt_id_       = "019d0000-0000-7000-8000-000000000033",
      .now_              = workflow_time(5),
      .lease_expires_at_ = workflow_time(100),
  });
  REQUIRE(claim.has_value());
  REQUIRE(claim->has_value());
  REQUIRE(activities
              .complete(centurion::store::complete_activity_request{
                  .activity_id_        = activity_id,
                  .attempt_id_         = (**claim).attempt_.id_,
                  .worker_id_          = (**claim).attempt_.worker_id_,
                  .lease_generation_   = (**claim).activity_.lease_generation_,
                  .result_json_        = R"json({"value":42})json",
                  .event_id_           = "019d0000-0000-7000-8000-000000000034",
                  .correlation_id_     = run_id,
                  .event_payload_json_ = "{}",
                  .completed_at_       = workflow_time(6),
              })
              .has_value());

  centurion::workflow::evaluator_registry registry;
  REQUIRE(registry
              .register_evaluator(centurion::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = [](centurion::workflow::evaluation_context context)
                      -> centurion::async::task<centurion::workflow::evaluation_result> {
                    co_return centurion::workflow::evaluation_result{
                        .status_            = centurion::workflow::evaluation_status::completed,
                        .result_json_       = context.run_.input_json_,
                        .error_json_        = std::nullopt,
                        .replayed_commands_ = {centurion::workflow::activity_command{
                            .command_key_                = "echo-once",
                            .activity_type_              = "fake.echo",
                            .effect_                     = centurion::store::activity_effect::pure,
                            .idempotency_key_            = std::nullopt,
                            .reconciliation_policy_json_ = "{}",
                            .late_result_policy_json_    = "{}",
                            .input_json_                 = context.run_.input_json_,
                            .input_sha256_               = std::string(64, 'b'),
                            .retry_policy_json_          = R"json({"max_attempts":1})json",
                            .timeout_at_                 = std::nullopt,
                        }},
                        .activity_          = std::nullopt,
                    };
                  },
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());
  centurion::async::manual_executor executor;
  centurion::async::task_scope      scope(executor);
  auto                              dispatched = worker->dispatch_one(scope);
  REQUIRE(dispatched.has_value());
  REQUIRE(*dispatched);
  CHECK(scope.join().failures_.empty());

  auto run = repository.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::nondeterministic);
  CHECK((**run).last_event_sequence_ == 7U);
  CHECK((**run).replay_count_ == 2U);
  auto history = repository.events(run_id);
  REQUIRE(history.has_value());
  CHECK(std::ranges::count(*history, "activity.scheduled", &centurion::store::workflow_event::event_type_) == 1);
  CHECK(history->back().event_type_ == "workflow.nondeterministic");
  auto attempts = activities.attempts(activity_id);
  REQUIRE(attempts.has_value());
  CHECK(attempts->size() == 1U);
}

TEST_CASE("workflow supervisor shutdown leaves an in-flight evaluation recoverable", "[workflow][supervisor][shutdown]") {
  workflow_workspace                      workspace;
  auto                                    database = open_database(workspace.database_path());
  centurion::store::workflow_repository   repository(database);
  centurion::store::activity_repository   activities(database);
  const auto                              run_id = seed_runnable(repository);
  centurion::workflow::evaluator_registry registry;
  REQUIRE(registry
              .register_evaluator(centurion::workflow::evaluator_registration{
                  .engine_version_ = "fake-1",
                  .handler_        = [](centurion::workflow::evaluation_context context)
                      -> centurion::async::task<centurion::workflow::evaluation_result> {
                    co_await centurion::async::sleep_for(std::chrono::hours(1));
                    co_return centurion::workflow::evaluation_result{
                        .status_            = centurion::workflow::evaluation_status::completed,
                        .result_json_       = context.run_.input_json_,
                        .error_json_        = std::nullopt,
                        .replayed_commands_ = {},
                        .activity_          = std::nullopt,
                    };
                  },
              })
              .has_value());
  identifier_sequence identifiers;
  auto                worker = centurion::workflow::workflow_worker::create(
      repository, activities, registry, [] { return workflow_time(10); }, [&identifiers] { return identifiers(); });
  REQUIRE(worker.has_value());
  centurion::async::manual_executor executor;
  auto supervisor = centurion::workflow::workflow_supervisor::create(*worker,
                                                                     centurion::workflow::supervisor_config{
                                                                         .max_concurrency_ = 1,
                                                                         .poll_interval_   = std::chrono::milliseconds(10),
                                                                     },
                                                                     executor);
  REQUIRE(supervisor.has_value());
  auto                         outcome = std::make_shared<std::optional<std::expected<void, centurion::workflow::error>>>();
  centurion::async::task_scope daemon_scope(executor);
  REQUIRE(daemon_scope.spawn(capture_supervisor(*supervisor, outcome)));
  executor.run_until_idle();
  CHECK(worker->active() == 1U);

  daemon_scope.request_stop();
  auto joined = daemon_scope.join();
  CHECK(joined.failures_.empty());
  REQUIRE(outcome->has_value());
  CHECK(outcome->value().has_value());
  CHECK(worker->active() == 0U);
  auto run = repository.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::running);
  CHECK((**run).last_event_sequence_ == 3U);
}
