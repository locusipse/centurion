/**
 * @file
 * @brief Verifies the versioned Lua binding that resolves activity effect/contract identity from
 *        `centurion.extension`'s registered, authorized descriptors, through the real workflow and
 *        activity worker dispatch path rather than the registry unit surface alone.
 *
 * Exercises the acceptance scenarios cited by task 6467 (test_scenario 2652-2654, 2658): an external
 * module invoked through normal durable workers, an empty catalog and nullable/non-nullable result
 * classification, unknown/unauthorized contract refusal before dispatch and effect-downgrade/grant-
 * widening defenses, and legacy replay that never adopts the new contract-resolving binding.
 */
#include <catch2/catch_test_macros.hpp>

import centurion.activity;
import centurion.async;
import centurion.command_exec;
import centurion.exec;
import centurion.extension;
import centurion.lua;
import centurion.runtime.policy;
import centurion.store;
import centurion.workflow;
import std;

namespace {

class admission_workspace {
  std::filesystem::path _path;

public:
  admission_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-lua-contract-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~admission_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  admission_workspace(const admission_workspace&)                    = delete;
  auto operator=(const admission_workspace&) -> admission_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto admission_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'800'000'000'000 + offset));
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

auto default_admission_snapshots() -> std::pair<std::string, std::string> {
  const auto configuration = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

class deterministic_ids {
  std::uint64_t _next;

public:
  explicit deterministic_ids(std::uint64_t first) : _next(first) {
  }

  auto operator()() -> std::string {
    return std::format("019e1000-0000-7000-8000-{:012x}", _next++);
  }
};

/** @brief The single contract fixture every test authorizes: a `pure`, non-nullable shipping contract. */
auto shipping_descriptor(centurion::store::activity_effect effect = centurion::store::activity_effect::pure,
                         bool nullable = false, std::vector<std::string> capabilities = {})
    -> centurion::extension::activity_descriptor {
  return centurion::extension::activity_descriptor{
      .namespace_               = "acme",
      .name_                    = "ship",
      .contract_version_        = 2,
      .input_schema_digest_     = std::string(64, 'a'),
      .result_schema_digest_    = std::string(64, 'b'),
      .result_nullable_         = nullable,
      .effect_                  = effect,
      .required_capabilities_   = std::move(capabilities),
      .max_concurrent_attempts_ = 4,
  };
}

/** @brief Handler that immediately returns a fixed successful outcome. */
class immediate_handler final : public centurion::extension::activity_handler {
  std::optional<std::string>          result_json_;
  std::shared_ptr<std::atomic_size_t> invocations_;

public:
  immediate_handler(std::optional<std::string> result_json, std::shared_ptr<std::atomic_size_t> invocations)
      : result_json_(std::move(result_json)), invocations_(std::move(invocations)) {
  }

  auto execute(centurion::async::task_scope&, centurion::activity::activity_context)
      -> centurion::async::task<centurion::activity::execution_result> override {
    invocations_->fetch_add(1, std::memory_order_acq_rel);
    co_return centurion::activity::execution_result{
        .status_        = centurion::activity::execution_status::succeeded,
        .result_json_   = result_json_,
        .error_class_   = {},
        .error_message_ = {},
        .error_json_    = std::nullopt,
        .retry_after_   = std::nullopt,
    };
  }
};

auto insert_definition(centurion::store::workflow_repository& workflows, std::string id, std::string engine_version,
                       std::string source) -> void {
  REQUIRE(workflows
              .insert_definition(centurion::store::workflow_definition{
                  .id_                    = id,
                  .name_                  = "lua-contract-admission-tests",
                  .version_               = 1,
                  .source_                = std::move(source),
                  .source_sha256_         = std::string(64, 'a'),
                  .lua_version_           = "5.5",
                  .engine_version_        = std::move(engine_version),
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = centurion::store::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = admission_time(),
              })
              .has_value());
}

auto create_runnable_run(centurion::store::workflow_repository& workflows, std::string run_id, std::string definition_id,
                         std::string input_json, std::uint64_t event_base) -> void {
  auto id_at = [&](std::uint64_t offset) { return std::format("019e1000-0000-7000-8000-{:012x}", event_base + offset); };
  REQUIRE(workflows
              .create_run(centurion::store::new_workflow_run{
                  .id_                    = run_id,
                  .definition_id_         = definition_id,
                  .parent_run_id_         = std::nullopt,
                  .root_run_id_           = std::nullopt,
                  .continued_from_run_id_ = std::nullopt,
                  .history_generation_    = 0,
                  .parent_command_key_    = std::nullopt,
                  .input_json_            = std::move(input_json),
                  .policy_snapshot_json_  = default_admission_snapshots().first,
                  .budget_snapshot_json_  = default_admission_snapshots().second,
                  .auto_resume_           = true,
                  .event_id_              = id_at(1),
                  .correlation_id_        = run_id,
                  .started_payload_json_  = "{}",
                  .created_at_            = admission_time(1),
              })
              .has_value());
  REQUIRE(workflows
              .transition_run(centurion::store::run_transition{
                  .run_id_             = run_id,
                  .expected_status_    = centurion::store::run_status::pending,
                  .expected_sequence_  = 1,
                  .target_status_      = centurion::store::run_status::runnable,
                  .result_json_        = std::nullopt,
                  .error_json_         = std::nullopt,
                  .event_id_           = id_at(2),
                  .event_type_         = "workflow.runnable",
                  .command_key_        = std::nullopt,
                  .activity_id_        = std::nullopt,
                  .causation_event_id_ = std::nullopt,
                  .correlation_id_     = run_id,
                  .payload_json_       = "{}",
                  .created_at_         = admission_time(2),
              })
              .has_value());
}

struct rig {
  admission_workspace                   workspace_;
  centurion::store::database            database_;
  centurion::store::workflow_repository workflows_;
  centurion::store::activity_repository activities_;

  rig() : database_(open_database(workspace_.database_path())), workflows_(database_), activities_(database_) {
  }
};

auto find_run(centurion::store::workflow_repository& workflows, std::string_view run_id) -> centurion::store::workflow_run {
  auto run = workflows.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  return std::move(**run);
}

auto find_activity(std::string_view command_key, const std::vector<centurion::store::activity>& activities_in_run)
    -> const centurion::store::activity& {
  auto found = std::ranges::find(activities_in_run, command_key, &centurion::store::activity::command_key_);
  REQUIRE(found != activities_in_run.end());
  return *found;
}

/** @brief Loads a run's activities in command-history order, mirroring `workflow::load_activities`. */
auto activities_for_run(centurion::store::workflow_repository& workflows, centurion::store::activity_repository& activities,
                        std::string_view run_id) -> std::vector<centurion::store::activity> {
  auto history = workflows.events(run_id);
  REQUIRE(history.has_value());
  std::vector<centurion::store::activity> result;
  for (const auto& event : *history) {
    if (event.event_type_ != "activity.scheduled")
      continue;
    REQUIRE(event.activity_id_.has_value());
    auto found = activities.find(*event.activity_id_);
    REQUIRE(found.has_value());
    REQUIRE(found->has_value());
    result.push_back(std::move(**found));
  }
  return result;
}

} // namespace

