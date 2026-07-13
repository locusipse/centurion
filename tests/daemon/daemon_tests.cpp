#include "run_service.hpp"
#include "tcp_listener.hpp"

#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <netinet/in.h>
#include <sqlite3.h>
#include <sys/socket.h>
#include <unistd.h>

// import centurion.notify is required for module-attached symbol mangling:
// run_service::run_service() takes a `notify::run_notifier*` parameter, and
// without importing the module that owns the type, the mangled name in this
// TU does not match the compiled symbol in libcenturion_service.a (same
// pattern documented in src/cli/ingress.cpp). This import is NOT unused;
// removing it causes a linker error.
import centurion.daemon;
import centurion.notify;
import centurion.store;
import std;

namespace {

class daemon_workspace {
  std::filesystem::path _path;

public:
  daemon_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-daemon-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~daemon_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  daemon_workspace(const daemon_workspace&)                    = delete;
  auto operator=(const daemon_workspace&) -> daemon_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto daemon_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'780'000'000'000 + offset));
}

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open(centurion::store::options{.path_ = path, .create_ = false});
  INFO((database.has_value() ? std::string_view{} : database.error().message()));
  REQUIRE(database.has_value());
  return std::move(*database);
}

auto ledger_run_id(const std::filesystem::path& path, std::string_view request_id,
                   std::string_view principal = centurion::service::run_service::embedded_principal) -> std::string {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(connection, "SELECT response_ref FROM rpc_requests WHERE principal = ?1 AND request_id = ?2", -1,
                             &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(query, 1, principal.data(), static_cast<int>(principal.size()), SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(query, 2, request_id.data(), static_cast<int>(request_id.size()), SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(query, 0));
  REQUIRE(text != nullptr);
  std::string result(text);
  sqlite3_finalize(query);
  sqlite3_close(connection);
  return result;
}

auto seed_fake_echo(const std::filesystem::path& path) -> std::string {
  auto                                  database = open_database(path);
  centurion::store::workflow_repository workflows(database);
  centurion::store::activity_repository activities(database);
  REQUIRE(workflows
              .insert_definition(centurion::store::workflow_definition{
                  .id_                    = "019c0000-0000-7000-8000-000000000001",
                  .name_                  = "daemon-tests",
                  .version_               = 1,
                  .source_                = "return daemon.run()\n",
                  .source_sha256_         = std::string(64, 'c'),
                  .lua_version_           = "5.5",
                  .engine_version_        = "1",
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = centurion::store::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = daemon_time(),
              })
              .has_value());
  auto run = workflows.create_run(centurion::store::new_workflow_run{
      .id_                    = "019c0000-0000-7000-8000-000000000010",
      .definition_id_         = "019c0000-0000-7000-8000-000000000001",
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = "019c0000-0000-7000-8000-000000000011",
      .correlation_id_        = "019c0000-0000-7000-8000-000000000010",
      .started_payload_json_  = "{}",
      .created_at_            = daemon_time(1),
  });
  REQUIRE(run.has_value());
  auto runnable = workflows.transition_run(centurion::store::run_transition{
      .run_id_             = run->id_,
      .expected_status_    = centurion::store::run_status::pending,
      .expected_sequence_  = 1,
      .target_status_      = centurion::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "019c0000-0000-7000-8000-000000000012",
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run->id_,
      .payload_json_       = "{}",
      .created_at_         = daemon_time(2),
  });
  REQUIRE(runnable.has_value());
  auto running = workflows.transition_run(centurion::store::run_transition{
      .run_id_             = run->id_,
      .expected_status_    = centurion::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "019c0000-0000-7000-8000-000000000013",
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run->id_,
      .payload_json_       = "{}",
      .created_at_         = daemon_time(3),
  });
  REQUIRE(running.has_value());
  const auto activity_id = std::string("019c0000-0000-7000-8000-000000000020");
  auto       scheduled   = activities.schedule(centurion::store::schedule_activity_request{
      .id_                         = activity_id,
      .run_id_                     = run->id_,
      .command_key_                = "daemon-fake-echo",
      .activity_type_              = "fake.echo",
      .effect_                     = centurion::store::activity_effect::pure,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = R"json({"echo":"hello"})json",
      .input_sha256_               = std::string(64, 'd'),
      .retry_policy_json_          = "{}",
      .timeout_at_                 = std::nullopt,
      .expected_run_status_        = centurion::store::run_status::running,
      .expected_run_sequence_      = running->last_event_sequence_,
      .event_id_                   = "019c0000-0000-7000-8000-000000000021",
      .correlation_id_             = run->id_,
      .event_payload_json_         = R"json({"schema_version":1})json",
      .created_at_                 = daemon_time(4),
  });
  REQUIRE(scheduled.has_value());
  return activity_id;
}

auto seed_recovery_run(const std::filesystem::path& path, bool auto_resume,
                       centurion::store::run_status target = centurion::store::run_status::running,
                       std::string engine_version = "1", std::string source = "return daemon.run()\n") -> std::string {
  auto                                  database = open_database(path);
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows
              .insert_definition(centurion::store::workflow_definition{
                  .id_                    = "019c0000-0000-7000-8000-000000000101",
                  .name_                  = "daemon-recovery-tests",
                  .version_               = 1,
                  .source_                = std::move(source),
                  .source_sha256_         = std::string(64, 'e'),
                  .lua_version_           = "5.5",
                  .engine_version_        = std::move(engine_version),
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = centurion::store::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = daemon_time(),
              })
              .has_value());
  auto run = workflows.create_run(centurion::store::new_workflow_run{
      .id_                    = "019c0000-0000-7000-8000-000000000110",
      .definition_id_         = "019c0000-0000-7000-8000-000000000101",
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = auto_resume,
      .event_id_              = "019c0000-0000-7000-8000-000000000111",
      .correlation_id_        = "019c0000-0000-7000-8000-000000000110",
      .started_payload_json_  = "{}",
      .created_at_            = daemon_time(1),
  });
  REQUIRE(run.has_value());
  auto runnable = workflows.transition_run(centurion::store::run_transition{
      .run_id_             = run->id_,
      .expected_status_    = centurion::store::run_status::pending,
      .expected_sequence_  = 1,
      .target_status_      = centurion::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "019c0000-0000-7000-8000-000000000112",
      .event_type_         = "workflow.runnable",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run->id_,
      .payload_json_       = "{}",
      .created_at_         = daemon_time(2),
  });
  REQUIRE(runnable.has_value());
  if (target == centurion::store::run_status::runnable) {
    return run->id_;
  }
  auto running = workflows.transition_run(centurion::store::run_transition{
      .run_id_             = run->id_,
      .expected_status_    = centurion::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "019c0000-0000-7000-8000-000000000113",
      .event_type_         = "workflow.running",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run->id_,
      .payload_json_       = "{}",
      .created_at_         = daemon_time(3),
  });
  REQUIRE(running.has_value());
  if (target == centurion::store::run_status::waiting_user) {
    auto waiting = workflows.transition_run(centurion::store::run_transition{
        .run_id_             = run->id_,
        .expected_status_    = centurion::store::run_status::running,
        .expected_sequence_  = 3,
        .target_status_      = centurion::store::run_status::waiting_user,
        .result_json_        = std::nullopt,
        .error_json_         = std::nullopt,
        .event_id_           = "019c0000-0000-7000-8000-000000000114",
        .event_type_         = "workflow.waiting_user",
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = run->id_,
        .payload_json_       = "{}",
        .created_at_         = daemon_time(4),
    });
    REQUIRE(waiting.has_value());
  } else {
    REQUIRE(target == centurion::store::run_status::running);
  }
  return run->id_;
}

// Seed a definition + run left in `pending` status with no admission
// transition applied. Reaching `runnable` for this run therefore requires a
// real supervisor admission path (workflow_worker::admit_one via the
// continuous supervisor's admit_pending, or recover_workflows's fresh-run
// admission) to run against the database, not test-fixture scaffolding.
auto seed_pending_fake_run(const std::filesystem::path& path, std::string engine_version = "fake-1",
                           std::string source = "return daemon.run()\n") -> std::string {
  auto                                  database = open_database(path);
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows
              .insert_definition(centurion::store::workflow_definition{
                  .id_                    = "019c0000-0000-7000-8000-000000000201",
                  .name_                  = "daemon-continuous-tests",
                  .version_               = 1,
                  .source_                = std::move(source),
                  .source_sha256_         = std::string(64, 'a'),
                  .lua_version_           = "5.5",
                  .engine_version_        = std::move(engine_version),
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = centurion::store::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = daemon_time(),
              })
              .has_value());
  auto run = workflows.create_run(centurion::store::new_workflow_run{
      .id_                    = "019c0000-0000-7000-8000-000000000210",
      .definition_id_         = "019c0000-0000-7000-8000-000000000201",
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = "019c0000-0000-7000-8000-000000000211",
      .correlation_id_        = "019c0000-0000-7000-8000-000000000210",
      .started_payload_json_  = "{}",
      .created_at_            = daemon_time(1),
  });
  REQUIRE(run.has_value());
  return run->id_;
}

