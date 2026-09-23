/**
 * @file
 * @brief Paired controls for ADR-0052's composition seam.
 *
 * `tests/source_consumer/`'s independent-acceptance scenario proves the seam works from outside this
 * repository, but it costs a full second Centurion build and therefore cannot be the only thing standing
 * between the composition and a regression. These two cases are the fast in-tree controls for the two
 * halves of the decision, and each is the other's control:
 *
 * - With `runtime_configuration::extensions_` **unset**, `lua-5.5-v3` must resolve to no evaluator at all,
 *   so a definition naming it is never claimed. That is the "unset is byte-for-byte the stock daemon"
 *   half. It fails if anyone registers `durable_v3` unconditionally -- and it distinguishes that mistake
 *   from the correct behavior precisely, because an unconditional registration against an empty registry
 *   would *fail* the run (unregistered contract) rather than leave it untouched.
 * - With the field **set**, the very same seeded run must complete carrying a payload only the
 *   consumer-supplied handler can produce. That is the "the abstract interface is reachable" half. It
 *   fails if the adaptation, the `lua-5.5-v3` registration, or the narrowed `resolvable_contracts_` claim
 *   filter is wrong: a filter narrowed to the wrong rows leaves the pinned activity unclaimed and the run
 *   short of completion, which this case reports as a failure rather than a hang.
 *
 * Both cases seed byte-identical durable state and differ in exactly one configuration field, so a
 * difference in outcome can come from nothing else.
 * @see docs/adr/0052-host-composed-extension-runtime.md
 */
#include <catch2/catch_test_macros.hpp>

import centurion.activity;
import centurion.async;
import centurion.daemon;
import centurion.extension;
import centurion.runtime.policy;
import centurion.store;
import std;

namespace {

constexpr std::string_view qualified_name = "acme.transform@1";
constexpr std::string_view definition_id  = "019d0000-0000-7000-8000-000000000001";
constexpr std::string_view run_id         = "019d0000-0000-7000-8000-000000000002";
constexpr std::string_view event_id       = "019d0000-0000-7000-8000-000000000003";

/** @brief A `lua-5.5-v3` definition whose only activity is the consumer contract registered below. */
constexpr std::string_view definition_source =
    R"lua(local produced = workflow.activity("transform", "acme.transform@1", workflow.input())
return workflow.complete(produced))lua";

/** @brief Owner-scoped temporary directory for one case's database. */
class composition_workspace {
  std::filesystem::path _path;

public:
  composition_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-extension-composition-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~composition_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  composition_workspace(const composition_workspace&)                    = delete;
  auto operator=(const composition_workspace&) -> composition_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

/**
 * @brief Seed time anchored to the wall clock rather than to a fixed epoch.
 *
 * The durable run budget's deadline is `created_at + run_deadline_ms`, and the activity claim reserves
 * against it using the real clock (`budget.run_deadline_at > ?3` in the claim path's reservation). A
 * fixed historical constant therefore seeds a run whose deadline has already passed, and the claim fails
 * as `shared run resource budget is exhausted` before dispatch -- which reads as a broken composition
 * rather than as an expired deadline. `daemon_time`/`contract_time` elsewhere in the tree still use such
 * a constant without failing today; task 6724 tracks a shared seeding helper so this cannot spread.
 */
auto composition_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()) +
         std::chrono::milliseconds(offset);
}

auto admission_snapshots() -> std::pair<std::string, std::string> {
  const auto configuration = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open(centurion::store::options{.path_ = path, .create_ = false});
  INFO((database.has_value() ? std::string_view{} : database.error().message()));
  REQUIRE(database.has_value());
  return std::move(*database);
}

/** @brief An activity-free workflow: exactly what a config-installed bundle carries when it schedules nothing. */
constexpr std::string_view activity_free_source = R"lua(return workflow.complete(workflow.input()))lua";

/** @brief Seed one definition and its pending run, choosing the source and engine version. */
void seed_run_with(const std::filesystem::path& path, std::string_view source, std::string_view engine_version) {
  auto                                  database = open_database(path);
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows
              .insert_definition(centurion::store::workflow_definition{
                  .id_                    = std::string(definition_id),
                  .name_                  = "extension-composition-tests",
                  .version_               = 1,
                  .source_                = std::string(source),
                  .source_sha256_         = std::string(64, 'a'),
                  .lua_version_           = "5.5",
                  .engine_version_        = std::string(engine_version),
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = centurion::store::workflow_origin::file,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = composition_time(),
              })
              .has_value());
  const auto snapshots = admission_snapshots();
  REQUIRE(workflows
              .create_run(centurion::store::new_workflow_run{
                  .id_                    = std::string(run_id),
                  .definition_id_         = std::string(definition_id),
                  .parent_run_id_         = std::nullopt,
                  .root_run_id_           = std::string(run_id),
                  .continued_from_run_id_ = std::nullopt,
                  .history_generation_    = 0,
                  .parent_command_key_    = std::nullopt,
                  .input_json_            = R"json({"subject":"in-tree-control"})json",
                  .policy_snapshot_json_  = snapshots.first,
                  .budget_snapshot_json_  = snapshots.second,
                  .auto_resume_           = true,
                  .event_id_              = std::string(event_id),
                  .correlation_id_        = std::string(run_id),
                  .started_payload_json_  = "{}",
                  .created_at_            = composition_time(1),
              })
              .has_value());
}