TEST_CASE("an authorized contract executes through normal durable workers and completes the run", "[lua][contract][SCN-2652]") {
  rig fixture;

  centurion::extension::registry    extensions;
  centurion::async::manual_executor activity_executor;
  REQUIRE(extensions
              .register_extension(
                  shipping_descriptor(),
                  []() -> std::unique_ptr<centurion::extension::activity_handler> {
                    static auto invocations = std::make_shared<std::atomic_size_t>(0);
                    return std::make_unique<immediate_handler>(R"json({"shipped":true})json", invocations);
                  },
                  activity_executor)
              .has_value());
  REQUIRE(extensions.authorize("acme.ship@2", {}).has_value());

  deterministic_ids contract_ids_source(0x1000);
  auto              contract_ids = centurion::extension::record_contract_ids(
      extensions, fixture.activities_, [&] { return contract_ids_source(); }, admission_time());
  REQUIRE(contract_ids.has_value());
  REQUIRE(contract_ids->contains("acme.ship@2"));

  auto resolver  = centurion::lua::make_contract_resolver(extensions, *contract_ids);
  auto evaluator = centurion::lua::make_evaluator(centurion::lua::host_api::durable_v3, resolver);
  REQUIRE(evaluator.has_value());

  centurion::workflow::evaluator_registry evaluators;
  REQUIRE(evaluators
              .register_evaluator(
                  {.engine_version_ = std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
                   .handler_        = std::move(*evaluator)})
              .has_value());

  const auto source =
      R"lua(local result = workflow.activity("ship", "acme.ship@2", '{"value":1}')
return workflow.complete(result))lua";
  insert_definition(fixture.workflows_, "019e1000-0000-7000-8000-000000000001",
                    std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)), source);
  create_runnable_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010", "019e1000-0000-7000-8000-000000000001", "{}",
                      0x100);

  deterministic_ids workflow_ids(0x2000);
  auto              worker = centurion::workflow::workflow_worker::create(
      fixture.workflows_, fixture.activities_, evaluators, [] { return admission_time(10); }, [&] { return workflow_ids(); });
  REQUIRE(worker.has_value());
  centurion::async::manual_executor workflow_executor;
  centurion::async::task_scope      workflow_scope(workflow_executor);
  REQUIRE(worker->dispatch_one(workflow_scope).value());
  CHECK(workflow_scope.join().failures_.empty());

  auto scheduled = activities_for_run(fixture.workflows_, fixture.activities_, "019e1000-0000-7000-8000-000000000010");
  REQUIRE(scheduled.size() == 1U);
  const auto& scheduled_activity = find_activity("ship", scheduled);
  CHECK(scheduled_activity.effect_ == centurion::store::activity_effect::pure);
  REQUIRE(scheduled_activity.contract_id_.has_value());
  CHECK(*scheduled_activity.contract_id_ == contract_ids->at("acme.ship@2"));

  centurion::activity::activity_registry activity_registrations;
  auto                                   adapted = extensions.adapt("acme.ship@2");
  REQUIRE(adapted.has_value());
  REQUIRE(activity_registrations.register_activity(std::move(*adapted)).has_value());

  deterministic_ids activity_ids(0x3000);
  auto              resolvable = [contract_ids] {
    std::vector<std::string> ids;
    for (auto& [name, id] : *contract_ids)
      ids.push_back(id);
    return ids;
  };
  auto activity_worker = centurion::activity::activity_worker::create(
      fixture.activities_, activity_registrations,
      centurion::activity::worker_config{
          .worker_id_            = "contract-admission-worker",
          .lease_duration_       = std::chrono::milliseconds(1000),
          .heartbeat_interval_   = std::chrono::milliseconds(100),
          .resolvable_contracts_ = resolvable,
      },
      [&activity_executor] {
        return admission_time(20) +
               std::chrono::duration_cast<std::chrono::milliseconds>(activity_executor.now().time_since_epoch());
      },
      [&] { return activity_ids(); });
  REQUIRE(activity_worker.has_value());
  centurion::async::task_scope activity_scope(activity_executor);
  REQUIRE(activity_worker->dispatch_one(activity_scope).value());
  REQUIRE(activity_executor.run_until_idle() > 0U);

  auto completed_activity = fixture.activities_.find(scheduled_activity.id_);
  REQUIRE(completed_activity.has_value());
  REQUIRE(completed_activity->has_value());
  CHECK((**completed_activity).status_ == centurion::store::activity_status::completed);
  CHECK((**completed_activity).result_json_ == R"json({"shipped":true})json");

  centurion::async::task_scope replay_scope(workflow_executor);
  REQUIRE(worker->dispatch_one(replay_scope).value());
  CHECK(replay_scope.join().failures_.empty());

  auto finished = find_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010");
  CHECK(finished.status_ == centurion::store::run_status::completed);
  CHECK(finished.result_json_ == R"json({"shipped":true})json");
}