// Seed a definition + run left `running` (simulating a daemon that was killed
// mid-evaluation), using the real 'workflow.status_changed' / 'workflow.running'
// event types and payload shapes admit_one/dispatch_one actually write --
// deliberately NOT reusing seed_recovery_run's pre-existing 'workflow.runnable'
// event type, which run_service's converter has never mapped (a distinct,
// out-of-scope defect from this task's 'workflow.status_changed'/
// 'workflow.suspended'/'workflow.resumed' fixes) and would break watch_run for
// an unrelated reason before recovery is even exercised.
auto seed_running_fake_run(const std::filesystem::path& path, bool auto_resume, std::string engine_version = "fake-1",
                           std::string source = "return daemon.run()\n") -> std::string {
  auto                                  database = open_database(path);
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows
              .insert_definition(centurion::store::workflow_definition{
                  .id_                    = "019c0000-0000-7000-8000-000000000301",
                  .name_                  = "daemon-recovery-round-trip-tests",
                  .version_               = 1,
                  .source_                = std::move(source),
                  .source_sha256_         = std::string(64, 'b'),
                  .lua_version_           = "5.5",
                  .engine_version_        = std::move(engine_version),
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = centurion::store::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = daemon_time(),
              })
              .has_value());
  auto run = workflows.create_run(centurion::store::new_workflow_run{
      .id_                    = "019c0000-0000-7000-8000-000000000310",
      .definition_id_         = "019c0000-0000-7000-8000-000000000301",
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = auto_resume,
      .event_id_              = "019c0000-0000-7000-8000-000000000311",
      .correlation_id_        = "019c0000-0000-7000-8000-000000000310",
      .started_payload_json_  = "{}",
      .created_at_            = daemon_time(1),
  });
  REQUIRE(run.has_value());
  auto runnable = workflows.transition_run(centurion::store::run_transition{
      .run_id_             = run->id_,
      .expected_status_    = centurion::store::run_status::pending,
      .expected_sequence_  = 1,
      .target_status_      = centurion::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "019c0000-0000-7000-8000-000000000312",
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run->id_,
      .payload_json_       = "{}",
      .created_at_         = daemon_time(2),
  });
  REQUIRE(runnable.has_value());
  auto running = workflows.transition_run(centurion::store::run_transition{
      .run_id_             = run->id_,
      .expected_status_    = centurion::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "019c0000-0000-7000-8000-000000000313",
      .event_type_         = "workflow.running",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = run->id_,
      .payload_json_       = R"json({"reason":"evaluator_dispatch","schema_version":1})json",
      .created_at_         = daemon_time(3),
  });
  REQUIRE(running.has_value());
  return run->id_;
}

} // namespace

TEST_CASE("migrate-only daemon startup creates a fully migrated database", "[daemon][migration]") {
  daemon_workspace workspace;
  auto             result = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_            = workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::migrate_only,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((result.has_value() ? std::string_view{} : result.error()));
  REQUIRE(result.has_value());
  auto database   = open_database(workspace.database_path());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  auto status = migrations->status(database);
  REQUIRE(status.has_value());
  CHECK(std::ranges::all_of(*status, &centurion::store::migration_status::applied_));
}

TEST_CASE("daemon loads migrations from an explicit relocated directory", "[daemon][migration]") {
  daemon_workspace workspace;
  const auto       relocated = workspace.database_path().parent_path() / "packaged-migrations";
  std::filesystem::copy(CENTURION_MIGRATIONS, relocated, std::filesystem::copy_options::recursive);

  auto result = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_   = workspace.database_path(),
      .migrations_path_ = relocated,
      .mode_            = centurion::daemon::run_mode::migrate_only,
  });

  INFO((result.has_value() ? std::string_view{} : std::string_view(result.error())));
  REQUIRE(result.has_value());
  REQUIRE(std::filesystem::exists(workspace.database_path()));
}