/** @brief Seed the identical `lua-5.5-v3` definition and pending run both cases run. */
void seed_contract_run(const std::filesystem::path& path) {
  auto                                  database = open_database(path);
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows
              .insert_definition(centurion::store::workflow_definition{
                  .id_                    = std::string(definition_id),
                  .name_                  = "extension-composition-tests",
                  .version_               = 1,
                  .source_                = std::string(definition_source),
                  .source_sha256_         = std::string(64, 'a'),
                  .lua_version_           = "5.5",
                  .engine_version_        = "lua-5.5-v3",
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = centurion::store::workflow_origin::file,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = composition_time(),
              })
              .has_value());
  const auto snapshots = admission_snapshots();
  REQUIRE(workflows
              .create_run(centurion::store::new_workflow_run{
                  .id_                    = std::string(run_id),
                  .definition_id_         = std::string(definition_id),
                  .parent_run_id_         = std::nullopt,
                  .root_run_id_           = std::string(run_id),
                  .continued_from_run_id_ = std::nullopt,
                  .history_generation_    = 0,
                  .parent_command_key_    = std::nullopt,
                  .input_json_            = R"json({"subject":"in-tree-control"})json",
                  .policy_snapshot_json_  = snapshots.first,
                  .budget_snapshot_json_  = snapshots.second,
                  .auto_resume_           = true,
                  .event_id_              = std::string(event_id),
                  .correlation_id_        = std::string(run_id),
                  .started_payload_json_  = "{}",
                  .created_at_            = composition_time(1),
              })
              .has_value());
}

/**
 * @brief The consumer-side implementation, reached only through `centurion.extension`'s abstract interface.
 *
 * Its result is derived from the attempt's input rather than being a fixed literal, so a payload that
 * reaches the durable run proves this handler saw this run's input.
 */
class counting_handler final : public centurion::extension::activity_handler {
  std::shared_ptr<std::atomic_size_t> _executions;

public:
  explicit counting_handler(std::shared_ptr<std::atomic_size_t> executions) : _executions(std::move(executions)) {
  }

  auto execute(centurion::async::task_scope& owned_work, centurion::activity::activity_context context)
      -> centurion::async::task<centurion::activity::execution_result> override {
    (void)owned_work;
    _executions->fetch_add(1, std::memory_order_acq_rel);
    co_return centurion::activity::execution_result{
        .status_ = centurion::activity::execution_status::succeeded,
        .result_json_ =
            std::format(R"json({{"produced_by":"{}","input":{}}})json", qualified_name, context.claim_.activity_.input_json_),
        .error_class_   = {},
        .error_message_ = {},
        .error_json_    = std::nullopt,
        .retry_after_   = std::nullopt,
    };
  }
};

/** @brief The descriptor a host registers; `pure` keeps the control free of effect-evidence concerns. */
auto descriptor() -> centurion::extension::activity_descriptor {
  return centurion::extension::activity_descriptor{
      .namespace_               = "acme",
      .name_                    = "transform",
      .contract_version_        = 1,
      .input_schema_digest_     = std::string(64, 'a'),
      .result_schema_digest_    = std::string(64, 'b'),
      .result_nullable_         = false,
      .effect_                  = centurion::store::activity_effect::pure,
      .required_capabilities_   = {},
      .max_concurrent_attempts_ = 1,
  };
}

/** @brief A descriptor for a contract the seeded definition never names; see the third case below. */
auto unrelated_descriptor() -> centurion::extension::activity_descriptor {
  auto other  = descriptor();
  other.name_ = "unrelated";
  return other;
}

/**
 * @brief Drive one `run_mode::once` pass over the seeded database with the supplied composition.
 * @param extensions Host-owned registry, or `nullptr` for the stock composition.
 */