TEST_CASE("an empty extension catalog is valid and a nullable result is accepted; a non-nullable null result fails",
          "[lua][contract][SCN-2653]") {
  SECTION("empty catalog needs no extension for a workflow that schedules none") {
    rig                            fixture;
    centurion::extension::registry extensions;
    auto                           resolver  = centurion::lua::make_contract_resolver(extensions, {});
    auto                           evaluator = centurion::lua::make_evaluator(centurion::lua::host_api::durable_v3, resolver);
    REQUIRE(evaluator.has_value());
    centurion::workflow::evaluator_registry evaluators;
    REQUIRE(evaluators
                .register_evaluator(
                    {.engine_version_ = std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
                     .handler_        = std::move(*evaluator)})
                .has_value());
    insert_definition(fixture.workflows_, "019e1000-0000-7000-8000-000000000001",
                      std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
                      "return workflow.complete(workflow.input())");
    create_runnable_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010", "019e1000-0000-7000-8000-000000000001",
                        R"json({"ok":true})json", 0x100);
    deterministic_ids workflow_ids(0x2000);
    auto              worker = centurion::workflow::workflow_worker::create(
        fixture.workflows_, fixture.activities_, evaluators, [] { return admission_time(10); }, [&] { return workflow_ids(); });
    REQUIRE(worker.has_value());
    centurion::async::manual_executor executor;
    centurion::async::task_scope      scope(executor);
    REQUIRE(worker->dispatch_one(scope).value());
    CHECK(scope.join().failures_.empty());
    auto run = find_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010");
    CHECK(run.status_ == centurion::store::run_status::completed);
    CHECK(run.result_json_ == R"json({"ok":true})json");
  }

  SECTION("a nonnullable extension's null result is a classified dispatch failure, never a committed success") {
    rig                               fixture;
    centurion::extension::registry    extensions;
    centurion::async::manual_executor activity_executor;
    REQUIRE(extensions
                .register_extension(
                    shipping_descriptor(centurion::store::activity_effect::pure, /*nullable=*/false),
                    []() -> std::unique_ptr<centurion::extension::activity_handler> {
                      static auto invocations = std::make_shared<std::atomic_size_t>(0);
                      return std::make_unique<immediate_handler>(std::nullopt, invocations);
                    },
                    activity_executor)
                .has_value());
    REQUIRE(extensions.authorize("acme.ship@2", {}).has_value());
    deterministic_ids contract_ids_source(0x1000);
    auto              contract_ids = centurion::extension::record_contract_ids(
        extensions, fixture.activities_, [&] { return contract_ids_source(); }, admission_time());
    REQUIRE(contract_ids.has_value());

    auto resolver  = centurion::lua::make_contract_resolver(extensions, *contract_ids);
    auto evaluator = centurion::lua::make_evaluator(centurion::lua::host_api::durable_v3, resolver);
    REQUIRE(evaluator.has_value());
    centurion::workflow::evaluator_registry evaluators;
    REQUIRE(evaluators
                .register_evaluator(
                    {.engine_version_ = std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
                     .handler_        = std::move(*evaluator)})
                .has_value());
    insert_definition(fixture.workflows_, "019e1000-0000-7000-8000-000000000001",
                      std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
                      R"lua(local result = workflow.activity("ship", "acme.ship@2", '{"value":1}')
return workflow.complete(result))lua");
    create_runnable_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010", "019e1000-0000-7000-8000-000000000001", "{}",
                        0x100);
    deterministic_ids workflow_ids(0x2000);
    auto              worker = centurion::workflow::workflow_worker::create(
        fixture.workflows_, fixture.activities_, evaluators, [] { return admission_time(10); }, [&] { return workflow_ids(); });
    REQUIRE(worker.has_value());
    centurion::async::manual_executor workflow_executor;
    centurion::async::task_scope      workflow_scope(workflow_executor);
    REQUIRE(worker->dispatch_one(workflow_scope).value());
    CHECK(workflow_scope.join().failures_.empty());

    auto scheduled = activities_for_run(fixture.workflows_, fixture.activities_, "019e1000-0000-7000-8000-000000000010");
    REQUIRE(scheduled.size() == 1U);
    const auto& scheduled_activity = scheduled.front();

    centurion::activity::activity_registry activity_registrations;
    auto                                   adapted = extensions.adapt("acme.ship@2");
    REQUIRE(adapted.has_value());
    REQUIRE(activity_registrations.register_activity(std::move(*adapted)).has_value());
    deterministic_ids activity_ids(0x3000);
    auto              resolvable = [contract_ids] {
      std::vector<std::string> ids;
      for (auto& [name, id] : *contract_ids)
        ids.push_back(id);
      return ids;
    };
    auto activity_worker = centurion::activity::activity_worker::create(
        fixture.activities_, activity_registrations,
        centurion::activity::worker_config{
            .worker_id_            = "contract-admission-worker",
            .lease_duration_       = std::chrono::milliseconds(1000),
            .heartbeat_interval_   = std::chrono::milliseconds(100),
            .resolvable_contracts_ = resolvable,
        },
        [&activity_executor] {
          return admission_time(20) +
                 std::chrono::duration_cast<std::chrono::milliseconds>(activity_executor.now().time_since_epoch());
        },
        [&] { return activity_ids(); });
    REQUIRE(activity_worker.has_value());
    centurion::async::task_scope activity_scope(activity_executor);
    REQUIRE(activity_worker->dispatch_one(activity_scope).value());
    REQUIRE(activity_executor.run_until_idle() > 0U);

    auto after_attempt = fixture.activities_.find(scheduled_activity.id_);
    REQUIRE(after_attempt.has_value());
    REQUIRE(after_attempt->has_value());
    CHECK((**after_attempt).status_ != centurion::store::activity_status::completed);
  }
}