TEST_CASE("continuous daemon honors embedded cancellation and drains cleanly", "[daemon][shutdown]") {
  daemon_workspace                                workspace;
  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = centurion::daemon::run(centurion::daemon::configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
    });
    std::scoped_lock lock(outcome_mutex);
    outcome = std::move(result);
  });

  const auto startup_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!std::filesystem::exists(workspace.database_path()) && std::chrono::steady_clock::now() < startup_deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(std::filesystem::exists(workspace.database_path()));
  daemon.request_stop();
  daemon.join();

  std::scoped_lock lock(outcome_mutex);
  REQUIRE(outcome.has_value());
  INFO((outcome->has_value() ? std::string_view{} : outcome->error()));
  CHECK(outcome->has_value());
}

TEST_CASE("one-pass daemon executes a durable fake echo activity", "[daemon][activity][once]") {
  daemon_workspace workspace;
  auto             migrated = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_            = workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::migrate_only,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  REQUIRE(migrated.has_value());
  const auto activity_id = seed_fake_echo(workspace.database_path());

  auto executed = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_            = workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((executed.has_value() ? std::string_view{} : executed.error()));
  REQUIRE(executed.has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::activity_repository activities(database);
  auto                                  completed = activities.find(activity_id);
  REQUIRE(completed.has_value());
  REQUIRE(completed->has_value());
  CHECK((**completed).status_ == centurion::store::activity_status::completed);
  CHECK((**completed).result_json_ == R"json({"echo":"hello"})json");
}

TEST_CASE("one-pass daemon starts and completes a run through the embedded service", "[daemon][ingress][once]") {
  daemon_workspace  workspace;
  const std::string request_id = "01990000-0000-7000-8000-0000000000a1";

  auto started = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_          = workspace.database_path(),
      .mode_                   = centurion::daemon::run_mode::once,
      .activity_poll_interval_ = std::chrono::milliseconds(1),
      .start_run_              = true,
      .start_input_json_       = R"json({"goal":"prove ingress"})json",
      .start_request_id_       = request_id,
  });
  INFO((started.has_value() ? std::string_view{} : started.error()));
  REQUIRE(started.has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);

  const auto run_id = ledger_run_id(workspace.database_path(), request_id);
  auto       run    = workflows.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::completed);
  REQUIRE((**run).result_json_.has_value());
  CHECK(*(**run).result_json_ == R"json({"goal":"prove ingress"})json");

  // The builtin workflow definition ships with the daemon.
  auto definition = workflows.definition((**run).definition_id_);
  REQUIRE(definition.has_value());
  REQUIRE(definition->has_value());
  CHECK((**definition).origin_ == centurion::store::workflow_origin::builtin);
  CHECK((**definition).engine_version_ == "fake-1");

  // History proves the full request -> admit -> schedule -> complete loop.
  auto events = workflows.events(run_id);
  REQUIRE(events.has_value());
  const auto has_event = [&events](std::string_view type) {
    return std::ranges::any_of(*events, [type](const auto& event) { return event.event_type_ == type; });
  };
  CHECK(has_event("workflow.started"));
  CHECK(has_event("activity.scheduled"));
  CHECK(has_event("activity.completed"));
  CHECK(has_event("workflow.completed"));
  const auto committed_events = events->size();

  // A repeated start with the same request identifier is idempotent: the run
  // is not recreated and no new history is appended.
  auto repeated = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_          = workspace.database_path(),
      .mode_                   = centurion::daemon::run_mode::once,
      .activity_poll_interval_ = std::chrono::milliseconds(1),
      .start_run_              = true,
      .start_input_json_       = R"json({"goal":"prove ingress"})json",
      .start_request_id_       = request_id,
  });
  INFO((repeated.has_value() ? std::string_view{} : repeated.error()));
  REQUIRE(repeated.has_value());
  auto                                  replayed_events = open_database(workspace.database_path());
  centurion::store::workflow_repository replayed_repository(replayed_events);
  auto                                  after = replayed_repository.events(run_id);
  REQUIRE(after.has_value());
  CHECK(after->size() == committed_events);
}

TEST_CASE("daemon startup durably resumes an eligible interrupted workflow", "[daemon][recovery][auto-resume]") {
  daemon_workspace workspace;
  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::migrate_only,
                                 })
              .has_value());
  const auto run_id = seed_recovery_run(workspace.database_path(), true);

  auto recovered = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_            = workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((recovered.has_value() ? std::string_view{} : recovered.error()));
  REQUIRE(recovered.has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  auto                                  run = workflows.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::runnable);
  CHECK((**run).resume_count_ == 1U);
  auto events = workflows.events(run_id, 3);
  REQUIRE(events.has_value());
  REQUIRE(events->size() == 2U);
  CHECK((*events)[0].event_type_ == "workflow.suspended");
  CHECK((*events)[1].event_type_ == "workflow.resumed");
}

TEST_CASE("one-pass daemon evaluates a compatible fake workflow exactly once", "[daemon][workflow][once]") {
  daemon_workspace workspace;
  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::migrate_only,
                                 })
              .has_value());
  const auto run_id = seed_recovery_run(workspace.database_path(), true, centurion::store::run_status::runnable, "fake-1");

  auto executed = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_            = workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .max_workflow_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((executed.has_value() ? std::string_view{} : executed.error()));
  REQUIRE(executed.has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  auto                                  run = workflows.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::completed);
  CHECK((**run).result_json_ == "{}");
  CHECK((**run).last_event_sequence_ == 4U);

  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::once,
                                 })
              .has_value());
  auto unchanged = workflows.run(run_id);
  REQUIRE(unchanged.has_value());
  REQUIRE(unchanged->has_value());
  CHECK((**unchanged).last_event_sequence_ == 4U);
}

TEST_CASE("one-pass daemon evaluates a sandboxed Lua definition", "[daemon][workflow][lua]") {
  daemon_workspace workspace;
  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::migrate_only,
                                 })
              .has_value());
  const auto run_id = seed_recovery_run(workspace.database_path(), true, centurion::store::run_status::runnable, "lua-5.5",
                                        R"lua(return workflow.complete([[{"lua":true}]]))lua");

  auto executed = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_            = workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .max_workflow_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((executed.has_value() ? std::string_view{} : executed.error()));
  REQUIRE(executed.has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  auto                                  run = workflows.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::completed);
  CHECK((**run).result_json_ == R"json({"lua":true})json");
  CHECK((**run).last_event_sequence_ == 4U);
  CHECK((**run).replay_count_ == 1U);
}