auto drive_once(const std::filesystem::path& database_path, std::shared_ptr<centurion::extension::registry> extensions)
    -> std::expected<void, std::string> {
  centurion::daemon::runtime runtime(centurion::daemon::runtime_configuration{
      .database_path_            = database_path,
      .extensions_               = std::move(extensions),
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
      .workflow_poll_interval_   = std::chrono::milliseconds(1),
  });
  if (auto initialized = runtime.initialize(); !initialized) {
    return std::unexpected(initialized.error());
  }
  return runtime.shutdown();
}

/** @brief Migrate a fresh database and seed the shared durable state. */
void prepare(const std::filesystem::path& database_path) {
  const auto migrated = centurion::daemon::migrate_database(database_path, CENTURION_MIGRATIONS);
  INFO((migrated.has_value() ? std::string_view{} : migrated.error()));
  REQUIRE(migrated.has_value());
  seed_contract_run(database_path);
}

/** @brief Migrate, then seed one definition of the caller's choosing. */
void prepare_with(const std::filesystem::path& database_path, std::string_view source, std::string_view engine_version) {
  const auto migrated = centurion::daemon::migrate_database(database_path, CENTURION_MIGRATIONS);
  INFO((migrated.has_value() ? std::string_view{} : migrated.error()));
  REQUIRE(migrated.has_value());
  seed_run_with(database_path, source, engine_version);
}

auto observe_run(const std::filesystem::path& database_path) -> centurion::store::workflow_run {
  auto                                  database = open_database(database_path);
  centurion::store::workflow_repository workflows(database);
  auto                                  observed = workflows.run(std::string(run_id));
  REQUIRE(observed.has_value());
  REQUIRE(observed->has_value());
  return std::move(**observed);
}

} // namespace

TEST_CASE("a runtime composed without an extension registry leaves lua-5.5-v3 unresolvable",
          "[runtime][extension][composition][adr-0052]") {
  composition_workspace workspace;
  prepare(workspace.database_path());

  const auto driven = drive_once(workspace.database_path(), nullptr);
  INFO((driven.has_value() ? std::string_view{} : driven.error()));
  REQUIRE(driven.has_value());

  // No registered evaluator means the workflow supervisor skips the candidate entirely. It must be left
  // exactly as seeded -- not failed. A `durable_v3` registered unconditionally against an empty registry
  // would instead refuse the `workflow.activity` call and fail the run, so this distinguishes the correct
  // behavior from the plausible wrong one rather than merely observing "not completed".
  const auto observed = observe_run(workspace.database_path());
  CHECK(
      (observed.status_ == centurion::store::run_status::pending || observed.status_ == centurion::store::run_status::runnable));
  CHECK_FALSE(observed.result_json_.has_value());
  CHECK_FALSE(observed.error_json_.has_value());

  // Nothing was scheduled either: an unresolvable engine version must not consume an attempt.
  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  auto                                  events = workflows.events(std::string(run_id));
  REQUIRE(events.has_value());
  CHECK(std::ranges::none_of(
      *events, [](const centurion::store::workflow_event& event) { return event.event_type_ == "activity.scheduled"; }));
}

TEST_CASE("an EMPTY registry is enough to evaluate an activity-free workflow", "[runtime][extension][composition][adr-0056]") {
  // The claim ADR-0056 rests on. The shipped daemon implements no extension
  // contract, so the registry it composes for a bundle-serving host is empty —
  // and the composition gate is on the registry EXISTING, not on it holding
  // anything. Without this, a config-installed bundle is admitted and then
  // never evaluated: the run sits runnable while the host retires on idle.
  composition_workspace workspace;
  prepare_with(workspace.database_path(), activity_free_source, "lua-5.5-v4");

  const auto driven = drive_once(workspace.database_path(), std::make_shared<centurion::extension::registry>());
  INFO((driven.has_value() ? std::string_view{} : driven.error()));
  REQUIRE(driven.has_value());

  const auto observed = observe_run(workspace.database_path());
  CHECK(observed.status_ == centurion::store::run_status::completed);
  REQUIRE(observed.result_json_.has_value());
  CHECK(observed.result_json_->contains("in-tree-control"));
}

TEST_CASE("an activity-free workflow with NO registry is still never evaluated", "[runtime][extension][composition][adr-0056]") {
  // The negative control, and the bug ADR-0056 fixes. Same definition, same
  // run, registry absent: the evaluator is never registered, so the run is
  // left exactly as seeded rather than completed or failed.
  composition_workspace workspace;
  prepare_with(workspace.database_path(), activity_free_source, "lua-5.5-v4");

  const auto driven = drive_once(workspace.database_path(), nullptr);
  REQUIRE(driven.has_value());

  const auto observed = observe_run(workspace.database_path());
  CHECK(
      (observed.status_ == centurion::store::run_status::pending || observed.status_ == centurion::store::run_status::runnable));
  CHECK_FALSE(observed.result_json_.has_value());
}