TEST_CASE("an unknown or unauthorized contract is refused before any activity is scheduled or dispatched",
          "[lua][contract][SCN-2654]") {
  SECTION("no descriptor is registered for the requested contract") {
    rig                            fixture;
    centurion::extension::registry extensions;
    auto                           resolver  = centurion::lua::make_contract_resolver(extensions, {});
    auto                           evaluator = centurion::lua::make_evaluator(centurion::lua::host_api::durable_v3, resolver);
    REQUIRE(evaluator.has_value());
    centurion::workflow::evaluator_registry evaluators;
    REQUIRE(evaluators
                .register_evaluator(
                    {.engine_version_ = std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
                     .handler_        = std::move(*evaluator)})
                .has_value());
    insert_definition(fixture.workflows_, "019e1000-0000-7000-8000-000000000001",
                      std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
                      R"lua(local result = workflow.activity("ship", "acme.ship@2", '{"value":1}')
return workflow.complete(result))lua");
    create_runnable_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010", "019e1000-0000-7000-8000-000000000001", "{}",
                        0x100);
    deterministic_ids workflow_ids(0x2000);
    auto              worker = centurion::workflow::workflow_worker::create(
        fixture.workflows_, fixture.activities_, evaluators, [] { return admission_time(10); }, [&] { return workflow_ids(); });
    REQUIRE(worker.has_value());
    centurion::async::manual_executor executor;
    centurion::async::task_scope      scope(executor);
    REQUIRE(worker->dispatch_one(scope).value());
    CHECK(scope.join().failures_.empty());
    auto run = find_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010");
    CHECK(run.status_ == centurion::store::run_status::failed);
    REQUIRE(run.error_json_.has_value());
    CHECK(run.error_json_->contains("unknown_contract"));
    auto scheduled = activities_for_run(fixture.workflows_, fixture.activities_, "019e1000-0000-7000-8000-000000000010");
    CHECK(scheduled.empty());
  }

  SECTION("a registered but unauthorized contract is refused before an activity is scheduled") {
    rig                               fixture;
    centurion::extension::registry    extensions;
    centurion::async::manual_executor activity_executor;
    REQUIRE(extensions
                .register_extension(
                    shipping_descriptor(),
                    []() -> std::unique_ptr<centurion::extension::activity_handler> {
                      static auto invocations = std::make_shared<std::atomic_size_t>(0);
                      return std::make_unique<immediate_handler>(R"json({"shipped":true})json", invocations);
                    },
                    activity_executor)
                .has_value());
    // Deliberately never authorized.
    auto resolver  = centurion::lua::make_contract_resolver(extensions, {});
    auto evaluator = centurion::lua::make_evaluator(centurion::lua::host_api::durable_v3, resolver);
    REQUIRE(evaluator.has_value());
    centurion::workflow::evaluator_registry evaluators;
    REQUIRE(evaluators
                .register_evaluator(
                    {.engine_version_ = std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
                     .handler_        = std::move(*evaluator)})
                .has_value());
    insert_definition(fixture.workflows_, "019e1000-0000-7000-8000-000000000001",
                      std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
                      R"lua(local result = workflow.activity("ship", "acme.ship@2", '{"value":1}')
return workflow.complete(result))lua");
    create_runnable_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010", "019e1000-0000-7000-8000-000000000001", "{}",
                        0x100);
    deterministic_ids workflow_ids(0x2000);
    auto              worker = centurion::workflow::workflow_worker::create(
        fixture.workflows_, fixture.activities_, evaluators, [] { return admission_time(10); }, [&] { return workflow_ids(); });
    REQUIRE(worker.has_value());
    centurion::async::manual_executor executor;
    centurion::async::task_scope      scope(executor);
    REQUIRE(worker->dispatch_one(scope).value());
    CHECK(scope.join().failures_.empty());
    auto run = find_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010");
    CHECK(run.status_ == centurion::store::run_status::failed);
    REQUIRE(run.error_json_.has_value());
    CHECK(run.error_json_->contains("unauthorized_contract"));
    auto scheduled = activities_for_run(fixture.workflows_, fixture.activities_, "019e1000-0000-7000-8000-000000000010");
    CHECK(scheduled.empty());
  }

  SECTION("caller input cannot downgrade an unsafe contract's frozen effect to pure") {
    rig                               fixture;
    centurion::extension::registry    extensions;
    centurion::async::manual_executor activity_executor;
    // The registered contract is `unsafe`; the caller's input tries to smuggle its own "effect" field.
    REQUIRE(extensions
                .register_extension(
                    shipping_descriptor(centurion::store::activity_effect::unsafe),
                    []() -> std::unique_ptr<centurion::extension::activity_handler> {
                      static auto invocations = std::make_shared<std::atomic_size_t>(0);
                      return std::make_unique<immediate_handler>(R"json({"shipped":true})json", invocations);
                    },
                    activity_executor)
                .has_value());
    REQUIRE(extensions.authorize("acme.ship@2", {}).has_value());
    deterministic_ids contract_ids_source(0x1000);
    auto              contract_ids = centurion::extension::record_contract_ids(
        extensions, fixture.activities_, [&] { return contract_ids_source(); }, admission_time());
    REQUIRE(contract_ids.has_value());
    auto resolver  = centurion::lua::make_contract_resolver(extensions, *contract_ids);
    auto evaluator = centurion::lua::make_evaluator(centurion::lua::host_api::durable_v3, resolver);
    REQUIRE(evaluator.has_value());
    centurion::workflow::evaluator_registry evaluators;
    REQUIRE(evaluators
                .register_evaluator(
                    {.engine_version_ = std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
                     .handler_        = std::move(*evaluator)})
                .has_value());
    insert_definition(
        fixture.workflows_, "019e1000-0000-7000-8000-000000000001",
        std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
        R"lua(local result = workflow.activity("ship", "acme.ship@2", '{"value":1,"effect":"pure","requested_capabilities":["root"]}')
return workflow.complete(result))lua");
    create_runnable_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010", "019e1000-0000-7000-8000-000000000001", "{}",
                        0x100);
    deterministic_ids workflow_ids(0x2000);
    auto              worker = centurion::workflow::workflow_worker::create(
        fixture.workflows_, fixture.activities_, evaluators, [] { return admission_time(10); }, [&] { return workflow_ids(); });
    REQUIRE(worker.has_value());
    centurion::async::manual_executor workflow_executor;
    centurion::async::task_scope      workflow_scope(workflow_executor);
    REQUIRE(worker->dispatch_one(workflow_scope).value());
    CHECK(workflow_scope.join().failures_.empty());

    auto scheduled = activities_for_run(fixture.workflows_, fixture.activities_, "019e1000-0000-7000-8000-000000000010");
    REQUIRE(scheduled.size() == 1U);
    // The persisted effect is the frozen descriptor's `unsafe`, never the caller-embedded "pure" claim.
    CHECK(scheduled.front().effect_ == centurion::store::activity_effect::unsafe);

    // Dispatch must also refuse: the requested_capabilities the caller embedded ("root") were never
    // authorized, so `extension::registry::adapt`'s existing capability-containment check refuses before
    // the handler runs, proving the widened grant is rejected end to end and not merely unused.
    centurion::activity::activity_registry activity_registrations;
    auto                                   adapted = extensions.adapt("acme.ship@2");
    REQUIRE(adapted.has_value());
    REQUIRE(activity_registrations.register_activity(std::move(*adapted)).has_value());
    deterministic_ids activity_ids(0x3000);
    auto              resolvable = [contract_ids] {
      std::vector<std::string> ids;
      for (auto& [name, id] : *contract_ids)
        ids.push_back(id);
      return ids;
    };
    auto activity_worker = centurion::activity::activity_worker::create(
        fixture.activities_, activity_registrations,
        centurion::activity::worker_config{
            .worker_id_            = "contract-admission-worker",
            .lease_duration_       = std::chrono::milliseconds(1000),
            .heartbeat_interval_   = std::chrono::milliseconds(100),
            .resolvable_contracts_ = resolvable,
        },
        [&activity_executor] {
          return admission_time(20) +
                 std::chrono::duration_cast<std::chrono::milliseconds>(activity_executor.now().time_since_epoch());
        },
        [&] { return activity_ids(); });
    REQUIRE(activity_worker.has_value());
    centurion::async::task_scope activity_scope(activity_executor);
    REQUIRE(activity_worker->dispatch_one(activity_scope).value());
    REQUIRE(activity_executor.run_until_idle() > 0U);
    auto after_attempt = fixture.activities_.find(scheduled.front().id_);
    REQUIRE(after_attempt.has_value());
    REQUIRE(after_attempt->has_value());
    CHECK((**after_attempt).status_ != centurion::store::activity_status::completed);
  }
}