TEST_CASE("fake workflow survives a durable activity boundary and replay", "[daemon][workflow][activity][replay]") {
  daemon_workspace workspace;
  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::migrate_only,
                                 })
              .has_value());
  const auto run_id =
      seed_recovery_run(workspace.database_path(), true, centurion::store::run_status::runnable, "fake-1", "fake.echo(input)");

  auto executed = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_            = workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .max_workflow_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((executed.has_value() ? std::string_view{} : executed.error()));
  REQUIRE(executed.has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  centurion::store::activity_repository activities(database);
  auto                                  run = workflows.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::completed);
  CHECK((**run).result_json_ == "{}");
  CHECK((**run).last_event_sequence_ == 7U);
  CHECK((**run).replay_count_ == 2U);
  auto history = workflows.events(run_id);
  REQUIRE(history.has_value());
  REQUIRE(history->size() == 7U);
  const auto scheduled = std::ranges::find_if(
      *history, [](const centurion::store::workflow_event& event) { return event.event_type_ == "activity.scheduled"; });
  REQUIRE(scheduled != history->end());
  REQUIRE(scheduled->activity_id_.has_value());
  CHECK(std::ranges::count(*history, "activity.scheduled", &centurion::store::workflow_event::event_type_) == 1);
  CHECK(std::ranges::count(*history, "activity.completed", &centurion::store::workflow_event::event_type_) == 1);
  auto attempts = activities.attempts(*scheduled->activity_id_);
  REQUIRE(attempts.has_value());
  REQUIRE(attempts->size() == 1U);
  CHECK(attempts->front().status_ == centurion::store::attempt_status::completed);

  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::once,
                                 })
              .has_value());
  auto unchanged = workflows.events(run_id);
  REQUIRE(unchanged.has_value());
  CHECK(unchanged->size() == 7U);
}

TEST_CASE("daemon restart continues a fake workflow after its command commit", "[daemon][workflow][restart]") {
  daemon_workspace workspace;
  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::migrate_only,
                                 })
              .has_value());
  const auto run_id =
      seed_recovery_run(workspace.database_path(), true, centurion::store::run_status::runnable, "fake-1", "fake.echo(input)");
  const auto activity_id = std::string("019c0000-0000-7000-8000-000000000120");
  {
    auto                                  database = open_database(workspace.database_path());
    centurion::store::workflow_repository workflows(database);
    centurion::store::activity_repository activities(database);
    auto                                  running = workflows.transition_run(centurion::store::run_transition{
        .run_id_             = run_id,
        .expected_status_    = centurion::store::run_status::runnable,
        .expected_sequence_  = 2,
        .target_status_      = centurion::store::run_status::running,
        .result_json_        = std::nullopt,
        .error_json_         = std::nullopt,
        .event_id_           = "019c0000-0000-7000-8000-000000000113",
        .event_type_         = "workflow.running",
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = run_id,
        .payload_json_       = "{}",
        .created_at_         = daemon_time(3),
    });
    REQUIRE(running.has_value());
    auto scheduled = activities.schedule(centurion::store::schedule_activity_request{
        .id_                         = activity_id,
        .run_id_                     = run_id,
        .command_key_                = "fake.echo",
        .activity_type_              = "fake.echo",
        .effect_                     = centurion::store::activity_effect::pure,
        .idempotency_key_            = std::nullopt,
        .reconciliation_policy_json_ = "{}",
        .late_result_policy_json_    = "{}",
        .input_json_                 = "{}",
        .input_sha256_               = std::string(64, 'f'),
        .retry_policy_json_          = R"json({"max_attempts":1})json",
        .timeout_at_                 = std::nullopt,
        .expected_run_status_        = centurion::store::run_status::running,
        .expected_run_sequence_      = running->last_event_sequence_,
        .event_id_                   = "019c0000-0000-7000-8000-000000000121",
        .correlation_id_             = run_id,
        .event_payload_json_         = "{}",
        .created_at_                 = daemon_time(4),
    });
    REQUIRE(scheduled.has_value());
  }

  auto resumed = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_            = workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .max_workflow_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((resumed.has_value() ? std::string_view{} : resumed.error()));
  REQUIRE(resumed.has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  centurion::store::activity_repository activities(database);
  auto                                  run = workflows.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::completed);
  CHECK((**run).last_event_sequence_ == 7U);
  CHECK((**run).resume_count_ == 0U);
  CHECK((**run).replay_count_ == 2U);
  auto attempts = activities.attempts(activity_id);
  REQUIRE(attempts.has_value());
  REQUIRE(attempts->size() == 1U);
  CHECK(attempts->front().status_ == centurion::store::attempt_status::completed);
}

TEST_CASE("daemon restart replays a durable Lua activity after its command commit", "[daemon][workflow][lua][restart]") {
  daemon_workspace workspace;
  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::migrate_only,
                                 })
              .has_value());
  const auto source = R"lua(local result = workflow.activity("echo", "fake.echo", "{}")
return workflow.complete(result))lua";
  const auto run_id =
      seed_recovery_run(workspace.database_path(), true, centurion::store::run_status::runnable, "lua-5.5-v1", source);
  const auto activity_id = std::string("019c0000-0000-7000-8000-000000000220");
  {
    auto                                  database = open_database(workspace.database_path());
    centurion::store::workflow_repository workflows(database);
    centurion::store::activity_repository activities(database);
    auto                                  running = workflows.transition_run(centurion::store::run_transition{
        .run_id_             = run_id,
        .expected_status_    = centurion::store::run_status::runnable,
        .expected_sequence_  = 2,
        .target_status_      = centurion::store::run_status::running,
        .result_json_        = std::nullopt,
        .error_json_         = std::nullopt,
        .event_id_           = "019c0000-0000-7000-8000-000000000213",
        .event_type_         = "workflow.running",
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = run_id,
        .payload_json_       = "{}",
        .created_at_         = daemon_time(3),
    });
    REQUIRE(running.has_value());
    auto scheduled = activities.schedule(centurion::store::schedule_activity_request{
        .id_                         = activity_id,
        .run_id_                     = run_id,
        .command_key_                = "echo",
        .activity_type_              = "fake.echo",
        .effect_                     = centurion::store::activity_effect::pure,
        .idempotency_key_            = std::nullopt,
        .reconciliation_policy_json_ = "{}",
        .late_result_policy_json_    = "{}",
        .input_json_                 = "{}",
        .input_sha256_               = "44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a",
        .retry_policy_json_          = R"json({"max_attempts":1})json",
        .timeout_at_                 = std::nullopt,
        .expected_run_status_        = centurion::store::run_status::running,
        .expected_run_sequence_      = running->last_event_sequence_,
        .event_id_                   = "019c0000-0000-7000-8000-000000000221",
        .correlation_id_             = run_id,
        .event_payload_json_         = "{}",
        .created_at_                 = daemon_time(4),
    });
    REQUIRE(scheduled.has_value());
  }

  auto resumed = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_            = workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .max_workflow_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((resumed.has_value() ? std::string_view{} : resumed.error()));
  REQUIRE(resumed.has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  centurion::store::activity_repository activities(database);
  auto                                  run = workflows.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::completed);
  CHECK((**run).result_json_ == "{}");
  CHECK((**run).last_event_sequence_ == 7U);
  CHECK((**run).replay_count_ == 2U);
  auto attempts = activities.attempts(activity_id);
  REQUIRE(attempts.has_value());
  REQUIRE(attempts->size() == 1U);
  CHECK(attempts->front().status_ == centurion::store::attempt_status::completed);
}