TEST_CASE("a host-composed extension registry dispatches the consumer's own handler through lua-5.5-v3",
          "[runtime][extension][composition][adr-0052]") {
  composition_workspace workspace;
  prepare(workspace.database_path());

  // The host owns the executor and the registry, exactly as ADR-0052 requires; both outlive the runtime
  // driven below.
  centurion::async::thread_executor executor;
  auto                              executions = std::make_shared<std::atomic_size_t>(0);
  auto                              extensions = std::make_shared<centurion::extension::registry>();
  REQUIRE(extensions
              ->register_extension(
                  descriptor(), [executions] { return std::make_unique<counting_handler>(executions); }, executor)
              .has_value());
  REQUIRE(extensions->authorize(qualified_name, {}).has_value());

  const auto driven = drive_once(workspace.database_path(), extensions);
  INFO((driven.has_value() ? std::string_view{} : driven.error()));
  REQUIRE(driven.has_value());

  const auto observed = observe_run(workspace.database_path());
  INFO(observed.error_json_.value_or("<no error>"));
  REQUIRE(observed.status_ == centurion::store::run_status::completed);
  REQUIRE(observed.result_json_.has_value());
  // Content, not status: the payload names the consumer's contract and carries back the seeded input, so
  // a result produced by anything Centurion ships would not satisfy it.
  CHECK(observed.result_json_->contains(R"("produced_by":"acme.transform@1")"));
  CHECK(observed.result_json_->contains(R"("subject":"in-tree-control")"));
  CHECK(executions->load(std::memory_order_acquire) == 1U);

  // The scheduled activity carries the durable contract row `record_contract_ids` persisted, which is the
  // same row the worker's narrowed `resolvable_contracts_` filter had to name for the claim to happen.
  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  auto                                  events = workflows.events(std::string(run_id));
  REQUIRE(events.has_value());
  std::vector<std::string> scheduled_activity_ids;
  for (const auto& event : *events) {
    if (event.event_type_ == "activity.scheduled" && event.activity_id_) {
      scheduled_activity_ids.push_back(*event.activity_id_);
    }
  }
  REQUIRE(scheduled_activity_ids.size() == 1U);
  centurion::store::activity_repository activities(database);
  auto                                  scheduled = activities.find(scheduled_activity_ids.front());
  REQUIRE(scheduled.has_value());
  REQUIRE(scheduled->has_value());
  CHECK((**scheduled).contract_id_.has_value());
}

TEST_CASE("a registry that implements a different contract registers lua-5.5-v3 and refuses the run",
          "[runtime][extension][composition][adr-0052]") {
  // This is the control for the first case above, and it is the reason that case can assert
  // non-terminality rather than merely "not completed". Here `lua-5.5-v3` *is* registered -- the host
  // supplied a registry -- but it resolves a contract the seeded definition never names. The observable
  // outcome is therefore materially different from the unset-field case: the run is evaluated and
  // durably refused instead of being left untouched. If the first case's `pending`/`runnable` assertion
  // were satisfied by anything other than "no evaluator existed", this case would satisfy it too.
  composition_workspace workspace;
  prepare(workspace.database_path());

  centurion::async::thread_executor executor;
  auto                              executions = std::make_shared<std::atomic_size_t>(0);
  auto                              extensions = std::make_shared<centurion::extension::registry>();
  REQUIRE(extensions
              ->register_extension(
                  unrelated_descriptor(), [executions] { return std::make_unique<counting_handler>(executions); }, executor)
              .has_value());
  REQUIRE(extensions->authorize("acme.unrelated@1", {}).has_value());

  const auto driven = drive_once(workspace.database_path(), extensions);
  INFO((driven.has_value() ? std::string_view{} : driven.error()));
  REQUIRE(driven.has_value());

  const auto observed = observe_run(workspace.database_path());
  CHECK(observed.status_ == centurion::store::run_status::failed);
  CHECK(observed.error_json_.has_value());
  CHECK_FALSE(observed.result_json_.has_value());
  // ADR-0044's rule holds through the composition: an unresolvable contract is refused before anything
  // is scheduled, so no attempt is consumed and the consumer's unrelated handler never runs.
  CHECK(executions->load(std::memory_order_acquire) == 0U);

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  auto                                  events = workflows.events(std::string(run_id));
  REQUIRE(events.has_value());
  CHECK(std::ranges::none_of(
      *events, [](const centurion::store::workflow_event& event) { return event.event_type_ == "activity.scheduled"; }));
}