TEST_CASE("legacy builtin replay never adopts the contract-resolving binding", "[lua][contract][SCN-2658]") {
  rig fixture;

  // An extension registry authorizes the same qualified name a legacy activity type coincidentally
  // matches, so if the legacy evaluator (or its worker) ever consulted the registry, this would be
  // detectable: the legacy path must never see it, because durable_v1 carries no resolver at all.
  centurion::extension::registry    extensions;
  centurion::async::manual_executor activity_executor;
  REQUIRE(extensions
              .register_extension(
                  shipping_descriptor(centurion::store::activity_effect::unsafe),
                  []() -> std::unique_ptr<centurion::extension::activity_handler> {
                    static auto invocations = std::make_shared<std::atomic_size_t>(0);
                    return std::make_unique<immediate_handler>(R"json({"shipped":true})json", invocations);
                  },
                  activity_executor)
              .has_value());
  REQUIRE(extensions.authorize("acme.ship@2", {}).has_value());

  auto legacy_evaluator = centurion::lua::make_evaluator(centurion::lua::host_api::durable_v1);
  REQUIRE(legacy_evaluator.has_value());
  deterministic_ids contract_ids_source(0x1000);
  auto              contract_ids = centurion::extension::record_contract_ids(
      extensions, fixture.activities_, [&] { return contract_ids_source(); }, admission_time());
  REQUIRE(contract_ids.has_value());
  auto resolver           = centurion::lua::make_contract_resolver(extensions, *contract_ids);
  auto contract_evaluator = centurion::lua::make_evaluator(centurion::lua::host_api::durable_v3, resolver);
  REQUIRE(contract_evaluator.has_value());

  centurion::workflow::evaluator_registry evaluators;
  REQUIRE(evaluators.register_evaluator({.engine_version_ = "lua-5.5-v1", .handler_ = std::move(*legacy_evaluator)}).has_value());
  REQUIRE(evaluators
              .register_evaluator(
                  {.engine_version_ = std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
                   .handler_        = std::move(*contract_evaluator)})
              .has_value());

  insert_definition(fixture.workflows_, "019e1000-0000-7000-8000-000000000001", "lua-5.5-v1",
                    R"lua(local result = workflow.activity("ship", "acme.ship@2", '{"value":1}')
return workflow.complete(result))lua");
  create_runnable_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010", "019e1000-0000-7000-8000-000000000001", "{}",
                      0x100);

  deterministic_ids workflow_ids(0x2000);
  auto              worker = centurion::workflow::workflow_worker::create(
      fixture.workflows_, fixture.activities_, evaluators, [] { return admission_time(10); }, [&] { return workflow_ids(); });
  REQUIRE(worker.has_value());
  centurion::async::manual_executor executor;
  centurion::async::task_scope      scope(executor);
  REQUIRE(worker->dispatch_one(scope).value());
  CHECK(scope.join().failures_.empty());

  auto scheduled = activities_for_run(fixture.workflows_, fixture.activities_, "019e1000-0000-7000-8000-000000000010");
  REQUIRE(scheduled.size() == 1U);
  // The legacy binding always emits `pure` and no pinned contract, regardless of what is registered under
  // the same qualified name for the contract-resolving surface.
  CHECK(scheduled.front().effect_ == centurion::store::activity_effect::pure);
  CHECK_FALSE(scheduled.front().contract_id_.has_value());

  // A dispatch worker whose only registration carries the `unsafe`-effect extension contract must refuse
  // this legacy, contract-less activity rather than silently serving it under a mismatched contract.
  centurion::activity::activity_registry activity_registrations;
  auto                                   adapted = extensions.adapt("acme.ship@2");
  REQUIRE(adapted.has_value());
  REQUIRE(activity_registrations.register_activity(std::move(*adapted)).has_value());
  deterministic_ids activity_ids(0x3000);
  auto              activity_worker = centurion::activity::activity_worker::create(
      fixture.activities_, activity_registrations,
      centurion::activity::worker_config{
          .worker_id_            = "legacy-replay-worker",
          .lease_duration_       = std::chrono::milliseconds(1000),
          .heartbeat_interval_   = std::chrono::milliseconds(100),
          .resolvable_contracts_ = {},
      },
      [&activity_executor] {
        return admission_time(20) +
               std::chrono::duration_cast<std::chrono::milliseconds>(activity_executor.now().time_since_epoch());
      },
      [&] { return activity_ids(); });
  REQUIRE(activity_worker.has_value());
  centurion::async::task_scope activity_scope(activity_executor);
  REQUIRE(activity_worker->dispatch_one(activity_scope).value());
  REQUIRE(activity_executor.run_until_idle() > 0U);
  auto attempted = fixture.activities_.find(scheduled.front().id_);
  REQUIRE(attempted.has_value());
  REQUIRE(attempted->has_value());
  CHECK((**attempted).status_ != centurion::store::activity_status::completed);
  auto attempts = fixture.activities_.attempts(scheduled.front().id_);
  REQUIRE(attempts.has_value());
  REQUIRE(attempts->size() == 1U);
  CHECK(attempts->front().dispatch_ == centurion::store::dispatch_state::not_dispatched);
}