TEST_CASE("daemon startup preserves manual and user-waiting workflow policy", "[daemon][recovery][manual]") {
  SECTION("auto resume disabled") {
    daemon_workspace workspace;
    REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                       .database_path_ = workspace.database_path(),
                                       .mode_          = centurion::daemon::run_mode::migrate_only,
                                   })
                .has_value());
    const auto run_id = seed_recovery_run(workspace.database_path(), false);
    REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                       .database_path_ = workspace.database_path(),
                                       .mode_          = centurion::daemon::run_mode::once,
                                   })
                .has_value());
    auto                                  database = open_database(workspace.database_path());
    centurion::store::workflow_repository workflows(database);
    auto                                  run = workflows.run(run_id);
    REQUIRE(run.has_value());
    REQUIRE(run->has_value());
    CHECK((**run).status_ == centurion::store::run_status::suspended);
    CHECK((**run).resume_count_ == 0U);
  }

  SECTION("waiting for user") {
    daemon_workspace workspace;
    REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                       .database_path_ = workspace.database_path(),
                                       .mode_          = centurion::daemon::run_mode::migrate_only,
                                   })
                .has_value());
    const auto run_id = seed_recovery_run(workspace.database_path(), true, centurion::store::run_status::waiting_user);
    REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                       .database_path_ = workspace.database_path(),
                                       .mode_          = centurion::daemon::run_mode::once,
                                   })
                .has_value());
    auto                                  database = open_database(workspace.database_path());
    centurion::store::workflow_repository workflows(database);
    auto                                  run = workflows.run(run_id);
    REQUIRE(run.has_value());
    REQUIRE(run->has_value());
    CHECK((**run).status_ == centurion::store::run_status::waiting_user);
    CHECK((**run).last_event_sequence_ == 4U);
  }
}

TEST_CASE("centuriond --migrate-only seeds the builtin definition so run start needs no manual seeding",
          "[daemon][migration][ingress]") {
  daemon_workspace workspace;
  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::migrate_only,
                                 })
              .has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  auto                                  definition = workflows.definition(centurion::store::builtin_workflow_definition_id);
  REQUIRE(definition.has_value());
  REQUIRE(definition->has_value());
  CHECK((**definition).origin_ == centurion::store::workflow_origin::builtin);

  // The documented CLI precondition (product spec artifact 455, decision
  // 661): a daemon-initialized database via `--migrate-only` alone -- no
  // additional daemon run, no manual fixture seeding -- must let `run start`
  // resolve the builtin default definition.
  centurion::service::run_service       service(workflows);
  centurion::service::start_run_request request;
  request.set_request_id("019c0000-0000-7000-8000-0000000000c1");
  request.set_workflow_definition_id(std::string(centurion::store::builtin_workflow_definition_id));
  request.set_auto_resume(true);
  auto started = service.start_run(request);
  INFO((started.has_value() ? std::string_view{} : std::string(started.error().message())));
  REQUIRE(started.has_value());
  CHECK(started->run().workflow().id() == centurion::store::builtin_workflow_definition_id);
}

TEST_CASE("one-pass daemon run round-trips every real committed event through watch_run and follow_run",
          "[daemon][service][follow][once]") {
  daemon_workspace  workspace;
  const std::string request_id = "01990000-0000-7000-8000-0000000000b1";

  auto started = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_          = workspace.database_path(),
      .mode_                   = centurion::daemon::run_mode::once,
      .activity_poll_interval_ = std::chrono::milliseconds(1),
      .start_run_              = true,
      .start_input_json_       = R"json({"goal":"watch real events"})json",
      .start_request_id_       = request_id,
  });
  INFO((started.has_value() ? std::string_view{} : started.error()));
  REQUIRE(started.has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  const auto                            run_id = ledger_run_id(workspace.database_path(), request_id);
  auto                                  run    = workflows.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::completed);
  CHECK((**run).id_ == run_id);

  // Every event type a real --once run commits (including 'workflow.running'
  // and payloads carrying the durable 'schema_version' envelope field, see
  // data-model.md's event payload rules) must round-trip through the same
  // converter watch_run/follow_run/CLI 'run watch' use. This closes the
  // synthetic-payload gap tasks 5005 and 5006 identified: the CLI/service
  // suites previously only exercised hand-written proto-clean payloads via
  // transition_run()/commit_status_changed(), never the real supervisor's
  // event shapes.
  centurion::service::run_service       service(workflows);
  centurion::service::watch_run_request request;
  request.set_run_id(run_id);
  request.set_after_sequence(0);
  request.set_replay_only(true);
  auto replayed = service.watch_run(request);
  INFO((replayed.has_value() ? std::string_view{} : std::string(replayed.error().message())));
  REQUIRE(replayed.has_value());
  REQUIRE_FALSE(replayed->empty());

  const auto has_case = [&replayed](::centurion::v1::RunEvent::PayloadCase expected) {
    return std::ranges::any_of(*replayed,
                               [expected](const auto& response) { return response.event().payload_case() == expected; });
  };
  CHECK(has_case(::centurion::v1::RunEvent::kStarted));
  CHECK(has_case(::centurion::v1::RunEvent::kStatusChanged));
  CHECK(has_case(::centurion::v1::RunEvent::kActivityScheduled));
  CHECK(has_case(::centurion::v1::RunEvent::kActivityCompleted));
  CHECK(has_case(::centurion::v1::RunEvent::kCompleted));
  CHECK(replayed->back().event().payload_case() == ::centurion::v1::RunEvent::kCompleted);

  // Live follow (the mechanism 'centurion run watch' drives) over the full
  // history must also round-trip every event and return once terminal.
  std::vector<std::uint64_t> followed_sequences;
  std::stop_source           stop;
  auto                       followed = service.follow_run(
      request, [&followed_sequences](const auto& response) { followed_sequences.push_back(response.event().sequence()); },
      stop.get_token());
  INFO((followed.has_value() ? std::string_view{} : std::string(followed.error().message())));
  REQUIRE(followed.has_value());
  REQUIRE(followed_sequences.size() == replayed->size());

  // watch_run's live mode (replay_only=false, the collecting convenience CLI
  // 'run watch' uses for short-lived runs) must deliver the identical
  // sequence for an already-terminal run.
  centurion::service::watch_run_request live_request;
  live_request.set_run_id(run_id);
  live_request.set_after_sequence(0);
  live_request.set_replay_only(false);
  auto live = service.watch_run(live_request);
  INFO((live.has_value() ? std::string_view{} : std::string(live.error().message())));
  REQUIRE(live.has_value());
  REQUIRE(live->size() == replayed->size());
}

TEST_CASE("continuous daemon admits a pending run through the supervisor's admission path and every event round-trips",
          "[daemon][service][follow][continuous]") {
  daemon_workspace workspace;
  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::migrate_only,
                                 })
              .has_value());

  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = centurion::daemon::run(centurion::daemon::configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .max_workflow_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
    });
    std::scoped_lock lock(outcome_mutex);
    outcome = std::move(result);
  });

  // Give the daemon time to clear its one-shot startup recover_workflows scan
  // (recover_workflows runs exactly once, before the supervisor loop begins)
  // on the empty run set before seeding. The run is created in `pending`
  // AFTER that scan has already observed zero non-terminal runs, so the only
  // path that can ever move it to `runnable` is the CONTINUOUS supervisor's
  // repeating admit_pending -> admit_one loop (workflow.cpp), committing the
  // real 'workflow.status_changed' event with the
  // {"reason":"continuous_admission",...} payload this task exists to fix.
  // (The --once path never calls admit_one at all -- it relies solely on
  // recover_workflows's proto-clean '{}' admission payload -- so only true
  // continuous mode exercises this writer; seeding before daemon startup
  // would let recover_workflows's one-shot scan admit the run instead and
  // silently miss the defect this test targets.)
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const auto run_id = seed_pending_fake_run(workspace.database_path());

  const auto deadline          = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  auto       reached_completed = false;
  while (std::chrono::steady_clock::now() < deadline) {
    auto                                  database = open_database(workspace.database_path());
    centurion::store::workflow_repository workflows(database);
    auto                                  run = workflows.run(run_id);
    if (run.has_value() && run->has_value() && (**run).status_ == centurion::store::run_status::completed) {
      reached_completed = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  daemon.request_stop();
  daemon.join();
  REQUIRE(reached_completed);

  {
    std::scoped_lock lock(outcome_mutex);
    REQUIRE(outcome.has_value());
    INFO((outcome->has_value() ? std::string_view{} : outcome->error()));
    CHECK(outcome->has_value());
  }

  // Every event the continuous supervisor really committed (including the
  // admit_one 'workflow.status_changed' admission this task fixes) must
  // round-trip through the same converter watch_run/follow_run/CLI 'run
  // watch' use.
  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);

  // Directly confirm the raw durable event is admit_one's continuous-admission
  // payload (not recover_workflows's proto-clean '{}' admission payload) --
  // an independent, timing-immune check that this test truly exercises the
  // writer this task fixes, regardless of the startup grace period above.
  auto raw_events = workflows.events(run_id, 0);
  REQUIRE(raw_events.has_value());
  const auto raw_admission =
      std::ranges::find_if(*raw_events, [](const auto& event) { return event.event_type_ == "workflow.status_changed"; });
  REQUIRE(raw_admission != raw_events->end());
  CHECK(raw_admission->payload_json_ == R"json({"reason":"continuous_admission","schema_version":1})json");

  centurion::service::run_service       service(workflows, {}, nullptr, std::chrono::milliseconds(5));
  centurion::service::watch_run_request request;
  request.set_run_id(run_id);
  request.set_after_sequence(0);
  request.set_replay_only(true);
  auto replayed = service.watch_run(request);
  INFO((replayed.has_value() ? std::string_view{} : std::string(replayed.error().message())));
  REQUIRE(replayed.has_value());
  REQUIRE_FALSE(replayed->empty());

  const auto has_case = [&replayed](::centurion::v1::RunEvent::PayloadCase expected) {
    return std::ranges::any_of(*replayed,
                               [expected](const auto& response) { return response.event().payload_case() == expected; });
  };
  CHECK(has_case(::centurion::v1::RunEvent::kStarted));
  CHECK(has_case(::centurion::v1::RunEvent::kStatusChanged));
  CHECK(has_case(::centurion::v1::RunEvent::kCompleted));
  CHECK(replayed->back().event().payload_case() == ::centurion::v1::RunEvent::kCompleted);

  // The first status_changed event is the continuous-admission pending ->
  // runnable transition; the fix synthesises it rather than parsing the
  // type-mismatched payload, so assert the synthesised transition is exact.
  const auto admitted = std::ranges::find_if(*replayed, [](const auto& response) {
    return response.event().payload_case() == ::centurion::v1::RunEvent::kStatusChanged;
  });
  REQUIRE(admitted != replayed->end());
  CHECK(admitted->event().status_changed().previous_status() == ::centurion::v1::RUN_STATUS_PENDING);
  CHECK(admitted->event().status_changed().current_status() == ::centurion::v1::RUN_STATUS_RUNNABLE);

  // Live follow (the mechanism 'centurion run watch' drives) over the full
  // history must also round-trip every event and return once terminal.
  std::vector<std::uint64_t> followed_sequences;
  std::stop_source           stop;
  auto                       followed = service.follow_run(
      request, [&followed_sequences](const auto& response) { followed_sequences.push_back(response.event().sequence()); },
      stop.get_token());
  INFO((followed.has_value() ? std::string_view{} : std::string(followed.error().message())));
  REQUIRE(followed.has_value());
  REQUIRE(followed_sequences.size() == replayed->size());

  centurion::service::watch_run_request live_request;
  live_request.set_run_id(run_id);
  live_request.set_after_sequence(0);
  live_request.set_replay_only(false);
  auto live = service.watch_run(live_request);
  INFO((live.has_value() ? std::string_view{} : std::string(live.error().message())));
  REQUIRE(live.has_value());
  REQUIRE(live->size() == replayed->size());
}