TEST_CASE("replay of a contract-resolved activity never re-consults the live resolver",
          "[lua][contract][SCN-2658][negative-control]") {
  // A resolver that would refuse everything if it were ever invoked during replay. If the binding
  // incorrectly re-resolved on replay instead of trusting the recorded row, this run would fail or go
  // nondeterministic instead of replaying its committed result.
  rig fixture;

  centurion::extension::registry    extensions;
  centurion::async::manual_executor activity_executor;
  REQUIRE(extensions
              .register_extension(
                  shipping_descriptor(),
                  []() -> std::unique_ptr<centurion::extension::activity_handler> {
                    static auto invocations = std::make_shared<std::atomic_size_t>(0);
                    return std::make_unique<immediate_handler>(R"json({"shipped":true})json", invocations);
                  },
                  activity_executor)
              .has_value());
  REQUIRE(extensions.authorize("acme.ship@2", {}).has_value());
  deterministic_ids contract_ids_source(0x1000);
  auto              contract_ids = centurion::extension::record_contract_ids(
      extensions, fixture.activities_, [&] { return contract_ids_source(); }, admission_time());
  REQUIRE(contract_ids.has_value());

  auto scheduling_resolver  = centurion::lua::make_contract_resolver(extensions, *contract_ids);
  auto scheduling_evaluator = centurion::lua::make_evaluator(centurion::lua::host_api::durable_v3, scheduling_resolver);
  REQUIRE(scheduling_evaluator.has_value());

  const std::string engine_version = std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3));
  centurion::workflow::evaluator_registry scheduling_evaluators;
  REQUIRE(
      scheduling_evaluators.register_evaluator({.engine_version_ = engine_version, .handler_ = std::move(*scheduling_evaluator)})
          .has_value());

  insert_definition(fixture.workflows_, "019e1000-0000-7000-8000-000000000001", engine_version,
                    R"lua(local result = workflow.activity("ship", "acme.ship@2", '{"value":1}')
return workflow.complete(result))lua");
  create_runnable_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010", "019e1000-0000-7000-8000-000000000001", "{}",
                      0x100);

  deterministic_ids workflow_ids(0x2000);
  auto              scheduling_worker = centurion::workflow::workflow_worker::create(
      fixture.workflows_, fixture.activities_, scheduling_evaluators, [] { return admission_time(10); },
      [&] { return workflow_ids(); });
  REQUIRE(scheduling_worker.has_value());
  centurion::async::manual_executor workflow_executor;
  centurion::async::task_scope      schedule_scope(workflow_executor);
  REQUIRE(scheduling_worker->dispatch_one(schedule_scope).value());
  CHECK(schedule_scope.join().failures_.empty());

  auto scheduled = activities_for_run(fixture.workflows_, fixture.activities_, "019e1000-0000-7000-8000-000000000010");
  REQUIRE(scheduled.size() == 1U);

  centurion::activity::activity_registry activity_registrations;
  auto                                   adapted = extensions.adapt("acme.ship@2");
  REQUIRE(adapted.has_value());
  REQUIRE(activity_registrations.register_activity(std::move(*adapted)).has_value());
  deterministic_ids activity_ids(0x3000);
  auto              resolvable = [contract_ids] {
    std::vector<std::string> ids;
    for (auto& [name, id] : *contract_ids)
      ids.push_back(id);
    return ids;
  };
  auto activity_worker = centurion::activity::activity_worker::create(
      fixture.activities_, activity_registrations,
      centurion::activity::worker_config{
          .worker_id_            = "contract-admission-worker",
          .lease_duration_       = std::chrono::milliseconds(1000),
          .heartbeat_interval_   = std::chrono::milliseconds(100),
          .resolvable_contracts_ = resolvable,
      },
      [&activity_executor] {
        return admission_time(20) +
               std::chrono::duration_cast<std::chrono::milliseconds>(activity_executor.now().time_since_epoch());
      },
      [&] { return activity_ids(); });
  REQUIRE(activity_worker.has_value());
  centurion::async::task_scope activity_scope(activity_executor);
  REQUIRE(activity_worker->dispatch_one(activity_scope).value());
  REQUIRE(activity_executor.run_until_idle() > 0U);

  // Rebuild a fresh evaluator (simulating a restarted host) whose resolver always refuses every
  // qualified name -- a stand-in for an extension having been uninstalled since scheduling.
  centurion::extension::registry emptied_extensions;
  auto                           poisoned_resolver = centurion::lua::make_contract_resolver(emptied_extensions, {});
  auto poisoned_evaluator = centurion::lua::make_evaluator(centurion::lua::host_api::durable_v3, poisoned_resolver);
  REQUIRE(poisoned_evaluator.has_value());
  centurion::workflow::evaluator_registry replay_evaluators;
  REQUIRE(replay_evaluators.register_evaluator({.engine_version_ = engine_version, .handler_ = std::move(*poisoned_evaluator)})
              .has_value());
  auto replay_worker = centurion::workflow::workflow_worker::create(
      fixture.workflows_, fixture.activities_, replay_evaluators, [] { return admission_time(30); },
      [&] { return workflow_ids(); });
  REQUIRE(replay_worker.has_value());
  centurion::async::task_scope replay_scope(workflow_executor);
  REQUIRE(replay_worker->dispatch_one(replay_scope).value());
  CHECK(replay_scope.join().failures_.empty());

  auto finished = find_run(fixture.workflows_, "019e1000-0000-7000-8000-000000000010");
  CHECK(finished.status_ == centurion::store::run_status::completed);
  CHECK(finished.result_json_ == R"json({"shipped":true})json");
}