TEST_CASE("daemon-restart recovery's suspended/resumed events round-trip through watch_run and follow_run",
          "[daemon][service][follow][recovery]") {
  daemon_workspace workspace;
  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::migrate_only,
                                 })
              .has_value());
  // Left `running` (interrupted mid-evaluation) with auto_resume=true and a
  // 'fake-1' engine version (the always-registered evaluator, see
  // app.cpp:fake_workflow) so the one-pass drain below can actually evaluate
  // and complete the run once recovery makes it runnable again. An actual
  // daemon restart's recover_workflows (daemon/app.cpp) drives the seeded run
  // through running -> suspended -> runnable, committing the real
  // 'workflow.suspended'/'workflow.resumed' events this task maps.
  const auto run_id = seed_running_fake_run(workspace.database_path(), true);

  auto recovered = centurion::daemon::run(centurion::daemon::configuration{
      .database_path_            = workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((recovered.has_value() ? std::string_view{} : recovered.error()));
  REQUIRE(recovered.has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  auto                                  run = workflows.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  // Recovery (suspend, resume, admit) plus the same pass's dispatch drain the
  // run to a terminal state, since its default source completes in a single
  // evaluation once running.
  CHECK((**run).status_ == centurion::store::run_status::completed);

  centurion::service::run_service       service(workflows, {}, nullptr, std::chrono::milliseconds(5));
  centurion::service::watch_run_request request;
  request.set_run_id(run_id);
  request.set_after_sequence(0);
  request.set_replay_only(true);
  auto replayed = service.watch_run(request);
  INFO((replayed.has_value() ? std::string_view{} : std::string(replayed.error().message())));
  REQUIRE(replayed.has_value());
  REQUIRE_FALSE(replayed->empty());

  const auto suspended = std::ranges::find_if(*replayed, [](const auto& response) {
    return response.event().payload_case() == ::centurion::v1::RunEvent::kStatusChanged &&
           response.event().status_changed().current_status() == ::centurion::v1::RUN_STATUS_SUSPENDED;
  });
  REQUIRE(suspended != replayed->end());
  CHECK(suspended->event().status_changed().previous_status() == ::centurion::v1::RUN_STATUS_RUNNING);

  const auto resumed = std::ranges::find_if(*replayed, [](const auto& response) {
    return response.event().payload_case() == ::centurion::v1::RunEvent::kStatusChanged &&
           response.event().status_changed().previous_status() == ::centurion::v1::RUN_STATUS_SUSPENDED;
  });
  REQUIRE(resumed != replayed->end());
  CHECK(resumed->event().status_changed().current_status() == ::centurion::v1::RUN_STATUS_RUNNABLE);
  // suspended must precede resumed in commit order.
  CHECK(suspended->event().sequence() < resumed->event().sequence());

  // Live follow over the full (now-terminal) history must also round-trip
  // every event, matching the replay-only path.
  std::vector<std::uint64_t> followed_sequences;
  std::stop_source           stop;
  auto                       followed = service.follow_run(
      request, [&followed_sequences](const auto& response) { followed_sequences.push_back(response.event().sequence()); },
      stop.get_token());
  INFO((followed.has_value() ? std::string_view{} : std::string(followed.error().message())));
  REQUIRE(followed.has_value());
  REQUIRE(followed_sequences.size() == replayed->size());
}

// ---------------------------------------------------------------------------
// Loopback TCP transport, end-to-end against a live continuous daemon.
// ---------------------------------------------------------------------------

namespace {

// Minimal client for the tech-spec 468 framing (5-byte header: tag +
// big-endian uint32 length, then a serialized centurion.v1 message). Written
// from the wire contract, independent of the daemon's encoder.
constexpr std::uint8_t tcp_method_start_run = 1;
constexpr std::uint8_t tcp_method_watch_run = 3;
constexpr std::uint8_t tcp_frame_message    = 1;
constexpr std::uint8_t tcp_frame_end        = 2;

// Fixed 64-character hex bearer token these tests configure the daemon's
// listener with directly (`configuration::listener_token_`), so they never
// touch a real `~/.centurion/token` (task 4992). Every request frame's
// payload is `[64-byte hex token][serialized centurion.v1 request]`.
constexpr std::string_view tcp_test_token = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
static_assert(tcp_test_token.size() == 64);

auto tcp_connect(std::uint16_t port) -> int {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      return -1;
    }
    ::sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port        = htons(port);
    if (::connect(fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0) {
      ::timeval timeout{.tv_sec = 5, .tv_usec = 0};
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      return fd;
    }
    ::close(fd);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return -1;
}

auto tcp_send(int fd, std::uint8_t method, const std::string& payload) -> bool {
  // Every request frame's payload is [64-byte hex bearer token][serialized
  // centurion.v1 request] (task 4992); these end-to-end tests configure the
  // daemon's listener with `tcp_test_token` and present it here on every call.
  std::string tokened_payload(tcp_test_token);
  tokened_payload += payload;
  std::array<unsigned char, 5> header{};
  header[0]         = method;
  const auto length = static_cast<std::uint32_t>(tokened_payload.size());
  header[1]         = static_cast<unsigned char>((length >> 24) & 0xFFU);
  header[2]         = static_cast<unsigned char>((length >> 16) & 0xFFU);
  header[3]         = static_cast<unsigned char>((length >> 8) & 0xFFU);
  header[4]         = static_cast<unsigned char>(length & 0xFFU);
  std::string frame(reinterpret_cast<const char*>(header.data()), header.size());
  frame += tokened_payload;
  std::size_t sent = 0;
  while (sent < frame.size()) {
    const auto written = ::send(fd, frame.data() + sent, frame.size() - sent, 0);
    if (written <= 0) {
      return false;
    }
    sent += static_cast<std::size_t>(written);
  }
  return true;
}

struct tcp_frame {
  std::uint8_t kind_{};
  std::string  payload_;
};

auto tcp_read(int fd) -> std::optional<tcp_frame> {
  std::array<unsigned char, 5> header{};
  std::size_t                  got = 0;
  while (got < header.size()) {
    const auto read = ::recv(fd, header.data() + got, header.size() - got, 0);
    if (read <= 0) {
      return std::nullopt;
    }
    got += static_cast<std::size_t>(read);
  }
  const auto  length = (static_cast<std::uint32_t>(header[1]) << 24) | (static_cast<std::uint32_t>(header[2]) << 16) |
                       (static_cast<std::uint32_t>(header[3]) << 8) | static_cast<std::uint32_t>(header[4]);
  tcp_frame   frame{.kind_ = header[0], .payload_ = std::string(length, '\0')};
  std::size_t body = 0;
  while (body < length) {
    const auto read = ::recv(fd, frame.payload_.data() + body, length - body, 0);
    if (read <= 0) {
      return std::nullopt;
    }
    body += static_cast<std::size_t>(read);
  }
  return frame;
}

} // namespace

TEST_CASE("continuous daemon serves the builtin workflow over loopback TCP to a terminal event", "[daemon][tcp][integration]") {
  daemon_workspace workspace;
  // A migrate-only pass seeds the schema and the builtin definition so a
  // TCP StartRun against the running daemon finds its workflow.
  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::migrate_only,
                                 })
              .has_value());

  constexpr std::uint16_t                         test_port = 47971;
  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = centurion::daemon::run(centurion::daemon::configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .enable_listener_          = true,
        .listener_port_            = test_port,
        .listener_token_           = std::string(tcp_test_token),
    });
    std::scoped_lock lock(outcome_mutex);
    outcome = std::move(result);
  });

  const int fd = tcp_connect(test_port);
  REQUIRE(fd >= 0);

  // StartRun the builtin workflow over TCP.
  ::centurion::v1::StartRunRequest start;
  start.set_request_id("019c1000-0000-7000-8000-000000000abc");
  start.set_workflow_definition_id(std::string(centurion::store::builtin_workflow_definition_id));
  start.set_auto_resume(true);
  std::string start_encoded;
  REQUIRE(start.SerializeToString(&start_encoded));
  REQUIRE(tcp_send(fd, tcp_method_start_run, start_encoded));

  auto start_message = tcp_read(fd);
  REQUIRE(start_message.has_value());
  REQUIRE(start_message->kind_ == tcp_frame_message);
  ::centurion::v1::StartRunResponse start_response;
  REQUIRE(start_response.ParseFromString(start_message->payload_));
  const auto run_id = start_response.run().id();
  CHECK(run_id != start.request_id());
  auto start_end = tcp_read(fd);
  REQUIRE(start_end.has_value());
  CHECK(start_end->kind_ == tcp_frame_end);

  // Live-follow the same run over TCP. The daemon's own supervisors admit and
  // execute the builtin fake.echo workflow, and the in-process notifier wakes
  // this follower until the terminal event is delivered.
  ::centurion::v1::WatchRunRequest watch;
  watch.set_run_id(run_id);
  watch.set_after_sequence(0);
  watch.set_replay_only(false);
  std::string watch_encoded;
  REQUIRE(watch.SerializeToString(&watch_encoded));
  REQUIRE(tcp_send(fd, tcp_method_watch_run, watch_encoded));

  bool saw_completed = false;
  while (true) {
    auto frame = tcp_read(fd);
    REQUIRE(frame.has_value());
    if (frame->kind_ == tcp_frame_end) {
      break;
    }
    REQUIRE(frame->kind_ == tcp_frame_message);
    ::centurion::v1::WatchRunResponse response;
    REQUIRE(response.ParseFromString(frame->payload_));
    if (response.event().has_completed()) {
      saw_completed = true;
    }
  }
  CHECK(saw_completed);

  ::close(fd);
  daemon.request_stop();
  daemon.join();

  std::scoped_lock lock(outcome_mutex);
  REQUIRE(outcome.has_value());
  INFO((outcome->has_value() ? std::string_view{} : outcome->error()));
  CHECK(outcome->has_value());
}