namespace {

/** @brief A validated policy granting one command per effect class, all through /bin/echo. */
auto stock_command_policy() -> centurion::exec::command_policy {
  auto parsed = centurion::exec::parse_command_policy(R"json({
    "entries": [
      {"name": "echo.idempotent",   "binary": "/bin/echo", "verb": ["read"],  "effect": "idempotent",   "workspace_cwd": false},
      {"name": "echo.reconcilable", "binary": "/bin/echo", "verb": ["write"], "effect": "reconcilable", "workspace_cwd": false}
    ]
  })json");
  REQUIRE(parsed.has_value());
  return std::move(*parsed);
}

/** @brief Everything one end-to-end command.exec run needs, driven the way the daemon drives it. */
struct stock_command_run {
  centurion::store::activity                scheduled_;
  std::optional<centurion::store::activity> finished_;
  centurion::store::workflow_run            run_;
};

/**
 * @brief Schedule `command.exec` from Lua, dispatch it, and replay the run to its end.
 *
 * Registration goes through the EXTENSION registry exactly as the runtime does
 * it, because that is the path the Lua contract resolver reads. Registering
 * straight into the activity registry would test a composition the daemon does
 * not use.
 */
auto run_stock_command(std::string_view qualified_name, std::string_view input_json, std::uint64_t id_base)
    -> stock_command_run {
  rig fixture;

  centurion::extension::registry    extensions;
  centurion::async::manual_executor activity_executor;
  const auto kind = qualified_name.starts_with("command.exec.read") ? centurion::command_exec::descriptor_kind::read
                                                                   : centurion::command_exec::descriptor_kind::write;
  for (const auto each : {centurion::command_exec::descriptor_kind::read, centurion::command_exec::descriptor_kind::write}) {
    auto descriptor = centurion::command_exec::descriptor(each);
    const auto name = descriptor.qualified_name();
    REQUIRE(extensions
                .register_extension(std::move(descriptor),
                                    centurion::command_exec::extension_factory(
                                        each, centurion::command_exec::handler_settings{
                                                  .policy_           = stock_command_policy(),
                                                  .daemon_directory_ = std::filesystem::temp_directory_path(),
                                                  .deadline_         = std::chrono::seconds{15},
                                                  .output_limit_     = 1U << 16U}),
                                    activity_executor)
                .has_value());
    REQUIRE(extensions.authorize(name, {}).has_value());
  }
  static_cast<void>(kind);

  deterministic_ids contract_ids_source(id_base + 0x1000);
  auto              contract_ids = centurion::extension::record_contract_ids(
      extensions, fixture.activities_, [&] { return contract_ids_source(); }, admission_time());
  REQUIRE(contract_ids.has_value());
  REQUIRE(contract_ids->contains(std::string(qualified_name)));

  auto resolver  = centurion::lua::make_contract_resolver(extensions, *contract_ids);
  auto evaluator = centurion::lua::make_evaluator(centurion::lua::host_api::durable_v3, resolver);
  REQUIRE(evaluator.has_value());
  centurion::workflow::evaluator_registry evaluators;
  REQUIRE(evaluators
              .register_evaluator(
                  {.engine_version_ = std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)),
                   .handler_        = std::move(*evaluator)})
              .has_value());

  // The workflow names the qualified contract and passes the invocation as
  // input; it says NOTHING about the effect class. That is the point.
  const auto source = std::format(R"lua(local result = workflow.activity("run", "{}", '{}')
return workflow.complete(result))lua",
                                  qualified_name, input_json);
  const auto definition_id = std::format("019e1000-0000-7000-8000-{:012x}", id_base + 0x01);
  const auto run_id        = std::format("019e1000-0000-7000-8000-{:012x}", id_base + 0x10);
  insert_definition(fixture.workflows_, definition_id,
                    std::string(centurion::lua::engine_version(centurion::lua::host_api::durable_v3)), source);
  create_runnable_run(fixture.workflows_, run_id, definition_id, "{}", id_base + 0x100);

  deterministic_ids workflow_ids(id_base + 0x2000);
  auto              worker = centurion::workflow::workflow_worker::create(
      fixture.workflows_, fixture.activities_, evaluators, [] { return admission_time(10); }, [&] { return workflow_ids(); });
  REQUIRE(worker.has_value());
  centurion::async::manual_executor workflow_executor;
  centurion::async::task_scope      workflow_scope(workflow_executor);
  REQUIRE(worker->dispatch_one(workflow_scope).value());
  CHECK(workflow_scope.join().failures_.empty());

  auto scheduled = activities_for_run(fixture.workflows_, fixture.activities_, run_id);
  REQUIRE(scheduled.size() == 1U);
  stock_command_run observed{.scheduled_ = find_activity("run", scheduled), .finished_ = std::nullopt, .run_ = {}};

  centurion::activity::activity_registry activity_registrations;
  for (const auto& [name, id] : *contract_ids) {
    auto adapted = extensions.adapt(name);
    REQUIRE(adapted.has_value());
    REQUIRE(activity_registrations.register_activity(std::move(*adapted)).has_value());
  }
  deterministic_ids activity_ids(id_base + 0x3000);
  auto              resolvable = [contract_ids] {
    std::vector<std::string> ids;
    for (auto& [name, id] : *contract_ids)
      ids.push_back(id);
    return ids;
  };
  auto activity_worker = centurion::activity::activity_worker::create(
      fixture.activities_, activity_registrations,
      centurion::activity::worker_config{.worker_id_            = "command-exec-worker",
                                         .lease_duration_       = std::chrono::milliseconds(5000),
                                         .heartbeat_interval_   = std::chrono::milliseconds(500),
                                         .resolvable_contracts_ = resolvable},
      [&activity_executor] {
        return admission_time(20) +
               std::chrono::duration_cast<std::chrono::milliseconds>(activity_executor.now().time_since_epoch());
      },
      [&] { return activity_ids(); });
  REQUIRE(activity_worker.has_value());
  centurion::async::task_scope activity_scope(activity_executor);
  REQUIRE(activity_worker->dispatch_one(activity_scope).value());
  REQUIRE(activity_executor.run_until_idle() > 0U);

  auto finished = fixture.activities_.find(observed.scheduled_.id_);
  REQUIRE(finished.has_value());
  REQUIRE(finished->has_value());
  observed.finished_ = **finished;

  centurion::async::task_scope replay_scope(workflow_executor);
  REQUIRE(worker->dispatch_one(replay_scope).value());
  CHECK(replay_scope.join().failures_.empty());
  observed.run_ = find_run(fixture.workflows_, run_id);
  return observed;
}

} // namespace

TEST_CASE("a Lua workflow runs command.exec and receives the command's result", "[lua][contract][command_exec][6933]") {
  // The whole composition in one case: a workflow names the contract, the
  // resolver supplies the effect, the adapted handler runs a real child through
  // the supervisor, and replay hands the command's result back to the workflow.
  // Each link has its own tests; this is where a naming or contract-id
  // mismatch between them would show up.
  const auto observed = run_stock_command("command.exec.write@1", R"json({"entry":"echo.reconcilable","arguments":["hello"]})json",
                                          0x40000);

  // The effect came from the DESCRIPTOR, not the `pure` placeholder the Lua
  // path starts from — the assertion the two-descriptor design exists for.
  CHECK(observed.scheduled_.effect_ == centurion::store::activity_effect::reconcilable);
  CHECK(observed.scheduled_.contract_id_.has_value());

  REQUIRE(observed.finished_.has_value());
  CHECK(observed.finished_->status_ == centurion::store::activity_status::completed);
  REQUIRE(observed.finished_->result_json_.has_value());
  INFO(*observed.finished_->result_json_);
  // The entry's verb path, then the caller's argument: a real child ran.
  CHECK(observed.finished_->result_json_->contains("write hello"));
  CHECK(observed.finished_->result_json_->contains("\"exit_status\":0"));

  // And the workflow itself completed with that result.
  CHECK(observed.run_.status_ == centurion::store::run_status::completed);
  REQUIRE(observed.run_.result_json_.has_value());
  CHECK(observed.run_.result_json_->contains("write hello"));
}

TEST_CASE("the read descriptor is scheduled idempotent and still runs its entry", "[lua][contract][command_exec][6933]") {
  const auto observed = run_stock_command("command.exec.read@1", R"json({"entry":"echo.idempotent"})json", 0x50000);
  CHECK(observed.scheduled_.effect_ == centurion::store::activity_effect::idempotent);
  REQUIRE(observed.finished_.has_value());
  CHECK(observed.finished_->status_ == centurion::store::activity_status::completed);
  REQUIRE(observed.finished_->result_json_.has_value());
  CHECK(observed.finished_->result_json_->contains("read"));
}

TEST_CASE("a workflow cannot run a reconcilable command through the read descriptor",
          "[lua][contract][command_exec][6933]") {
  // Choosing the descriptor is the only effect-related choice a workflow makes,
  // and choosing the laxer one must not let a reconcilable command run as if
  // repeating it were safe. The refusal must survive the whole path, not only
  // the unit that implements it.
  const auto observed = run_stock_command("command.exec.read@1", R"json({"entry":"echo.reconcilable"})json", 0x60000);
  CHECK(observed.scheduled_.effect_ == centurion::store::activity_effect::idempotent);
  REQUIRE(observed.finished_.has_value());
  CHECK(observed.finished_->status_ == centurion::store::activity_status::failed);
  REQUIRE(observed.finished_->error_json_.has_value());
  INFO(*observed.finished_->error_json_);
  CHECK(observed.finished_->error_json_->contains("command_exec.not_permitted"));
}

TEST_CASE("a malformed invocation fails with its own class, not as an internal error",
          "[lua][contract][command_exec][6933]") {
  // The activity runtime rewrites a failed result it considers malformed into
  // `internal`. A handler refusal must survive that validation with its class
  // intact, or every command.exec failure reads as a Centurion bug.
  const auto observed =
      run_stock_command("command.exec.write@1", R"json({"entry":"echo.reconcilable","argumnets":["x"]})json", 0x70000);
  REQUIRE(observed.finished_.has_value());
  CHECK(observed.finished_->status_ == centurion::store::activity_status::failed);
  REQUIRE(observed.finished_->error_json_.has_value());
  INFO(*observed.finished_->error_json_);
  CHECK(observed.finished_->error_json_->contains("command_exec.invalid_input"));
}