TEST_CASE("continuous daemon shuts down cleanly with an active loopback follower", "[daemon][tcp][shutdown]") {
  daemon_workspace workspace;
  REQUIRE(centurion::daemon::run(centurion::daemon::configuration{
                                     .database_path_ = workspace.database_path(),
                                     .mode_          = centurion::daemon::run_mode::migrate_only,
                                 })
              .has_value());

  constexpr std::uint16_t                         test_port = 47972;
  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = centurion::daemon::run(centurion::daemon::configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .enable_listener_          = true,
        .listener_port_            = test_port,
        .listener_token_           = std::string(tcp_test_token),
    });
    std::scoped_lock lock(outcome_mutex);
    outcome = std::move(result);
  });

  const int fd = tcp_connect(test_port);
  REQUIRE(fd >= 0);

  // Start a run and begin following it over TCP, then ask the daemon to stop
  // while the connection is live. Whether the follower is mid-stream or has
  // looped back into a blocking read, listener shutdown must drain the
  // connection and the daemon must exit cleanly. (The deterministically
  // notifier-blocked case is covered by the service-level unit test.)
  ::centurion::v1::StartRunRequest start;
  start.set_request_id("019c2000-0000-7000-8000-000000000def");
  start.set_workflow_definition_id(std::string(centurion::store::builtin_workflow_definition_id));
  start.set_auto_resume(true);
  std::string start_encoded;
  REQUIRE(start.SerializeToString(&start_encoded));
  REQUIRE(tcp_send(fd, tcp_method_start_run, start_encoded));
  auto started = tcp_read(fd);
  REQUIRE(started.has_value());
  ::centurion::v1::StartRunResponse start_response;
  REQUIRE(start_response.ParseFromString(started->payload_));
  static_cast<void>(tcp_read(fd)); // start end frame

  ::centurion::v1::WatchRunRequest watch;
  watch.set_run_id(start_response.run().id());
  watch.set_after_sequence(0);
  watch.set_replay_only(false);
  std::string watch_encoded;
  REQUIRE(watch.SerializeToString(&watch_encoded));
  REQUIRE(tcp_send(fd, tcp_method_watch_run, watch_encoded));

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  daemon.request_stop();
  daemon.join(); // must return: listener shutdown drains the blocked follower

  ::close(fd);
  std::scoped_lock lock(outcome_mutex);
  REQUIRE(outcome.has_value());
  INFO((outcome->has_value() ? std::string_view{} : outcome->error()));
  CHECK(outcome->has_value());
}
