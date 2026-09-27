/**
 * @file
 * @brief Verifies integrated daemon composition, recovery, and service behavior.
 *
 * The suite exercises migrations, engine modes, worker supervision, generalized turns, built-in definitions, services,
 * artifacts, workspaces, model routing, fault injection, and process-loss recovery.
 */
#include "agent_service.hpp"
#include "run_service.hpp"
#include "tcp_listener.hpp"

#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <centurion/v1/agent.pb.h>
#include <centurion/v1/console.pb.h>
#include <centurion/v1/health.pb.h>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sqlite3.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

// import centurion.notify is required for module-attached symbol mangling:
// run_service::run_service() takes a `notify::run_notifier*` parameter, and
// without importing the module that owns the type, the mangled name in this
// TU does not match the compiled symbol in libcenturion_service.a (same
// pattern documented in src/cmd/cli/ingress.cpp). This import is NOT unused;
// removing it causes a linker error.
import centurion.daemon;
import centurion.extension;
import centurion.daemon.model;
import centurion.async;
import centurion.config;
import centurion.http;
import centurion.notify;
import centurion.runtime.policy;
import centurion.store;
import centurion.test.migration_ladder;
import centurion.test.ephemeral_port;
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

  /** @brief The workspace root, for fixtures that write a file beside the database. */
  [[nodiscard]] auto path() const -> const std::filesystem::path& {
    return _path;
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto daemon_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'780'000'000'000 + offset));
}

auto default_admission_snapshots() -> std::pair<std::string, std::string> {
  const auto configuration = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

auto activity_admission_snapshots() -> std::pair<std::string, std::string> {
  const std::array profile{centurion::runtime_policy::configuration_entry{"input_bytes", "4194304"},
                           centurion::runtime_policy::configuration_entry{"result_bytes", "4194304"},
                           centurion::runtime_policy::configuration_entry{"evidence_bytes", "4194304"},
                           centurion::runtime_policy::configuration_entry{"run_deadline", "86400s"}};
  const auto       configuration = centurion::runtime_policy::resolve_configuration(profile, {});
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

auto live_admission_time() -> centurion::store::timestamp {
  return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
}

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open(centurion::store::options{.path_ = path, .create_ = false});
  INFO((database.has_value() ? std::string_view{} : database.error().message()));
  REQUIRE(database.has_value());
  return std::move(*database);
}

// The engine's store boundary consumes this factory, not a pre-wired
// repository set. The edge owns the migration connection; each factory call
// mints a separate engine-owned connection against that already-migrated file.
auto migrated_database(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open(centurion::store::options{.path_ = path});
  INFO((database.has_value() ? std::string_view{} : database.error().message()));
  REQUIRE(database.has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  auto migrated = migrations->run(*database);
  INFO((migrated.has_value() ? std::string_view{} : migrated.error().message()));
  REQUIRE(migrated.has_value());
  return std::move(*database);
}

auto injected_database_factory(const std::filesystem::path& advertised_path, const std::filesystem::path& open_path,
                               std::atomic_size_t& opens) -> std::shared_ptr<centurion::daemon::database_connection_factory> {
  return std::make_shared<centurion::daemon::database_connection_factory>(advertised_path, [open_path, &opens] {
    opens.fetch_add(1U, std::memory_order_relaxed);
    return centurion::store::database::open(centurion::store::options{.path_ = open_path, .create_ = false});
  });
}

auto injected_database_factory(const std::filesystem::path& path, std::atomic_size_t& opens)
    -> std::shared_ptr<centurion::daemon::database_connection_factory> {
  return injected_database_factory(path, path, opens);
}

auto active_routing_snapshot_json(centurion::store::database& database) -> std::string {
  centurion::store::model_registry_repository models(database);
  auto                                        generation = models.active_generation();
  REQUIRE(generation.has_value());
  REQUIRE(generation->has_value());
  auto routes = models.qualified_routes((**generation).id_);
  REQUIRE(routes.has_value());
  REQUIRE_FALSE(routes->empty());
  auto entries = models.registry_entries((**generation).registry_generation_);
  REQUIRE(entries.has_value());
  std::string result{"["};
  for (const auto& route : *routes) {
    const auto entry = std::ranges::find(*entries, route.registry_entry_id_, &centurion::store::model_registry_entry::id_);
    REQUIRE(entry != entries->end());
    if (result.size() != 1U)
      result.push_back(',');
    result += std::format(
        R"json({{"provider":"{}","model":"{}","endpoint_adapter":"{}","qualified_generation_id":"{}","qualified_route_ordinal":{},"registry_entry_id":"{}","registry_entry_version":"{}","registry_generation":"{}","discovery_snapshot_id":"{}","qualification_version":"{}","qualification_hash":"{}","qualification_set_digest":"{}"}})json",
        route.provider_, route.model_, route.endpoint_adapter_, route.generation_id_, route.ordinal_, route.registry_entry_id_,
        entry->entry_version_, (**generation).registry_generation_, (**generation).snapshot_id_,
        (**generation).qualification_version_, route.qualification_hash_, (**generation).qualification_set_digest_);
  }
  result.push_back(']');
  return result;
}

auto replace_json_string_field(std::string value, std::string_view field, std::string_view replacement,
                               std::size_t occurrence = 0U) -> std::string {
  const auto prefix = std::format("\"{}\":\"", field);
  auto       start  = std::size_t{};
  for (std::size_t index = 0; index <= occurrence; ++index) {
    start = value.find(prefix, start);
    REQUIRE(start != std::string::npos);
    start += prefix.size();
  }
  const auto end = value.find('"', start);
  REQUIRE(end != std::string::npos);
  value.replace(start, end - start, replacement);
  return value;
}

auto replace_json_integer_field(std::string value, std::string_view field, std::string_view replacement) -> std::string {
  const auto prefix = std::format("\"{}\":", field);
  const auto start  = value.find(prefix);
  REQUIRE(start != std::string::npos);
  const auto value_start = start + prefix.size();
  const auto end         = value.find_first_not_of("0123456789", value_start);
  REQUIRE(end != std::string::npos);
  value.replace(value_start, end - value_start, replacement);
  return value;
}

auto admit_mutated_v2_turn(const std::filesystem::path& path, const std::function<std::string(std::string)>& mutate) -> void {
  auto                                        database = open_database(path);
  centurion::store::console_repository        consoles(database);
  centurion::store::model_registry_repository models(database);
  centurion::store::workflow_repository       workflows(database);
  constexpr std::string_view                  principal  = "principal:mutated-v2";
  constexpr std::string_view                  session_id = "019c0000-0000-7000-8000-00000000a101";
  constexpr std::string_view                  turn_id    = "019c0000-0000-7000-8000-00000000a102";
  constexpr std::string_view                  run_id     = "019c0000-0000-7000-8000-00000000a103";
  REQUIRE(consoles
              .create_session({.id_              = std::string(session_id),
                               .owner_principal_ = std::string(principal),
                               .title_           = "Mutated v2",
                               .created_at_      = daemon_time(100)})
              .has_value());
  auto selection = models.current_console_selection(principal, session_id);
  REQUIRE(selection.has_value());
  auto generation = models.active_generation();
  REQUIRE(generation.has_value());
  REQUIRE(generation->has_value());
  auto qualified = models.qualified_routes((**generation).id_);
  REQUIRE(qualified.has_value());
  REQUIRE_FALSE(qualified->empty());
  auto entries = models.registry_entries((**generation).registry_generation_);
  REQUIRE(entries.has_value());
  std::vector<centurion::store::console_turn_route_candidate> candidates;
  for (const auto& route : *qualified) {
    const auto entry = std::ranges::find(*entries, route.registry_entry_id_, &centurion::store::model_registry_entry::id_);
    REQUIRE(entry != entries->end());
    candidates.push_back({.ordinal_                 = candidates.size() + 1U,
                          .qualified_generation_id_ = route.generation_id_,
                          .qualified_route_ordinal_ = route.ordinal_,
                          .registry_entry_id_       = route.registry_entry_id_,
                          .provider_                = route.provider_,
                          .model_                   = route.model_,
                          .endpoint_adapter_        = route.endpoint_adapter_,
                          .registry_entry_version_  = entry->entry_version_,
                          .registry_generation_     = (**generation).registry_generation_,
                          .discovery_snapshot_id_   = (**generation).snapshot_id_,
                          .qualification_hash_      = route.qualification_hash_});
  }
  const auto candidate_digest = centurion::store::console_turn_route_candidate_set_digest(candidates);
  const auto snapshot = centurion::store::console_turn_routing_snapshot{.id_           = "019c0000-0000-7000-8000-00000000a104",
                                                                        .turn_id_      = std::string(turn_id),
                                                                        .selection_id_ = selection->id_,
                                                                        .selection_revision_     = selection->revision_,
                                                                        .selection_mode_         = selection->mode_,
                                                                        .route_generation_id_    = (**generation).id_,
                                                                        .routing_policy_version_ = "interactive-auto-pin-v1",
                                                                        .candidate_set_digest_   = candidate_digest,
                                                                        .created_at_             = daemon_time(101),
                                                                        .candidates_             = candidates};
  const auto routes   = active_routing_snapshot_json(database);
  auto       input    = std::format(
      R"json({{"budget":{{"max_duration_ms":120000,"max_model_attempts":3,"max_model_tokens":8192,"max_tool_calls":8}},"console_session_id":"{}","input_entry_id":"019c0000-0000-7000-8000-00000000a105","model_profile":"interactive.chat.default","principal":"{}","response_commit_key":"chat-response:{}","routing_authority":{{"candidate_set_digest":"{}","qualification_set_digest":"{}","qualification_version":"{}","registry_generation":"{}","route_generation_id":"{}","routing_policy_version":"{}","snapshot_id":"{}","turn_id":"{}"}},"routing_snapshot":{},"schema_version":1,"tool_capabilities":["filesystem.workspace.read"],"turn_id":"{}"}})json",
      session_id, principal, turn_id, candidate_digest, (**generation).qualification_set_digest_,
      (**generation).qualification_version_, (**generation).registry_generation_, (**generation).id_,
      snapshot.routing_policy_version_, snapshot.id_, turn_id, routes, turn_id);
  input           = mutate(std::move(input));
  auto definition = workflows.definition(centurion::store::interactive_chat_workflow_v2_definition_id);
  REQUIRE(definition.has_value());
  REQUIRE(definition->has_value());
  const auto started_payload = std::format(
      R"json({{"workflow":{{"id":"{}","name":"{}","version":2,"source_sha256":"{}","origin":"WORKFLOW_ORIGIN_BUILTIN","lua_version":"5.5","engine_version":"lua-5.5-v1"}},"input":{}}})json",
      centurion::store::interactive_chat_workflow_v2_definition_id, centurion::store::interactive_chat_workflow_name,
      centurion::store::interactive_chat_workflow_source_sha256, input);
  auto admitted =
      consoles.admit_turn({.principal_                  = std::string(principal),
                           .input_entry_                = {.id_                 = "019c0000-0000-7000-8000-00000000a105",
                                                           .console_session_id_ = std::string(session_id),
                                                           .kind_               = centurion::store::console_entry_kind::user_input,
                                                           .commit_key_         = std::nullopt,
                                                           .content_json_       = R"json({"text":"mutated authority"})json",
                                                           .created_at_         = daemon_time(102)},
                           .turn_id_                    = std::string(turn_id),
                           .response_commit_key_        = std::format("chat-response:{}", turn_id),
                           .terminal_notice_commit_key_ = std::format("chat-notice:{}", turn_id),
                           .run_ = {.id_            = std::string(run_id),
                                    .definition_id_ = std::string(centurion::store::interactive_chat_workflow_v2_definition_id),
                                    .parent_run_id_ = std::nullopt,
                                    .root_run_id_   = std::nullopt,
                                    .continued_from_run_id_ = std::nullopt,
                                    .history_generation_    = 0,
                                    .parent_command_key_    = std::nullopt,
                                    .input_json_            = input,
                                    .policy_snapshot_json_  = default_admission_snapshots().first,
                                    .budget_snapshot_json_  = default_admission_snapshots().second,
                                    .auto_resume_           = true,
                                    .event_id_              = "019c0000-0000-7000-8000-00000000a106",
                                    .correlation_id_        = std::string(run_id),
                                    .started_payload_json_  = started_payload,
                                    .created_at_            = live_admission_time()}},
                          {.principal_      = std::string(principal),
                           .request_id_     = "019c0000-0000-7000-8000-00000000a107",
                           .api_version_    = "centurion.v1",
                           .service_        = "centurion.v1.ConsoleService",
                           .method_         = "SubmitConsoleInput",
                           .request_sha256_ = std::string(64, 'a')},
                          &snapshot);
  INFO((admitted ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
}

auto pre_effect_transport_once() -> centurion::daemon::model_http_fetch {
  auto calls = std::make_shared<std::size_t>();
  return [calls](centurion::http::client& client, centurion::http::request request)
             -> centurion::async::task<std::expected<centurion::http::response, centurion::http::error>> {
    if ((*calls)++ == 0U) {
      co_return std::unexpected(centurion::http::error{.code_    = centurion::http::error_code::transport,
                                                       .message_ = "scripted connect failure before request bytes",
                                                       .effect_  = centurion::http::external_effect::not_dispatched});
    }
    co_return co_await client.fetch(std::move(request));
  };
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

auto table_row_count(const std::filesystem::path& path, std::string_view table) -> std::int64_t {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement = nullptr;
  const auto    query     = std::format("SELECT count(*) FROM {}", table);
  REQUIRE(sqlite3_prepare_v2(connection, query.c_str(), -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto result = sqlite3_column_int64(statement, 0);
  sqlite3_finalize(statement);
  sqlite3_close(connection);
  return result;
}

auto database_text(const std::filesystem::path& path, std::string_view sql) -> std::optional<std::string> {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement = nullptr;
  const auto    prepared  = sqlite3_prepare_v2(connection, sql.data(), static_cast<int>(sql.size()), &statement, nullptr);
  if (prepared == SQLITE_BUSY || prepared == SQLITE_LOCKED) {
    sqlite3_close(connection);
    return std::nullopt;
  }
  REQUIRE(prepared == SQLITE_OK);
  std::optional<std::string> result;
  if (sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_type(statement, 0) != SQLITE_NULL)
    result = reinterpret_cast<const char*>(sqlite3_column_text(statement, 0));
  sqlite3_finalize(statement);
  sqlite3_close(connection);
  return result;
}

auto wait_for_database_text(const std::filesystem::path& path, std::string_view sql, std::string_view expected,
                            std::chrono::seconds timeout = std::chrono::seconds(5)) -> void {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (database_text(path, sql) == expected)
      return;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(database_text(path, sql) == expected);
}

auto expire_activity_leases(const std::filesystem::path& path) -> void {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char* error = nullptr;
  REQUIRE(sqlite3_exec(connection, "UPDATE activities SET lease_expires_at = 0 WHERE status = 'running'", nullptr, nullptr,
                       &error) == SQLITE_OK);
  sqlite3_free(error);
  sqlite3_close(connection);
}

auto execute_database_sql(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_busy_timeout(connection, 5000) == SQLITE_OK);
  char*      error  = nullptr;
  const auto result = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &error);
  INFO((error ? error : ""));
  REQUIRE(result == SQLITE_OK);
  sqlite3_free(error);
  sqlite3_close(connection);
}

auto wait_for_child_exit(pid_t child, std::chrono::seconds timeout = std::chrono::seconds(5)) -> int {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  int        status{};
  while (std::chrono::steady_clock::now() < deadline) {
    const auto waited = ::waitpid(child, &status, WNOHANG);
    if (waited == child)
      return status;
    REQUIRE(waited == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  static_cast<void>(::kill(child, SIGKILL));
  REQUIRE(::waitpid(child, &status, 0) == child);
  FAIL("daemon child did not reach the configured durable tool boundary");
  return status;
}

auto rewind_completed_chat_to_agent_checkpoint(const std::filesystem::path& path) -> void {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*          error  = nullptr;
  constexpr auto rewind = R"sql(
PRAGMA foreign_keys = ON;
BEGIN IMMEDIATE;
DROP TRIGGER terminal_console_turns_are_immutable;
DROP TRIGGER console_entries_are_not_deleted;
DROP TRIGGER workflow_events_are_not_deleted;
DROP TRIGGER completed_activities_are_immutable;
DROP TRIGGER terminal_activity_attempts_are_immutable;
UPDATE console_turns
SET status = 'running', response_entry_id = NULL, completed_at = NULL, updated_at = created_at;
DELETE FROM console_entries WHERE kind = 'assistant_output';
UPDATE console_sessions SET last_entry_sequence = 1;
DELETE FROM workflow_events
WHERE run_id = (SELECT run_id FROM activities WHERE activity_type = 'agent.run' LIMIT 1)
  AND sequence >= (
    SELECT sequence FROM workflow_events
    WHERE activity_id = (SELECT id FROM activities WHERE activity_type = 'agent.run' LIMIT 1)
      AND event_type = 'activity.completed'
    LIMIT 1
  );
DELETE FROM activity_attempt_resource_reservations
WHERE attempt_id IN (
  SELECT id FROM activity_attempts
  WHERE activity_id IN (SELECT id FROM activities WHERE activity_type = 'console.response.commit')
);
DELETE FROM activity_attempts
WHERE activity_id IN (SELECT id FROM activities WHERE activity_type = 'console.response.commit');
DELETE FROM activities WHERE activity_type = 'console.response.commit';
UPDATE workflow_runs
SET status = 'waiting_activity', result_json = NULL, error_json = NULL,
    completed_at = NULL,
    last_event_sequence = (
      SELECT max(sequence) FROM workflow_events WHERE workflow_events.run_id = workflow_runs.id
    );
UPDATE activities
SET status = 'running', error_json = NULL, completed_at = NULL,
    lease_owner = 'expired-checkpoint-worker', lease_expires_at = 0, heartbeat_at = 0
WHERE activity_type = 'agent.run';
UPDATE activity_attempts
SET status = 'running', dispatch_state = 'acknowledged', error_class = NULL,
    error_message = NULL, completed_at = NULL
WHERE activity_id = (SELECT id FROM activities WHERE activity_type = 'agent.run' LIMIT 1)
  AND ordinal = (SELECT max(ordinal) FROM activity_attempts attempts
                 WHERE attempts.activity_id = activity_attempts.activity_id);
CREATE TRIGGER terminal_console_turns_are_immutable
BEFORE UPDATE ON console_turns
WHEN old.status IN ('completed', 'failed', 'cancelled')
BEGIN
  SELECT raise(abort, 'terminal console turns are immutable');
END;
CREATE TRIGGER console_entries_are_not_deleted
BEFORE DELETE ON console_entries
BEGIN
  SELECT raise(abort, 'console entries are append-only');
END;
CREATE TRIGGER workflow_events_are_not_deleted
BEFORE DELETE ON workflow_events
BEGIN
  SELECT raise(abort, 'workflow events are append-only');
END;
CREATE TRIGGER completed_activities_are_immutable
BEFORE UPDATE ON activities
WHEN old.status = 'completed'
BEGIN
  SELECT raise(abort, 'completed activities are immutable');
END;
CREATE TRIGGER terminal_activity_attempts_are_immutable
BEFORE UPDATE ON activity_attempts
WHEN old.status <> 'running'
BEGIN
  SELECT raise(abort, 'terminal activity attempts are immutable');
END;
COMMIT;
)sql";
  const auto     result = sqlite3_exec(connection, rewind, nullptr, nullptr, &error);
  INFO((error ? error : ""));
  REQUIRE(result == SQLITE_OK);
  sqlite3_free(error);
  sqlite3_close(connection);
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
  const auto [policy_snapshot, budget_snapshot] = activity_admission_snapshots();
  auto run                                      = workflows.create_run(centurion::store::new_workflow_run{
      .id_                    = "019c0000-0000-7000-8000-000000000010",
      .definition_id_         = "019c0000-0000-7000-8000-000000000001",
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = policy_snapshot,
      .budget_snapshot_json_  = budget_snapshot,
      .auto_resume_           = true,
      .event_id_              = "019c0000-0000-7000-8000-000000000011",
      .correlation_id_        = "019c0000-0000-7000-8000-000000000010",
      .started_payload_json_  = "{}",
      .created_at_            = live_admission_time(),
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
  const auto [policy_snapshot, budget_snapshot] =
      source.contains("fake.echo") ? activity_admission_snapshots() : default_admission_snapshots();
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
      .policy_snapshot_json_  = policy_snapshot,
      .budget_snapshot_json_  = budget_snapshot,
      .auto_resume_           = auto_resume,
      .event_id_              = "019c0000-0000-7000-8000-000000000111",
      .correlation_id_        = "019c0000-0000-7000-8000-000000000110",
      .started_payload_json_  = "{}",
      .created_at_            = live_admission_time(),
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
      .event_type_         = "workflow.status_changed",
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
      .policy_snapshot_json_  = default_admission_snapshots().first,
      .budget_snapshot_json_  = default_admission_snapshots().second,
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
// event types and payload shapes admit_one/dispatch_one actually write.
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
      .policy_snapshot_json_  = default_admission_snapshots().first,
      .budget_snapshot_json_  = default_admission_snapshots().second,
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

// Test-only convenience wrapper over the exposed lifecycle facade
// (`centurion::daemon::runtime`), replacing every call site's former use of
// the now-retired library free function `centurion::daemon::run` (task
// retire-library-run). Named `run_daemon` rather than `run` because several
// test cases already bind a local `workflow_run` to the name `run`. The
// daemon test harness talks to the daemon exactly the way any embedded
// caller now must: construct the runtime, `initialize()` it, drive the
// existing 100ms poll against a caller-supplied `std::stop_token` for
// continuous mode, and `shutdown()` — the loop lives here, once, in test
// code, never inside library code (tech-spec 524 §1 "Edge-owned lifecycle").
auto run_daemon(centurion::daemon::runtime_configuration configuration,
                centurion::daemon::engine_test_config    test_configuration = {}) -> std::expected<void, std::string> {
  const auto mode  = configuration.mode_;
  const auto token = configuration.shutdown_token_;
  if (mode == centurion::daemon::run_mode::migrate_only) {
    return centurion::daemon::migrate_database(std::move(configuration.database_path_),
                                               std::move(configuration.migrations_path_));
  }
  centurion::daemon::runtime runtime(std::move(configuration), std::move(test_configuration));
  if (auto initialized = runtime.initialize(); !initialized) {
    return std::unexpected(initialized.error());
  }
  if (mode == centurion::daemon::run_mode::continuous) {
    while (!token.stop_requested() && runtime.running()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
  if (auto stopped = runtime.shutdown(); !stopped) {
    return std::unexpected(stopped.error());
  }
  return {};
}

// Test-only aggregate retained at the harness boundary so deterministic seams
// never re-enter the production invocation configuration.
struct daemon_test_configuration {
  std::filesystem::path                        database_path_;
  std::filesystem::path                        migrations_path_{};
  centurion::daemon::run_mode                  mode_{centurion::daemon::run_mode::continuous};
  std::size_t                                  max_activity_concurrency_{4};
  std::size_t                                  max_workflow_concurrency_{1};
  std::chrono::milliseconds                    activity_poll_interval_{250};
  std::stop_token                              shutdown_token_{};
  bool                                         start_run_{false};
  std::string                                  start_input_json_{"{}"};
  std::optional<std::string>                   start_request_id_{};
  centurion::daemon::transport_config          transport_{};
  std::optional<std::string>                   model_base_url_{};
  std::vector<std::string>                     trusted_http_hostnames_{};
  std::optional<std::string>                   model_api_key_{};
  centurion::daemon::model_child_fault         model_child_fault_{centurion::daemon::model_child_fault::none};
  centurion::daemon::model_http_fetch          model_http_fetch_{};
  centurion::daemon::tool_turn_fault_hook      tool_turn_fault_hook_{};
  centurion::daemon::agent_turn_clock          agent_turn_clock_{};
  centurion::store::workspace_read_tool_limits workspace_read_tool_limits_{};
  std::function<void(std::string_view)>        on_phase_enter_{};
};

auto run_daemon_test(daemon_test_configuration configuration) -> std::expected<void, std::string> {
  auto test_configuration = centurion::daemon::engine_test_config{
      .model_child_fault_    = configuration.model_child_fault_,
      .model_http_fetch_     = std::move(configuration.model_http_fetch_),
      .tool_turn_fault_hook_ = std::move(configuration.tool_turn_fault_hook_),
      .agent_turn_clock_     = std::move(configuration.agent_turn_clock_),
      .on_phase_enter_       = std::move(configuration.on_phase_enter_),
  };
  return run_daemon(
      centurion::daemon::runtime_configuration{
          .database_path_              = std::move(configuration.database_path_),
          .migrations_path_            = std::move(configuration.migrations_path_),
          .mode_                       = configuration.mode_,
          .max_activity_concurrency_   = configuration.max_activity_concurrency_,
          .max_workflow_concurrency_   = configuration.max_workflow_concurrency_,
          .activity_poll_interval_     = configuration.activity_poll_interval_,
          .shutdown_token_             = configuration.shutdown_token_,
          .start_run_                  = configuration.start_run_,
          .start_input_json_           = std::move(configuration.start_input_json_),
          .start_request_id_           = std::move(configuration.start_request_id_),
          .transport_                  = std::move(configuration.transport_),
          .model_base_url_             = std::move(configuration.model_base_url_),
          .trusted_http_hostnames_     = std::move(configuration.trusted_http_hostnames_),
          .model_api_key_              = std::move(configuration.model_api_key_),
          .workspace_read_tool_limits_ = configuration.workspace_read_tool_limits_,
      },
      std::move(test_configuration));
}

} // namespace

TEST_CASE("migrate-only daemon startup creates a fully migrated database", "[daemon][migration]") {
  daemon_workspace workspace;
  auto             result = run_daemon(centurion::daemon::runtime_configuration{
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

TEST_CASE("a configured command policy is validated and projected at startup", "[daemon][command_exec][6931]") {
  // The ordering migration 0031 enforces: an execution may not name a policy
  // revision nobody projected, so startup is the only place the projection can
  // happen before anything serves.
  daemon_workspace workspace;
  const auto       policy_path = workspace.path() / "command-policy.json";
  {
    std::ofstream document(policy_path);
    document << R"json({
      "entries": [
        {"name": "planar.cli.read", "binary": "/bin/echo", "verb": ["task", "show"],
         "effect": "idempotent", "workspace_cwd": false}
      ]
    })json";
  }

  auto result = run_daemon(centurion::daemon::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .command_policy_path_      = policy_path,
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((result.has_value() ? std::string_view{} : result.error()));
  REQUIRE(result.has_value());

  // Projected, and readable by the digest an execution would record.
  auto                                        database = open_database(workspace.database_path());
  centurion::store::command_policy_repository policies(database);
  auto                                        current = policies.current("command.exec");
  REQUIRE(current.has_value());
  REQUIRE(current->has_value());
  CHECK((*current)->revision_ == 1U);
  CHECK((*current)->digest_.size() == 64U);
  CHECK((*current)->content_json_.contains("planar.cli.read"));
}

TEST_CASE("a workflow can resolve command.exec with the effect its descriptor promises", "[daemon][command_exec][6931]") {
  // The assertion the whole two-descriptor design exists for, and the one
  // nothing covered before: the Lua contract resolver reads the EXTENSION
  // registry, so a descriptor registered only in the activity registry is
  // dispatchable but invisible to a workflow — refused as an unknown contract,
  // or scheduled with the placeholder `pure`, which is the caller-chosen
  // effect the two descriptors prevent.
  daemon_workspace workspace;
  const auto       policy_path = workspace.path() / "resolvable-policy.json";
  {
    std::ofstream document(policy_path);
    document << R"json({
      "entries": [
        {"name": "planar.cli.read", "binary": "/bin/echo", "verb": ["task", "show"],
         "effect": "idempotent", "workspace_cwd": false}
      ]
    })json";
  }

  // The registry the daemon composes for the policy is handed in here so the
  // test can interrogate exactly what a workflow's resolver would see.
  auto registry = std::make_shared<centurion::extension::registry>();
  auto result   = run_daemon(centurion::daemon::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .command_policy_path_      = policy_path,
      .extensions_               = registry,
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((result.has_value() ? std::string_view{} : result.error()));
  REQUIRE(result.has_value());

  // Both descriptors are visible to the resolver, under the qualified names a
  // workflow would name.
  auto read = registry->find_descriptor("command.exec.read@1");
  REQUIRE(read.has_value());
  CHECK(read->effect_ == centurion::store::activity_effect::idempotent);
  CHECK(registry->is_authorized("command.exec.read@1"));

  auto write = registry->find_descriptor("command.exec.write@1");
  REQUIRE(write.has_value());
  // The effect a workflow gets for the write descriptor is `reconcilable`, not
  // the `pure` placeholder the Lua path starts from.
  CHECK(write->effect_ == centurion::store::activity_effect::reconcilable);
  CHECK(registry->is_authorized("command.exec.write@1"));

  // Version 2 (decision 1155) is registered beside v1, not instead of it: a
  // workflow pinned to @1 keeps resolving, and @2 is there to name a leased,
  // owner-resolved workspace.
  for (const auto* qualified : {"command.exec.read@2", "command.exec.write@2"}) {
    INFO(qualified);
    CHECK(registry->find_descriptor(qualified).has_value());
    CHECK(registry->is_authorized(qualified));
  }
}

TEST_CASE("a workflow's command.exec launch leaves a ledger row naming its policy revision",
          "[daemon][command_exec][ledger][6937]") {
  // The wiring end to end: the engine hands command.exec the daemon's own
  // database, so a launch a workflow really makes is recorded against the
  // revision projected at startup. A handler composed without the ledger
  // would run the command and leave no evidence at all.
  daemon_workspace workspace;
  const auto       policy_path = workspace.path() / "ledger-policy.json";
  {
    std::ofstream document(policy_path);
    document << R"json({
      "entries": [
        {"name": "planar.cli.read", "binary": "/bin/echo", "verb": ["task", "show"],
         "effect": "idempotent", "workspace_cwd": false}
      ]
    })json";
  }
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());
  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .command_policy_path_      = policy_path,
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .max_workflow_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
    });
    std::scoped_lock lock(outcome_mutex);
    outcome = std::move(result);
  });

  // Seeded after startup, as the continuous-admission test does, so the
  // supervisor's own admission path admits it.
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  // Seeded at the CURRENT time: the run's budget deadline is 30 minutes from
  // its creation, and seed_pending_fake_run's fixed timestamp is years past,
  // so no activity of that run could reserve anything.
  const auto  now_ms = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
  std::string run_id;
  {
    auto                                  database = open_database(workspace.database_path());
    centurion::store::workflow_repository workflows(database);
    REQUIRE(workflows
                .insert_definition(centurion::store::workflow_definition{
                    .id_                    = "019c0000-0000-7000-8000-000000000601",
                    .name_                  = "command-exec-ledger",
                    .version_               = 1,
                    .source_                = "local result = workflow.activity(\"run\", \"command.exec.read@1\", "
                                              "'{\"entry\":\"planar.cli.read\"}')\nreturn workflow.complete(result)\n",
                    .source_sha256_         = std::string(64, 'c'),
                    .lua_version_           = "5.5",
                    .engine_version_        = "lua-5.5-v3",
                    .capabilities_json_     = "{}",
                    .default_policy_json_   = "{}",
                    .origin_                = centurion::store::workflow_origin::builtin,
                    .created_by_session_id_ = std::nullopt,
                    .created_at_            = now_ms,
                })
                .has_value());
    auto run = workflows.create_run(centurion::store::new_workflow_run{
        .id_                    = "019c0000-0000-7000-8000-000000000610",
        .definition_id_         = "019c0000-0000-7000-8000-000000000601",
        .parent_run_id_         = std::nullopt,
        .root_run_id_           = std::nullopt,
        .continued_from_run_id_ = std::nullopt,
        .history_generation_    = 0,
        .parent_command_key_    = std::nullopt,
        .input_json_            = "{}",
        .policy_snapshot_json_  = default_admission_snapshots().first,
        .budget_snapshot_json_  = default_admission_snapshots().second,
        .auto_resume_           = true,
        .event_id_              = "019c0000-0000-7000-8000-000000000611",
        .correlation_id_        = "019c0000-0000-7000-8000-000000000610",
        .started_payload_json_  = "{}",
        .created_at_            = now_ms,
    });
    REQUIRE(run.has_value());
    run_id = run->id_;
  }

  std::optional<centurion::store::run_status> final_status;
  const auto                                  deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (std::chrono::steady_clock::now() < deadline) {
    auto                                  database = open_database(workspace.database_path());
    centurion::store::workflow_repository workflows(database);
    auto                                  run = workflows.run(run_id);
    if (run.has_value() && run->has_value() &&
        ((**run).status_ == centurion::store::run_status::completed || (**run).status_ == centurion::store::run_status::failed)) {
      final_status = (**run).status_;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  daemon.request_stop();
  daemon.join();
  {
    std::scoped_lock lock(outcome_mutex);
    REQUIRE(outcome.has_value());
    INFO((outcome->has_value() ? std::string_view{} : outcome->error()));
    CHECK(outcome->has_value());
  }
  REQUIRE(final_status == std::optional{centurion::store::run_status::completed});

  auto                                        database = open_database(workspace.database_path());
  centurion::store::command_policy_repository policies(database);
  auto                                        current = policies.current("command.exec");
  REQUIRE(current.has_value());
  REQUIRE(current->has_value());

  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(workspace.database_path().c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* rows{};
  REQUIRE(sqlite3_prepare_v2(connection,
                             "select kind, policy_entry_name, policy_digest, terminal_class, exit_status, "
                             "standard_output_bytes, executable_path from command_executions",
                             -1, &rows, nullptr) == SQLITE_OK);
  std::vector<std::array<std::string, 7>> recorded;
  while (sqlite3_step(rows) == SQLITE_ROW) {
    std::array<std::string, 7> row;
    for (int column = 0; column < 7; ++column) {
      const auto* text                      = sqlite3_column_text(rows, column);
      row[static_cast<std::size_t>(column)] = text == nullptr ? "<null>" : reinterpret_cast<const char*>(text);
    }
    recorded.push_back(row);
  }
  sqlite3_finalize(rows);
  sqlite3_close(connection);

  REQUIRE(recorded.size() == 1U);
  CHECK(recorded[0][0] == "command");
  CHECK(recorded[0][1] == "command.exec");
  CHECK(recorded[0][2] == (*current)->digest_);
  CHECK(recorded[0][3] == "completed");
  CHECK(recorded[0][4] == "0");
  CHECK(recorded[0][5] == "10"); // "task show\n"
  CHECK(recorded[0][6] == "/bin/echo");
}

namespace {

/** @brief The fixture vendor as a configured provider, the way the daemon edge loads one. */
auto fixture_provider(const std::filesystem::path& state) -> centurion::config::provider_settings {
  return centurion::config::provider_settings{.vendor_           = "fixture",
                                              .command_          = CENTURION_FIXTURE_VENDOR,
                                              .credential_       = {},
                                              .state_dir_        = state,
                                              .path_             = {"/usr/bin", "/bin"},
                                              .version_range_    = {.at_least_ = "1.4.0", .below_ = "2.0.0"},
                                              .default_model_    = std::nullopt,
                                              .default_deadline_ = std::nullopt,
                                              .usage_trusted_    = std::nullopt};
}

} // namespace

TEST_CASE("configured providers are probed, projected and registered at startup", "[daemon][provider][6594]") {
  // Every configured vendor is registered, authorized for exactly the
  // provider capability, and has its policy projected before anything can
  // launch it. An unavailable one (here: a CLI that is not installed) is
  // registered too, carrying the verdict, so a workflow naming it gets a
  // classified refusal rather than an unknown contract; the daemon still
  // starts (tech spec D15).
  daemon_workspace workspace;
  // A dead daemon's attempt scratch, which startup must not inherit.
  std::filesystem::create_directories(workspace.path() / "provider-attempts" / "stale-attempt");
  auto missing           = fixture_provider(workspace.path() / "codex-state");
  missing.vendor_        = "codex";
  missing.command_       = workspace.path() / "no-such-codex";
  missing.version_range_ = {.at_least_ = "0.1.0", .below_ = "1.0.0"};
  auto registry          = std::make_shared<centurion::extension::registry>();
  auto result            = run_daemon(centurion::daemon::runtime_configuration{
      .database_path_ = workspace.database_path(),
      .providers_ = centurion::config::provider_configuration{.providers_ = {fixture_provider(workspace.path() / "fixture-state"),
                                                                             missing}},
      .extensions_               = registry,
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((result.has_value() ? std::string_view{} : result.error()));
  REQUIRE(result.has_value());

  CHECK(registry->find_descriptor("provider.agent.fixture@1").has_value());
  CHECK(registry->is_authorized("provider.agent.fixture@1"));
  // A composed registry also carries the stock read-files activity (D11),
  // authorized for its capability; a bundle must still be granted it.
  const auto read = registry->find_descriptor("filesystem.workspace.read@1");
  REQUIRE(read.has_value());
  CHECK(read->effect_ == centurion::store::activity_effect::idempotent);
  CHECK(read->required_capabilities_ == std::vector<std::string>{"filesystem.workspace.read"});
  CHECK(registry->is_authorized("filesystem.workspace.read@1"));
  // And workspace registration (task 6704), behind its own capability (decision 1156).
  for (const auto* qualified : {"workspace.register@1", "workspace.unregister@1"}) {
    INFO(qualified);
    const auto found = registry->find_descriptor(qualified);
    REQUIRE(found.has_value());
    CHECK(found->required_capabilities_ == std::vector<std::string>{"filesystem.workspace.register"});
    CHECK(registry->is_authorized(qualified));
  }
  CHECK(registry->find_descriptor("provider.agent.codex@1").has_value());
  CHECK(registry->is_authorized("provider.agent.codex@1"));

  auto                                        database = open_database(workspace.database_path());
  centurion::store::command_policy_repository policies(database);
  auto                                        fixture = policies.current("provider.agent.fixture");
  REQUIRE(fixture.has_value());
  REQUIRE(fixture->has_value());
  CHECK((*fixture)->content_json_.contains(R"("vendor":"fixture")"));
  CHECK((*fixture)->digest_.size() == 64U);
  auto codex = policies.current("provider.agent.codex");
  REQUIRE(codex.has_value());
  CHECK(codex->has_value());
  CHECK(std::filesystem::is_directory(workspace.path() / "provider-attempts"));
  CHECK_FALSE(std::filesystem::exists(workspace.path() / "provider-attempts" / "stale-attempt"));
  // Transcripts are evidence: kept across restarts, owner-only (decision 1152).
  const auto transcripts = workspace.path() / "provider-transcripts";
  REQUIRE(std::filesystem::is_directory(transcripts));
  CHECK((std::filesystem::status(transcripts).permissions() & std::filesystem::perms::all) == std::filesystem::perms::owner_all);
}

TEST_CASE("a granted bundle's workflow runs a vendor agent in its owner's workspace", "[daemon][provider][6594][6600]") {
  // The whole family end to end, through a real daemon: a bundle granted
  // process.provider.agent (ADR-0068) is admitted by a principal, its Lua
  // workflow resolves provider.agent.fixture@1, and the attempt runs the
  // fixture vendor in that principal's workspace, under the lease, leaving a
  // provider_agent ledger row naming the projected configuration.
  //
  // With the vendor's version outside its range the same run is admitted
  // and its activity refused as version_unsupported before anything spawns:
  // the startup probe's verdict reaches the handler (tech spec D15).
  daemon_workspace workspace;
  auto             provider = fixture_provider(workspace.path() / "state");
  bool             in_range = true;
  SECTION("version in range") {
  }
  SECTION("version outside the range") {
    provider.version_range_ = {.at_least_ = "2.0.0", .below_ = "3.0.0"};
    in_range                = false;
  }
  // A vendor that echoes its credential (task 6599): after the run, no file
  // the daemon wrote — database, journal, attempt and state directories —
  // may carry the value or the masked form a vendor echoes.
  std::string                behaviour = "succeed";
  constexpr std::string_view canary    = "cnry-daemon-6599-Hx4Pq7Wm";
  bool                       scan      = false;
  SECTION("a vendor that echoes its credential") {
    REQUIRE(::setenv("CENTURION_6599_DAEMON", std::string(canary).c_str(), 1) == 0);
    provider.credential_ = centurion::config::provider_credential{
        .source_ = centurion::config::credential_source::environment, .variable_ = "CENTURION_6599_DAEMON", .file_ = {}};
    behaviour = "echo-env";
    scan      = true;
  }
  // A run frozen with a token ceiling (ADR-0070): runtime policy resolves
  // token_limit into the admission snapshots, the store projects the ceiling,
  // and the daemon registered the fixture as trusted because its probe
  // admitted it, so the attempt reserves and its reported usage settles.
  std::string policy_snapshot;
  std::string budget_snapshot;
  // The containerised topology (tech spec D3, task 6604): the contract is
  // known but never authorized, so the same granted bundle's request is a
  // terminal authority violation, and nothing launches.
  bool containerised = false;
  SECTION("the containerised topology") {
    containerised = true;
  }
  SECTION("a run frozen with a token ceiling") {
    const std::array limited{centurion::runtime_policy::configuration_entry{"token_limit", "1000"}};
    const auto       resolved = centurion::runtime_policy::resolve_configuration(limited, {});
    REQUIRE(resolved.has_value());
    policy_snapshot = centurion::runtime_policy::policy_snapshot_json(*resolved);
    budget_snapshot = centurion::runtime_policy::budget_snapshot_json(*resolved);
  }
  const auto owner  = std::string("centurion:host:a");
  const auto agents = workspace.path() / "agent-workspace";
  std::filesystem::create_directories(agents);
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());
  const auto workspace_id = std::string("019c0000-0000-7000-8000-000000000720");
  {
    auto                                   database = open_database(workspace.database_path());
    centurion::store::workspace_repository workspaces(database);
    REQUIRE(workspaces
                .register_root(centurion::store::workspace_registration{
                    .id_                    = workspace_id,
                    .grant_id_              = "019c0000-0000-7000-8000-000000000721",
                    .workspace_key_         = "registered:agents",
                    .display_name_          = std::nullopt,
                    .canonical_host_path_   = agents.string(),
                    .canonical_daemon_path_ = agents.string(),
                    .mount_mode_            = centurion::store::workspace_mount_mode::read_write,
                    .registration_mode_     = centurion::store::workspace_registration_mode::host_native,
                    .owner_principal_       = owner,
                    .created_at_            = live_admission_time()})
                .has_value());
  }

  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .providers_                = centurion::config::provider_configuration{.providers_ = {provider}},
        .containerised_            = containerised,
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .max_workflow_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
    });
    std::scoped_lock lock(outcome_mutex);
    outcome = std::move(result);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  std::string run_id;
  {
    auto                                  database = open_database(workspace.database_path());
    centurion::store::bundle_repository   bundles(database);
    centurion::store::workflow_repository workflows(database);
    const auto                            now_ms    = live_admission_time();
    auto                                  installed = bundles.install(centurion::store::install_workflow_bundle_request{
        .id_ = "019c0000-0000-7000-8000-000000000701",
        .identity_ =
            centurion::store::workflow_bundle_identity{
                .name_                  = "acme.agent",
                .version_               = 1,
                .input_contract_json_   = R"json({"schema_version":1,"required":{},"additional_properties":true})json",
                .input_contract_sha256_ = std::string(64, 'c'),
                .authorized_principals_ = {owner}},
        .definition_ =
            centurion::store::workflow_definition{.id_      = "019c0000-0000-7000-8000-000000000702",
                                                  .name_    = "acme.agent",
                                                  .version_ = 1,
                                                  .source_  = std::format(
                                                      "local result = workflow.activity(\"agent\", \"provider.agent.fixture@1\", "
                                                      "'{{\"vendor\":\"fixture\",\"brief\":\"fixture:{}\",\"workspace\":\"{}"
                                                      "\",\"tool_access\":\"read-only\"}}')\n"
                                                      "return workflow.complete(result)\n",
                                                      behaviour, workspace_id),
                                                  .source_sha256_         = std::string(64, 'b'),
                                                  .lua_version_           = "5.5",
                                                  .engine_version_        = "lua-5.5-v3",
                                                  .capabilities_json_     = "{}",
                                                  .default_policy_json_   = "{}",
                                                  .origin_                = centurion::store::workflow_origin::file,
                                                  .created_by_session_id_ = std::nullopt,
                                                  .created_at_            = now_ms,
                                                  .capability_grants_     = {"process.provider.agent"}},
        .installed_at_ = now_ms});
    INFO((installed.has_value() ? std::string_view{} : installed.error().message()));
    REQUIRE(installed.has_value());
    centurion::service::run_service service(
        workflows, [] { return live_admission_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {},
        policy_snapshot, budget_snapshot, &bundles);
    centurion::v1::StartBundleRunRequest start;
    start.set_request_id("019c0000-0000-7000-8000-000000000710");
    start.set_bundle_name("acme.agent");
    start.set_bundle_version(1);
    auto started = service.start_bundle_run(start, owner);
    INFO((started.has_value() ? std::string_view{} : started.error().message()));
    REQUIRE(started.has_value());
    run_id = started->run().id();
  }

  std::optional<centurion::store::run_status> final_status;
  const auto                                  deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (std::chrono::steady_clock::now() < deadline) {
    auto                                  database = open_database(workspace.database_path());
    centurion::store::workflow_repository workflows(database);
    auto                                  run = workflows.run(run_id);
    if (run.has_value() && run->has_value() &&
        ((**run).status_ == centurion::store::run_status::completed || (**run).status_ == centurion::store::run_status::failed)) {
      final_status = (**run).status_;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  daemon.request_stop();
  daemon.join();
  {
    std::scoped_lock lock(outcome_mutex);
    REQUIRE(outcome.has_value());
    INFO((outcome->has_value() ? std::string_view{} : outcome->error()));
    CHECK(outcome->has_value());
  }
  INFO(database_text(workspace.database_path(), "select coalesce(error_json, '') from activities").value_or("<none>"));
  if (containerised) {
    REQUIRE(final_status == std::optional{centurion::store::run_status::failed});
    CHECK(database_text(workspace.database_path(), "select coalesce(error_json, '') from workflow_runs")
              .value_or("")
              .contains("unauthorized"));
    CHECK(table_row_count(workspace.database_path(), "command_executions") == 0);
    CHECK(table_row_count(workspace.database_path(), "activities") == 0);
    return;
  }
  if (!in_range) {
    REQUIRE(final_status == std::optional{centurion::store::run_status::failed});
    CHECK(database_text(workspace.database_path(), "select error_json from activities")
              .value_or("")
              .contains("provider.version_unsupported"));
    CHECK(table_row_count(workspace.database_path(), "command_executions") == 0);
    return;
  }
  REQUIRE(final_status == std::optional{centurion::store::run_status::completed});
  if (!budget_snapshot.empty()) {
    CHECK(database_text(workspace.database_path(),
                        "select tokens_reserved || '|' || status || '|' || tokens_used || '|' || basis "
                        "from activity_attempt_token_reservations") == std::optional<std::string>{"250|settled|19|reported"});
    CHECK(database_text(workspace.database_path(), std::format("select tokens_used from run_resource_budgets where run_id = '{}'",
                                                               run_id)) == std::optional<std::string>{"19"});
  }
  if (scan) {
    ::unsetenv("CENTURION_6599_DAEMON");
    // Not vacuous: the vendor did see the credential and echo it.
    CHECK(database_text(workspace.database_path(), "select result_json from activities").value_or("").contains("[redacted]"));
    std::string persisted;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(workspace.path())) {
      if (entry.is_regular_file()) {
        std::ifstream input(entry.path(), std::ios::binary);
        persisted.append(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
      }
    }
    CHECK_FALSE(persisted.contains(canary));
    CHECK_FALSE(persisted.contains(canary.substr(0, 8)));
    return;
  }
  CHECK(database_text(workspace.database_path(), "select result_json from activities").value_or("").contains("fixture reply"));
  // The daemon staged the attempt's transcript and the result names it.
  const auto result_json = database_text(workspace.database_path(), "select result_json from activities").value_or("");
  CHECK(result_json.contains(R"("transcript_artifact":{"bytes":)"));
  CHECK_FALSE(std::filesystem::is_empty(workspace.path() / "provider-transcripts"));

  auto                                        database = open_database(workspace.database_path());
  centurion::store::command_policy_repository policies(database);
  auto                                        current = policies.current("provider.agent.fixture");
  REQUIRE(current.has_value());
  REQUIRE(current->has_value());
  CHECK(database_text(workspace.database_path(),
                      "select kind || '|' || policy_entry_name || '|' || policy_digest || '|' || workspace_id || '|' || "
                      "terminal_class from command_executions") ==
        std::optional{std::format("provider_agent|provider.agent.fixture|{}|{}|completed", (*current)->digest_, workspace_id)});
  CHECK(table_row_count(workspace.database_path(), "workspace_execution_leases") == 0);
}

TEST_CASE("a malformed command policy fails startup by name", "[daemon][command_exec][6931]") {
  // ADR-0055's posture for a malformed bundle, for the same reason: a silently
  // smaller allowlist looks like a permission puzzle at the call site, hours
  // later. The entry at fault is named because that is what an author can act
  // on.
  daemon_workspace workspace;
  const auto       policy_path = workspace.path() / "broken-policy.json";
  {
    std::ofstream document(policy_path);
    document << R"json({
      "entries": [
        {"name": "planar.cli.read", "binary": "/bin/echo", "verb": [],
         "effect": "mostly_safe", "workspace_cwd": false}
      ]
    })json";
  }

  auto result = run_daemon(centurion::daemon::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .command_policy_path_      = policy_path,
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  REQUIRE_FALSE(result.has_value());
  INFO(result.error());
  CHECK(result.error().contains("planar.cli.read"));
  CHECK(result.error().contains("mostly_safe"));
}

TEST_CASE("an entry naming a binary that is gone fails startup", "[daemon][command_exec][6931]") {
  // Resolved at startup rather than at the call site: an entry that grants
  // nothing should say so while an operator is still looking at the log.
  daemon_workspace workspace;
  const auto       policy_path = workspace.path() / "absent-binary.json";
  {
    std::ofstream document(policy_path);
    document << R"json({
      "entries": [
        {"name": "gone", "binary": "/definitely/not/here", "verb": [],
         "effect": "pure", "workspace_cwd": false}
      ]
    })json";
  }

  auto result = run_daemon(centurion::daemon::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .command_policy_path_      = policy_path,
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  REQUIRE_FALSE(result.has_value());
  INFO(result.error());
  CHECK(result.error().contains("gone"));
}

TEST_CASE("no configured policy projects nothing and still starts", "[daemon][command_exec][6931]") {
  // Gated like `bundles_dir`: a daemon that grants no commands keeps exactly
  // its previous composition rather than advertising an activity it can
  // dispatch nothing through.
  daemon_workspace workspace;
  auto             result = run_daemon(centurion::daemon::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  INFO((result.has_value() ? std::string_view{} : result.error()));
  REQUIRE(result.has_value());

  auto                                        database = open_database(workspace.database_path());
  centurion::store::command_policy_repository policies(database);
  auto                                        none = policies.current("command.exec");
  REQUIRE(none.has_value());
  CHECK_FALSE(none->has_value());
}

// The catalog replay-to-live feed's replay, post-commit live delivery, durable
// cursor resume, and slow-consumer isolation now ship on WatchModels, migrated
// onto the shared bounded replay-to-live adapter fed by the in-process
// catalog-revision notifier (ADR-0037). That path is covered directly at the
// console_engine/console_service boundary in console_service_tests.cpp; the
// standalone model_catalog_subscription prototype it replaced has been retired.

TEST_CASE("daemon upgrade preserves legacy chat definitions and selects generalized version 3",
          "[daemon][migration][upgrade][chat][builtin]") {
  daemon_workspace workspace;
  {
    auto database = centurion::store::database::open({.path_ = workspace.database_path()});
    REQUIRE(database.has_value());
    auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
    REQUIRE(migrations.has_value());
    REQUIRE(migrations->run(*database).has_value());
    centurion::test::revert_to(*migrations, *database, 27);
    auto reverted_bundle_authorization = migrations->revert(*database);
    REQUIRE(reverted_bundle_authorization.has_value());
    REQUIRE(reverted_bundle_authorization->has_value());
    REQUIRE(**reverted_bundle_authorization == 27);
    auto reverted_bundles = migrations->revert(*database);
    REQUIRE(reverted_bundles.has_value());
    REQUIRE(reverted_bundles->has_value());
    REQUIRE(**reverted_bundles == 26);
    auto reverted = migrations->revert(*database);
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
    REQUIRE(**reverted == 25);
    reverted = migrations->revert(*database);
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
    REQUIRE(**reverted == 24);
    reverted = migrations->revert(*database);
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
    REQUIRE(**reverted == 23);
    reverted = migrations->revert(*database);
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
    REQUIRE(**reverted == 22);
    reverted = migrations->revert(*database);
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
    REQUIRE(**reverted == 21);
    reverted = migrations->revert(*database);
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
    REQUIRE(**reverted == 20);
    reverted = migrations->revert(*database);
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
    REQUIRE(**reverted == 19);
    reverted = migrations->revert(*database);
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
    REQUIRE(**reverted == 18);
    reverted = migrations->revert(*database);
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
    REQUIRE(**reverted == 17);
    reverted = migrations->revert(*database);
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
    REQUIRE(**reverted == 16);
    reverted = migrations->revert(*database);
    REQUIRE(reverted.has_value());
    REQUIRE(reverted->has_value());
    REQUIRE(**reverted == 15);

    centurion::store::workflow_repository workflows(*database);
    REQUIRE(workflows
                .insert_definition({
                    .id_                    = std::string(centurion::store::interactive_chat_workflow_v1_definition_id),
                    .name_                  = std::string(centurion::store::interactive_chat_workflow_name),
                    .version_               = centurion::store::interactive_chat_workflow_v1_version,
                    .source_                = std::string(centurion::store::interactive_chat_workflow_source),
                    .source_sha256_         = std::string(centurion::store::interactive_chat_workflow_source_sha256),
                    .lua_version_           = "5.5",
                    .engine_version_        = "lua-5.5-v1",
                    .capabilities_json_     = std::string(centurion::store::interactive_chat_workflow_capabilities),
                    .default_policy_json_   = std::string(centurion::store::interactive_chat_workflow_v1_default_policy),
                    .origin_                = centurion::store::workflow_origin::builtin,
                    .created_by_session_id_ = std::nullopt,
                    .created_at_            = daemon_time(),
                })
                .has_value());
  }
  execute_database_sql(workspace.database_path(), R"sql(
insert into workflow_runs (
  id, definition_id, root_run_id, status, input_json, result_json,
  policy_snapshot_json, budget_snapshot_json, auto_resume,
  started_at, completed_at, created_at, updated_at
) values (
  '019c0000-0000-7000-8000-000000000d01', '00000000-0000-7000-8000-0000000000c1',
  '019c0000-0000-7000-8000-000000000d01', 'completed', '{}', '{}',
  '{"auto_resume":true,"budget":{"max_duration_ms":120000,"max_model_attempts":3,"max_model_tokens":8192,"max_tool_calls":0},"model_profile":"interactive.chat.default","tool_capabilities":[]}',
  '{"max_duration_ms":120000,"max_model_attempts":3,"max_model_tokens":8192,"max_tool_calls":0}',
  1, 1, 2, 1, 2
);
)sql");

  auto upgraded = run_daemon(centurion::daemon::runtime_configuration{
      .database_path_ = workspace.database_path(),
      .mode_          = centurion::daemon::run_mode::once,
  });
  INFO((upgraded.has_value() ? std::string_view{} : upgraded.error()));
  REQUIRE(upgraded.has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  auto retained = workflows.definition(centurion::store::interactive_chat_workflow_v1_definition_id);
  REQUIRE(retained.has_value());
  REQUIRE(retained->has_value());
  CHECK((**retained).version_ == centurion::store::interactive_chat_workflow_v1_version);
  CHECK((**retained).default_policy_json_ == centurion::store::interactive_chat_workflow_v1_default_policy);
  auto retained_v2 = workflows.definition(centurion::store::interactive_chat_workflow_v2_definition_id);
  REQUIRE(retained_v2.has_value());
  REQUIRE(retained_v2->has_value());
  CHECK((**retained_v2).version_ == centurion::store::interactive_chat_workflow_v2_version);
  CHECK((**retained_v2).default_policy_json_ == centurion::store::interactive_chat_workflow_v2_default_policy);
  auto current = workflows.definition(centurion::store::interactive_chat_workflow_definition_id);
  REQUIRE(current.has_value());
  REQUIRE(current->has_value());
  CHECK((**current).version_ == centurion::store::interactive_chat_workflow_version);
  CHECK((**current).default_policy_json_ == centurion::store::interactive_chat_workflow_default_policy);
  auto retained_run = workflows.run("019c0000-0000-7000-8000-000000000d01");
  REQUIRE(retained_run.has_value());
  REQUIRE(retained_run->has_value());
  CHECK((**retained_run).definition_id_ == centurion::store::interactive_chat_workflow_v1_definition_id);
  CHECK(table_row_count(workspace.database_path(), "pragma_foreign_key_check") == 0);
}

auto verify_retained_v1_recovery(std::string_view base_url, const std::function<std::size_t()>& request_count,
                                 const std::function<bool(std::string_view)>& request_contains) -> void {
  daemon_workspace                                workspace;
  std::optional<std::expected<void, std::string>> initialization_outcome;
  std::jthread                                    initializer([&](std::stop_token token) {
    initialization_outcome = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .model_base_url_           = std::string(base_url),
        .model_api_key_            = "test-key",
    });
  });
  while (!std::filesystem::exists(workspace.database_path()))
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  wait_for_database_text(
      workspace.database_path(),
      "SELECT CAST(count(*) AS TEXT) FROM sqlite_master WHERE type = 'table' AND name = 'model_route_generations'", "1");
  wait_for_database_text(workspace.database_path(), "SELECT CAST(count(*) AS TEXT) FROM model_route_generations WHERE active = 1",
                         "1");
  initializer.request_stop();
  initializer.join();
  REQUIRE(initialization_outcome.has_value());
  REQUIRE(initialization_outcome->has_value());

  constexpr std::string_view principal    = "principal:retained-v1";
  constexpr std::string_view session_id   = "019c0000-0000-7000-8000-000000000e10";
  constexpr std::string_view turn_id      = "019c0000-0000-7000-8000-000000000e11";
  constexpr std::string_view run_id       = "019c0000-0000-7000-8000-000000000e12";
  const auto                 project_root = workspace.database_path().parent_path() / "retained-v1-project";
  std::filesystem::create_directories(project_root);
  {
    std::ofstream note(project_root / "must-not-read.txt");
    note << "retained v1 must never read this";
  }
  {
    auto                                   database = open_database(workspace.database_path());
    centurion::store::console_repository   consoles(database);
    centurion::store::workspace_repository workspaces(database);
    REQUIRE(consoles
                .create_session({.id_              = std::string(session_id),
                                 .owner_principal_ = std::string(principal),
                                 .title_           = "Retained v1",
                                 .created_at_      = daemon_time(500)})
                .has_value());
    auto registered = workspaces.register_root({.id_                    = "019c0000-0000-7000-8000-000000000e13",
                                                .grant_id_              = "019c0000-0000-7000-8000-000000000e14",
                                                .workspace_key_         = "host-native:retained-v1",
                                                .display_name_          = "Retained v1 project",
                                                .canonical_host_path_   = project_root.string(),
                                                .canonical_daemon_path_ = project_root.string(),
                                                .mount_mode_            = centurion::store::workspace_mount_mode::read_only,
                                                .registration_mode_ = centurion::store::workspace_registration_mode::host_native,
                                                .owner_principal_   = std::string(principal),
                                                .created_at_        = daemon_time(501)});
    REQUIRE(registered.has_value());
    REQUIRE(
        workspaces.select(principal, session_id, registered->workspace_.id_, registered->workspace_.revision_, daemon_time(502))
            .has_value());

    const auto routing = active_routing_snapshot_json(database);
    const auto input   = std::format(
        R"json({{"budget":{{"max_model_attempts":3,"max_model_tokens":8192,"max_tool_calls":0}},"console_session_id":"{}","input_entry_id":"019c0000-0000-7000-8000-000000000e15","model_profile":"interactive.chat.default","principal":"{}","response_commit_key":"chat-response:{}","routing_snapshot":{},"schema_version":1,"tool_capabilities":[],"turn_id":"{}"}})json",
        session_id, principal, turn_id, routing, turn_id);
    const auto started_payload = std::format(
        R"json({{"workflow":{{"id":"{}","name":"{}","version":1,"source_sha256":"{}","origin":"WORKFLOW_ORIGIN_BUILTIN","lua_version":"5.5","engine_version":"lua-5.5-v1"}},"input":{}}})json",
        centurion::store::interactive_chat_workflow_v1_definition_id, centurion::store::interactive_chat_workflow_name,
        centurion::store::interactive_chat_workflow_source_sha256, input);
    auto admitted =
        consoles.admit_turn({.principal_                  = std::string(principal),
                             .input_entry_                = {.id_                 = "019c0000-0000-7000-8000-000000000e15",
                                                             .console_session_id_ = std::string(session_id),
                                                             .kind_               = centurion::store::console_entry_kind::user_input,
                                                             .commit_key_         = std::nullopt,
                                                             .content_json_       = R"json({"text":"compatibility replay"})json",
                                                             .created_at_         = daemon_time(503)},
                             .turn_id_                    = std::string(turn_id),
                             .response_commit_key_        = std::format("chat-response:{}", turn_id),
                             .terminal_notice_commit_key_ = std::format("chat-notice:{}", turn_id),
                             .run_ = {.id_            = std::string(run_id),
                                      .definition_id_ = std::string(centurion::store::interactive_chat_workflow_v1_definition_id),
                                      .parent_run_id_ = std::nullopt,
                                      .root_run_id_   = std::nullopt,
                                      .continued_from_run_id_ = std::nullopt,
                                      .history_generation_    = 0,
                                      .parent_command_key_    = std::nullopt,
                                      .input_json_            = input,
                                      .policy_snapshot_json_  = default_admission_snapshots().first,
                                      .budget_snapshot_json_  = default_admission_snapshots().second,
                                      .auto_resume_           = true,
                                      .event_id_              = "019c0000-0000-7000-8000-000000000e16",
                                      .correlation_id_        = std::string(run_id),
                                      .started_payload_json_  = started_payload,
                                      .created_at_            = live_admission_time()}},
                            {.principal_      = std::string(principal),
                             .request_id_     = "019c0000-0000-7000-8000-000000000e17",
                             .api_version_    = "centurion.v1",
                             .service_        = "centurion.v1.ConsoleService",
                             .method_         = "SubmitConsoleInput",
                             .request_sha256_ = std::string(64, 'a')});
    INFO((admitted ? std::string_view{} : admitted.error().message()));
    REQUIRE(admitted.has_value());
  }
  CHECK(database_text(workspace.database_path(),
                      "SELECT status FROM workflow_runs WHERE id = '019c0000-0000-7000-8000-000000000e12'") == "pending");

  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .model_base_url_           = std::string(base_url),
        .model_api_key_            = "test-key",
    });
  });
  wait_for_database_text(workspace.database_path(),
                         "SELECT status FROM workflow_runs WHERE id = '019c0000-0000-7000-8000-000000000e12'", "completed");
  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());

  CHECK(request_count() == 2U);
  CHECK(request_contains(R"json(\"tools\":[])json"));
  CHECK_FALSE(request_contains("workspace.read_file.v1"));
  CHECK(table_row_count(workspace.database_path(), "agent_tool_snapshots") == 1);
  CHECK(table_row_count(workspace.database_path(), "agent_tool_snapshot_entries") == 0);
  CHECK(table_row_count(workspace.database_path(), "agent_turns") == 0);
  CHECK(table_row_count(workspace.database_path(), "agent_turn_checkpoints") == 0);
  CHECK(table_row_count(workspace.database_path(), "tool_calls") == 0);
  CHECK(table_row_count(workspace.database_path(), "tool_call_attempts") == 0);
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM agent_tool_snapshots WHERE workspace_id IS NOT NULL") == "0");
  CHECK(database_text(
            workspace.database_path(),
            "SELECT CAST(count(*) AS TEXT) FROM activities WHERE activity_type = 'agent.run' AND status = 'completed'") == "1");
}

TEST_CASE("daemon loads migrations from an explicit relocated directory", "[daemon][migration]") {
  daemon_workspace workspace;
  const auto       relocated = workspace.database_path().parent_path() / "packaged-migrations";
  std::filesystem::copy(CENTURION_MIGRATIONS, relocated, std::filesystem::copy_options::recursive);

  auto result = run_daemon(centurion::daemon::runtime_configuration{
      .database_path_   = workspace.database_path(),
      .migrations_path_ = relocated,
      .mode_            = centurion::daemon::run_mode::migrate_only,
  });

  INFO((result.has_value() ? std::string_view{} : std::string_view(result.error())));
  REQUIRE(result.has_value());
  REQUIRE(std::filesystem::exists(workspace.database_path()));
}

TEST_CASE("runtime reports missing migration resources and releases startup state", "[daemon][lifecycle][scenario-2650]") {
  daemon_workspace           workspace;
  const auto                 missing_resources = workspace.database_path().parent_path() / "missing-migrations";
  centurion::daemon::runtime runtime(centurion::daemon::runtime_configuration{
      .database_path_   = workspace.database_path(),
      .migrations_path_ = missing_resources,
      .mode_            = centurion::daemon::run_mode::continuous,
  });

  auto initialized = runtime.initialize();
  REQUIRE_FALSE(initialized.has_value());
  CHECK(initialized.error().contains(missing_resources.string()));
  CHECK_FALSE(runtime.running());
  CHECK(runtime.shutdown().has_value());

  std::error_code removed;
  std::filesystem::remove(workspace.database_path(), removed);
  CHECK_FALSE(removed);
}

TEST_CASE("continuous daemon honors embedded cancellation and drains cleanly", "[daemon][shutdown]") {
  daemon_workspace                                workspace;
  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = run_daemon(centurion::daemon::runtime_configuration{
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
  auto             migrated = run_daemon(centurion::daemon::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::migrate_only,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
  });
  REQUIRE(migrated.has_value());
  const auto activity_id = seed_fake_echo(workspace.database_path());

  auto executed = run_daemon(centurion::daemon::runtime_configuration{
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

  auto started = run_daemon(centurion::daemon::runtime_configuration{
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

  auto chat_definition = workflows.definition(centurion::store::interactive_chat_workflow_definition_id);
  REQUIRE(chat_definition.has_value());
  REQUIRE(chat_definition->has_value());
  CHECK((**chat_definition).name_ == centurion::store::interactive_chat_workflow_name);
  CHECK((**chat_definition).version_ == centurion::store::interactive_chat_workflow_version);
  CHECK((**chat_definition).source_ == centurion::store::interactive_chat_workflow_source);
  CHECK((**chat_definition).source_sha256_ == centurion::store::interactive_chat_workflow_source_sha256);
  CHECK((**chat_definition).engine_version_ == "lua-5.5-v1");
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
  auto repeated = run_daemon(centurion::daemon::runtime_configuration{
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

TEST_CASE("embedded runtime start freezes profile and invocation configuration", "[daemon][ingress][configuration]") {
  daemon_workspace  workspace;
  const std::vector profile{centurion::runtime_policy::configuration_entry{"input_bytes", "2048"},
                            centurion::runtime_policy::configuration_entry{"run_deadline", "30s"}};
  const std::vector invocation{centurion::runtime_policy::configuration_entry{"input_bytes", "1024"}};
  const auto        configuration = centurion::runtime_policy::resolve_configuration(profile, invocation);
  REQUIRE(configuration.has_value());
  const auto                 policy     = centurion::runtime_policy::policy_snapshot_json(*configuration);
  const auto                 budget     = centurion::runtime_policy::budget_snapshot_json(*configuration);
  constexpr std::string_view request_id = "01990000-0000-7000-8000-0000000000a2";

  const auto started = run_daemon(centurion::daemon::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .profile_configuration_    = profile,
      .invocation_configuration_ = invocation,
      .mode_                     = centurion::daemon::run_mode::once,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
      .start_run_                = true,
      .start_request_id_         = std::string(request_id),
  });
  INFO((started.has_value() ? std::string_view{} : started.error()));
  REQUIRE(started.has_value());
  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository repository(database);
  const auto                            durable = repository.run(ledger_run_id(workspace.database_path(), request_id));
  REQUIRE(durable.has_value());
  REQUIRE(durable->has_value());
  CHECK((**durable).policy_snapshot_json_ == policy);
  CHECK((**durable).budget_snapshot_json_ == budget);
}

TEST_CASE("daemon startup durably resumes an eligible interrupted workflow", "[daemon][recovery][auto-resume]") {
  daemon_workspace workspace;
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());
  const auto run_id = seed_recovery_run(workspace.database_path(), true);

  auto recovered = run_daemon(centurion::daemon::runtime_configuration{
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
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());
  const auto run_id = seed_recovery_run(workspace.database_path(), true, centurion::store::run_status::runnable, "fake-1");

  auto executed = run_daemon(centurion::daemon::runtime_configuration{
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

  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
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
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());
  const auto run_id = seed_recovery_run(workspace.database_path(), true, centurion::store::run_status::runnable, "lua-5.5",
                                        R"lua(return workflow.complete([[{"lua":true}]]))lua");

  auto executed = run_daemon(centurion::daemon::runtime_configuration{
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
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());
  const auto run_id =
      seed_recovery_run(workspace.database_path(), true, centurion::store::run_status::runnable, "fake-1", "fake.echo(input)");

  auto executed = run_daemon(centurion::daemon::runtime_configuration{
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

  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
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
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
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

  auto resumed = run_daemon(centurion::daemon::runtime_configuration{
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
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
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

  auto resumed = run_daemon(centurion::daemon::runtime_configuration{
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
    REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                           .database_path_ = workspace.database_path(),
                           .mode_          = centurion::daemon::run_mode::migrate_only,
                       })
                .has_value());
    const auto run_id = seed_recovery_run(workspace.database_path(), false);
    REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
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
    REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                           .database_path_ = workspace.database_path(),
                           .mode_          = centurion::daemon::run_mode::migrate_only,
                       })
                .has_value());
    const auto run_id = seed_recovery_run(workspace.database_path(), true, centurion::store::run_status::waiting_user);
    REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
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

TEST_CASE("daemon startup seeds the builtin definition so run start needs no manual seeding", "[daemon][migration][ingress]") {
  daemon_workspace workspace;
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::once,
                     })
              .has_value());

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  auto                                  definition = workflows.definition(centurion::store::builtin_workflow_definition_id);
  REQUIRE(definition.has_value());
  REQUIRE(definition->has_value());
  CHECK((**definition).origin_ == centurion::store::workflow_origin::builtin);
  auto chat_definition = workflows.definition(centurion::store::interactive_chat_workflow_definition_id);
  REQUIRE(chat_definition.has_value());
  REQUIRE(chat_definition->has_value());
  CHECK((**chat_definition).source_sha256_ == centurion::store::interactive_chat_workflow_source_sha256);
  CHECK((**chat_definition).default_policy_json_ == centurion::store::interactive_chat_workflow_default_policy);

  // The daemon's normal initialization path owns builtin definition seeding,
  // so the command service can resolve its default definition afterwards.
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

  auto started = run_daemon(centurion::daemon::runtime_configuration{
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
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());

  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = run_daemon(centurion::daemon::runtime_configuration{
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

TEST_CASE("workflow supervisor consumes its distinct mapped polling interval", "[daemon][lifecycle][configuration]") {
  daemon_workspace workspace;
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());

  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_                    = workspace.database_path(),
        .mode_                             = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_         = 1,
        .max_workflow_concurrency_         = 1,
        .activity_poll_interval_           = std::chrono::seconds(5),
        .workflow_poll_interval_           = std::chrono::milliseconds(1),
        .console_projection_poll_interval_ = std::chrono::milliseconds(7),
        .shutdown_token_                   = token,
        .transport_                        = {.poll_interval_ = std::chrono::milliseconds(11)},
    });
    std::scoped_lock lock(outcome_mutex);
    outcome = std::move(result);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const auto run_id   = seed_pending_fake_run(workspace.database_path());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  auto       admitted = false;
  while (std::chrono::steady_clock::now() < deadline) {
    auto                                  database = open_database(workspace.database_path());
    centurion::store::workflow_repository workflows(database);
    auto                                  run = workflows.run(run_id);
    if (run.has_value() && run->has_value() && (**run).status_ != centurion::store::run_status::pending) {
      admitted = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  daemon.request_stop();
  daemon.join();

  CHECK(admitted);
  std::scoped_lock lock(outcome_mutex);
  REQUIRE(outcome.has_value());
  INFO((outcome->has_value() ? std::string_view{} : outcome->error()));
  CHECK(outcome->has_value());
}

TEST_CASE("daemon-restart recovery's suspended/resumed events round-trip through watch_run and follow_run",
          "[daemon][service][follow][recovery]") {
  daemon_workspace workspace;
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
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

  auto recovered = run_daemon(centurion::daemon::runtime_configuration{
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
constexpr std::uint8_t tcp_method_start_run       = 1;
constexpr std::uint8_t tcp_method_watch_run       = 3;
constexpr std::uint8_t tcp_method_create_console  = 4;
constexpr std::uint8_t tcp_method_health          = 8;
constexpr std::uint8_t tcp_method_submit_console  = 9;
constexpr std::uint8_t tcp_method_command_catalog = 11;
constexpr std::uint8_t tcp_frame_message          = 1;
constexpr std::uint8_t tcp_frame_end              = 2;
constexpr std::uint8_t tcp_frame_error            = 3;

// Fixed 64-character hex bearer token these tests configure the daemon's
// listener with directly through `transport_config::token_`, so they never
// touch a real `~/.centurion/token` (task 4992). Every request frame's
// payload is `[64-byte hex token][serialized centurion.v1 request]`.
constexpr std::string_view tcp_test_token = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
static_assert(tcp_test_token.size() == 64);

class fake_model_server {
  std::filesystem::path _ready_path;
  pid_t                 _pid{-1};
  int                   _watchdog_writer{-1};
  std::string           _base_url;

public:
  explicit fake_model_server(std::string_view fixture = "chat_success.json", int extra_watchdog_fd = -1, int exit_notify_fd = -1)
      : _ready_path(std::filesystem::temp_directory_path() /
                    std::format("centurion-daemon-model-ready-{}-{}.json", static_cast<long>(::getpid()),
                                std::chrono::steady_clock::now().time_since_epoch().count())) {
    const auto scenario = std::filesystem::path(CENTURION_DAEMON_FIXTURES) / fixture;
    int        watchdog[2]{};
    if (::pipe(watchdog) != 0) {
      throw std::runtime_error("failed to create fake CLIProxyAPI watchdog pipe");
    }
    const auto reader_flags            = ::fcntl(watchdog[0], F_GETFD);
    const auto writer_flags            = ::fcntl(watchdog[1], F_GETFD);
    const auto configured_writer       = writer_flags >= 0 && ::fcntl(watchdog[1], F_SETFD, writer_flags | FD_CLOEXEC) == 0;
    const auto configured_writer_flags = configured_writer ? ::fcntl(watchdog[1], F_GETFD) : -1;
    if (reader_flags < 0 || writer_flags < 0 || (reader_flags & FD_CLOEXEC) != 0 || !configured_writer ||
        configured_writer_flags < 0 || (configured_writer_flags & FD_CLOEXEC) == 0) {
      ::close(watchdog[0]);
      ::close(watchdog[1]);
      throw std::runtime_error("failed to configure fake CLIProxyAPI watchdog descriptor inheritance");
    }
    std::vector<std::string> arguments{CENTURION_PYTHON_EXECUTABLE,
                                       CENTURION_FAKE_CLIPROXYAPI,
                                       "--scenario",
                                       scenario.string(),
                                       "--ready-file",
                                       _ready_path.string(),
                                       "--watchdog-fd",
                                       std::to_string(watchdog[0])};
    if (extra_watchdog_fd >= 0) {
      arguments.insert(arguments.end(), {"--watchdog-fd", std::to_string(extra_watchdog_fd)});
    }
    if (exit_notify_fd >= 0) {
      arguments.insert(arguments.end(), {"--exit-notify-fd", std::to_string(exit_notify_fd)});
    }
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1U);
    for (auto& argument : arguments) {
      argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    _pid = ::fork();
    if (_pid == 0) {
      ::close(watchdog[1]);
      ::execv(CENTURION_PYTHON_EXECUTABLE, argv.data());
      std::_Exit(127);
    }
    if (_pid < 0) {
      ::close(watchdog[0]);
      ::close(watchdog[1]);
      throw std::runtime_error("failed to fork fake CLIProxyAPI");
    }
    ::close(watchdog[0]);
    _watchdog_writer = watchdog[1];
    if (extra_watchdog_fd >= 0) {
      ::close(extra_watchdog_fd);
    }
    if (exit_notify_fd >= 0) {
      ::close(exit_notify_fd);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
      std::ifstream ready(_ready_path);
      const auto    document = ready ? std::string(std::istreambuf_iterator<char>(ready), {}) : std::string{};
      const auto    marker   = document.find("\"base_url\": \"");
      if (marker != std::string::npos) {
        const auto begin = marker + std::string_view("\"base_url\": \"").size();
        _base_url        = document.substr(begin, document.find('"', begin) - begin);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    stop();
    throw std::runtime_error("fake CLIProxyAPI did not become ready");
  }

  ~fake_model_server() {
    stop();
  }

  fake_model_server(const fake_model_server&)                    = delete;
  auto operator=(const fake_model_server&) -> fake_model_server& = delete;

  [[nodiscard]] auto base_url() const -> std::string_view {
    return _base_url;
  }

  [[nodiscard]] auto pid() const -> pid_t {
    return _pid;
  }

  [[nodiscard]] auto chat_request_count() const -> std::size_t {
    const auto                 response  = request_ledger();
    constexpr std::string_view chat_path = R"json("path":"/v1/chat/completions")json";
    return static_cast<std::size_t>(std::ranges::distance(response | std::views::split(chat_path)) - 1);
  }

  [[nodiscard]] auto request_ledger_contains(std::string_view text) const -> bool {
    return request_ledger().contains(text);
  }

private:
  [[nodiscard]] auto request_ledger() const -> std::string {
    const auto authority_begin = _base_url.find("//") + 2U;
    const auto port_separator  = _base_url.find(':', authority_begin);
    const auto path_separator  = _base_url.find('/', port_separator);
    REQUIRE(port_separator != std::string::npos);
    REQUIRE(path_separator != std::string::npos);
    const auto host = _base_url.substr(authority_begin, port_separator - authority_begin);
    const auto port =
        static_cast<std::uint16_t>(std::stoul(_base_url.substr(port_separator + 1U, path_separator - port_separator - 1U)));
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    ::sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port   = htons(port);
    REQUIRE(::inet_pton(AF_INET, host.c_str(), &address.sin_addr) == 1);
    REQUIRE(::connect(fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0);
    const auto request = std::format("GET /__fake/requests HTTP/1.1\r\nHost: {}\r\nConnection: close\r\n\r\n", host);
    REQUIRE(::send(fd, request.data(), request.size(), 0) == static_cast<ssize_t>(request.size()));
    std::string            response;
    std::array<char, 4096> buffer{};
    auto                   received = ::recv(fd, buffer.data(), buffer.size(), 0);
    while (received > 0) {
      response.append(buffer.data(), static_cast<std::size_t>(received));
      received = ::recv(fd, buffer.data(), buffer.size(), 0);
    }
    ::close(fd);
    return response;
  }

  auto stop() noexcept -> void {
    if (_watchdog_writer >= 0) {
      ::close(_watchdog_writer);
      _watchdog_writer = -1;
    }
    if (_pid > 0) {
      ::kill(_pid, SIGTERM);
      static_cast<void>(::waitpid(_pid, nullptr, 0));
      _pid = -1;
    }
    std::error_code ignored;
    std::filesystem::remove(_ready_path, ignored);
  }
};

auto fake_process_gone(pid_t pid, std::chrono::seconds timeout) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    errno = 0;
    if (::kill(pid, 0) == -1 && errno == ESRCH) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

auto pipe_reached_eof(int fd, std::chrono::seconds timeout) -> bool {
  ::pollfd   descriptor{.fd = fd, .events = POLLIN | POLLHUP, .revents = 0};
  const auto ready = ::poll(std::addressof(descriptor), 1,
                            static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count()));
  if (ready <= 0) {
    return false;
  }
  char byte{};
  return ::read(fd, std::addressof(byte), 1) == 0;
}

TEST_CASE("daemon CLIProxyAPI fake exits without holding CTest capture pipes when its launcher crashes",
          "[daemon][model][fixture][lifecycle][crash]") {
  int cleanup_to_fake[2]{};
  int fake_to_test[2]{};
  int pid_to_test[2]{};
  REQUIRE(::pipe(cleanup_to_fake) == 0);
  REQUIRE(::pipe(fake_to_test) == 0);
  REQUIRE(::pipe(pid_to_test) == 0);
  const auto launcher = ::fork();
  REQUIRE(launcher >= 0);
  if (launcher == 0) {
    ::close(cleanup_to_fake[1]);
    ::close(fake_to_test[0]);
    ::close(pid_to_test[0]);
    try {
      fake_model_server fake("chat_success.json", cleanup_to_fake[0], fake_to_test[1]);
      const auto        fake_pid = fake.pid();
      if (::write(pid_to_test[1], std::addressof(fake_pid), sizeof(fake_pid)) != sizeof(fake_pid)) {
        std::_Exit(1);
      }
      ::raise(SIGKILL);
      std::_Exit(1);
    } catch (...) {
      std::_Exit(1);
    }
  }
  ::close(cleanup_to_fake[0]);
  ::close(fake_to_test[1]);
  ::close(pid_to_test[1]);

  pid_t fake_pid{-1};
  REQUIRE(::read(pid_to_test[0], std::addressof(fake_pid), sizeof(fake_pid)) == sizeof(fake_pid));
  ::close(pid_to_test[0]);
  REQUIRE(fake_pid > 0);

  int launcher_status{};
  REQUIRE(::waitpid(launcher, std::addressof(launcher_status), 0) == launcher);
  REQUIRE(WIFSIGNALED(launcher_status));
  CHECK(WTERMSIG(launcher_status) == SIGKILL);

  const auto capture_pipe_closed = pipe_reached_eof(fake_to_test[0], std::chrono::seconds(3));
  const auto fake_exited         = fake_process_gone(fake_pid, std::chrono::seconds(3));
  CHECK(capture_pipe_closed);
  CHECK(fake_exited);

  ::close(cleanup_to_fake[1]);
  if (!fake_exited) {
    static_cast<void>(::kill(fake_pid, SIGKILL));
  }
  ::close(fake_to_test[0]);
}

TEST_CASE("daemon restart recovers original version-1 chat input with selected workspace under zero-tool authority",
          "[daemon][console][chat][model][compatibility][restart][recovery]") {
  fake_model_server provider("chat_success.json");
  verify_retained_v1_recovery(
      provider.base_url(), [&] { return provider.chat_request_count(); },
      [&](std::string_view text) { return provider.request_ledger_contains(text); });
}

// Every daemon started below binds a kernel-assigned listener port rather than a
// hand-picked one; the rationale for that rule lives with the shared helper in
// tests/support/ephemeral_port.cppm.
using centurion::test::reserve_ephemeral_port;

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

// Closes a descriptor on every exit path, including the throw a failing Catch2
// assertion performs. Helpers below assert between connect and close, so an
// explicit `::close` at the end of the happy path leaks the descriptor exactly
// when a test is already failing and the process is about to run more cases.
class scoped_fd {
  int _fd{-1};

public:
  explicit scoped_fd(int fd) noexcept : _fd(fd) {
  }

  ~scoped_fd() {
    if (_fd >= 0) {
      ::close(_fd);
    }
  }

  scoped_fd(const scoped_fd&)                    = delete;
  auto operator=(const scoped_fd&) -> scoped_fd& = delete;

  [[nodiscard]] auto get() const noexcept -> int {
    return _fd;
  }
};

// Renders arbitrary frame bytes safely for a failure message: printable ASCII is
// kept, everything else becomes \xNN. A protobuf payload is binary, and pasting
// it raw into a test report can truncate the message at a NUL or scramble the
// terminal.
auto escape_payload(std::string_view payload) -> std::string {
  std::string escaped;
  escaped.reserve(payload.size());
  for (const char byte : payload) {
    const auto code = static_cast<unsigned char>(byte);
    if (code >= 0x20U && code < 0x7fU && code != '\\') {
      escaped.push_back(byte);
    } else {
      escaped += std::format("\\x{:02x}", code);
    }
  }
  return escaped;
}

auto create_console_over_tcp(std::uint16_t port, std::string_view request_id) -> std::string {
  const scoped_fd connection(tcp_connect(port));
  const int       fd = connection.get();
  REQUIRE(fd >= 0);
  ::centurion::v1::CreateConsoleSessionRequest request;
  request.set_request_id(request_id);
  std::string encoded;
  REQUIRE(request.SerializeToString(&encoded));
  REQUIRE(tcp_send(fd, tcp_method_create_console, encoded));
  auto frame = tcp_read(fd);
  REQUIRE(frame.has_value());
  // Protobuf parsing is permissive, so a payload that is not a
  // CreateConsoleSessionResponse still parses as a default-constructed message
  // and the caller silently receives an empty session id. Report the daemon's
  // actual answer here instead of letting the real failure resurface later as
  // an unrelated assertion.
  if (frame->kind_ != tcp_frame_message) {
    // The decode is reported *alongside* the raw bytes, never instead of them.
    // Protobuf parsing is permissive enough that ParseFromString succeeds on
    // most arbitrary byte strings and then yields an empty DebugString(), so a
    // `decoded : raw` conditional is effectively `decoded` — and a frame that is
    // not an ErrorDetail would report nothing at all, which is precisely the
    // case a failing test needs to see.
    ::centurion::v1::ErrorDetail detail;
    const auto                   decoded =
        detail.ParseFromString(frame->payload_) ? detail.DebugString() : std::string("<not decodable as ErrorDetail>");
    FAIL("create console session returned frame kind " << static_cast<unsigned>(frame->kind_) << ": as ErrorDetail [" << decoded
                                                       << "], raw payload [" << escape_payload(frame->payload_) << "]");
    return {};
  }
  ::centurion::v1::CreateConsoleSessionResponse response;
  REQUIRE(response.ParseFromString(frame->payload_));
  INFO(response.DebugString());
  REQUIRE_FALSE(response.session().id().empty());
  return response.session().id();
}

auto submit_chat_over_tcp(std::uint16_t port, std::string_view request_id, std::string_view session_id, std::string_view input)
    -> ::centurion::v1::SubmitConsoleInputResponse {
  const int fd = tcp_connect(port);
  REQUIRE(fd >= 0);
  ::centurion::v1::SubmitConsoleInputRequest request;
  request.set_request_id(request_id);
  request.set_console_session_id(session_id);
  request.set_input(input);
  std::string encoded;
  REQUIRE(request.SerializeToString(&encoded));
  REQUIRE(tcp_send(fd, tcp_method_submit_console, encoded));
  auto frame = tcp_read(fd);
  REQUIRE(frame.has_value());
  REQUIRE(frame->kind_ == tcp_frame_message);
  ::centurion::v1::SubmitConsoleInputResponse response;
  REQUIRE(response.ParseFromString(frame->payload_));
  ::close(fd);
  return response;
}

auto submit_chat_error_over_tcp(std::uint16_t port, std::string_view request_id, std::string_view session_id,
                                std::string_view input) -> ::centurion::v1::ErrorDetail {
  const int fd = tcp_connect(port);
  REQUIRE(fd >= 0);
  ::centurion::v1::SubmitConsoleInputRequest request;
  request.set_request_id(request_id);
  request.set_console_session_id(session_id);
  request.set_input(input);
  std::string encoded;
  REQUIRE(request.SerializeToString(&encoded));
  REQUIRE(tcp_send(fd, tcp_method_submit_console, encoded));
  auto frame = tcp_read(fd);
  REQUIRE(frame.has_value());
  REQUIRE(frame->kind_ == tcp_frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(frame->payload_));
  ::close(fd);
  return detail;
}

auto verify_degraded_chat_startup(daemon_workspace& workspace, std::optional<std::string> model_base_url, std::uint16_t port)
    -> void {
  const auto                                      refresh_transport_configured = model_base_url.has_value();
  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::move(model_base_url),
        .model_api_key_            = "test-key",
    });
    std::scoped_lock lock(outcome_mutex);
    outcome = std::move(result);
  });

  std::string encoded;
  const int   create_fd = tcp_connect(port);
  REQUIRE(create_fd >= 0);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("019c0000-0000-7000-8000-00000000d001");
  create.set_title("degraded provider console");
  REQUIRE(create.SerializeToString(&encoded));
  REQUIRE(tcp_send(create_fd, tcp_method_create_console, encoded));
  auto create_frame = tcp_read(create_fd);
  REQUIRE(create_frame.has_value());
  REQUIRE(create_frame->kind_ == tcp_frame_message);
  ::centurion::v1::CreateConsoleSessionResponse created;
  REQUIRE(created.ParseFromString(create_frame->payload_));
  const auto session_id = created.session().id();
  ::close(create_fd);

  const int health_fd = tcp_connect(port);
  REQUIRE(health_fd >= 0);
  ::centurion::v1::CheckRequest health_request;
  health_request.set_service("centurion.v1.ConsoleService");
  REQUIRE(health_request.SerializeToString(&encoded));
  REQUIRE(tcp_send(health_fd, tcp_method_health, encoded));
  auto health_frame = tcp_read(health_fd);
  REQUIRE(health_frame.has_value());
  REQUIRE(health_frame->kind_ == tcp_frame_message);
  ::centurion::v1::CheckResponse health;
  REQUIRE(health.ParseFromString(health_frame->payload_));
  CHECK(health.status() == ::centurion::v1::HEALTH_STATUS_SERVING);
  CHECK(health.capabilities().at("centurion.console") == 1U);
  CHECK(health.capabilities().at("centurion.console.command_catalog") == 9U);
  CHECK(health.capabilities().at("centurion.console.run_control") == 1U);
  CHECK(health.capabilities().at("centurion.console.models_refresh") == (refresh_transport_configured ? 1U : 0U));
  CHECK(health.capabilities().at("centurion.console.chat") == 0U);
  CHECK(health.capabilities().at("centurion.console.chat.durable_model_routing") == 0U);
  CHECK(health.capabilities().at("centurion.console.chat.agent_sessions") == 1U);
  CHECK(health.capabilities().at("centurion.console.chat.model_tool_loop") == 0U);
  ::close(health_fd);

  const int chat_fd = tcp_connect(port);
  REQUIRE(chat_fd >= 0);
  ::centurion::v1::SubmitConsoleInputRequest chat;
  chat.set_request_id("019c0000-0000-7000-8000-00000000d002");
  chat.set_console_session_id(session_id);
  chat.set_input("do not persist this conversational turn");
  REQUIRE(chat.SerializeToString(&encoded));
  REQUIRE(tcp_send(chat_fd, tcp_method_submit_console, encoded));
  auto rejected = tcp_read(chat_fd);
  REQUIRE(rejected.has_value());
  REQUIRE(rejected->kind_ == tcp_frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(rejected->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_UNAVAILABLE);
  ::close(chat_fd);

  CHECK(table_row_count(workspace.database_path(), "console_entries") == 0);
  CHECK(table_row_count(workspace.database_path(), "console_turns") == 0);
  CHECK(table_row_count(workspace.database_path(), "console_run_links") == 0);
  CHECK(table_row_count(workspace.database_path(), "workflow_runs") == 0);

  const int command_fd = tcp_connect(port);
  REQUIRE(command_fd >= 0);
  ::centurion::v1::SubmitConsoleInputRequest command;
  command.set_request_id("019c0000-0000-7000-8000-00000000d003");
  command.set_console_session_id(session_id);
  command.set_input("/help");
  REQUIRE(command.SerializeToString(&encoded));
  REQUIRE(tcp_send(command_fd, tcp_method_submit_console, encoded));
  auto command_frame = tcp_read(command_fd);
  REQUIRE(command_frame.has_value());
  REQUIRE(command_frame->kind_ == tcp_frame_message);
  ::centurion::v1::SubmitConsoleInputResponse command_result;
  REQUIRE(command_result.ParseFromString(command_frame->payload_));
  CHECK(command_result.result().disposition() == ::centurion::v1::CONSOLE_INPUT_DISPOSITION_COMMAND);
  ::close(command_fd);

  const int catalog_fd = tcp_connect(port);
  REQUIRE(catalog_fd >= 0);
  ::centurion::v1::GetConsoleCommandCatalogRequest catalog_request;
  REQUIRE(catalog_request.SerializeToString(&encoded));
  REQUIRE(tcp_send(catalog_fd, tcp_method_command_catalog, encoded));
  auto catalog_frame = tcp_read(catalog_fd);
  REQUIRE(catalog_frame.has_value());
  REQUIRE(catalog_frame->kind_ == tcp_frame_message);
  ::centurion::v1::GetConsoleCommandCatalogResponse catalog;
  REQUIRE(catalog.ParseFromString(catalog_frame->payload_));
  CHECK(catalog.catalog().version() == 9U);
  const auto refresh =
      std::ranges::find(catalog.catalog().commands(), std::string{"models.refresh"}, &::centurion::v1::ConsoleCommand::key);
  REQUIRE(refresh != catalog.catalog().commands().end());
  CHECK(refresh->available() == refresh_transport_configured);
  CHECK(refresh->required_capability().empty() == refresh_transport_configured);
  for (const auto key : {"run.pause", "run.resume", "run.cancel"}) {
    const auto control = std::ranges::find(catalog.catalog().commands(), std::string{key}, &::centurion::v1::ConsoleCommand::key);
    REQUIRE(control != catalog.catalog().commands().end());
    CHECK(control->available());
    CHECK(control->required_capability().empty());
  }
  ::close(catalog_fd);

  daemon.request_stop();
  daemon.join();
  std::scoped_lock lock(outcome_mutex);
  REQUIRE(outcome.has_value());
  INFO((outcome->has_value() ? std::string_view{} : outcome->error()));
  CHECK(outcome->has_value());
}

} // namespace

TEST_CASE("continuous daemon serves the builtin workflow over loopback TCP to a terminal event", "[daemon][tcp][integration]") {
  daemon_workspace workspace;
  // The migrate-only edge pass prepares only the schema; the subsequent
  // continuous engine initialization seeds the builtin workflow before it
  // serves this TCP StartRun.
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());

  const std::uint16_t                             test_port = reserve_ephemeral_port();
  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = test_port, .token_ = std::string(tcp_test_token)},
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
  const int health_fd = tcp_connect(test_port);
  REQUIRE(health_fd >= 0);
  ::centurion::v1::CheckRequest health_request;
  health_request.set_service("centurion.v1.ConsoleService");
  std::string health_encoded;
  REQUIRE(health_request.SerializeToString(&health_encoded));
  REQUIRE(tcp_send(health_fd, tcp_method_health, health_encoded));
  auto health_message = tcp_read(health_fd);
  REQUIRE(health_message.has_value());
  REQUIRE(health_message->kind_ == tcp_frame_message);
  ::centurion::v1::CheckResponse health;
  REQUIRE(health.ParseFromString(health_message->payload_));
  CHECK(health.capabilities().at("centurion.console.chat") == 0U);
  CHECK(health.capabilities().at("centurion.console.chat.deterministic_lua_activities") == 1U);
  CHECK(health.capabilities().at("centurion.console.chat.builtin_chat_workflow") == 1U);
  CHECK(health.capabilities().at("centurion.console.chat.durable_model_routing") == 0U);
  CHECK(health.capabilities().at("centurion.console.chat.agent_sessions") == 1U);
  CHECK(health.capabilities().at("centurion.console.chat.prompt_compilation") == 1U);
  CHECK(health.capabilities().at("centurion.console.chat.model_tool_loop") == 0U);
  CHECK(health.capabilities().at("centurion.console.chat.console_response_activity") == 1U);
  auto health_end = tcp_read(health_fd);
  REQUIRE(health_end.has_value());
  CHECK(health_end->kind_ == tcp_frame_end);

  ::close(health_fd);
  daemon.request_stop();
  daemon.join();

  std::scoped_lock lock(outcome_mutex);
  REQUIRE(outcome.has_value());
  INFO((outcome->has_value() ? std::string_view{} : outcome->error()));
  CHECK(outcome->has_value());
}

// A short owner-only runtime directory under /tmp for the composed Unix socket.
// macOS $TMPDIR paths overflow the ~104-byte sun_path limit once the socket name
// is appended, so the socket lives under a deliberately short /tmp prefix that is
// chmod 0700 (the owner-only parent the Unix listener requires before readiness).
struct composed_runtime {
  std::filesystem::path dir;

  composed_runtime()
      : dir(std::filesystem::path("/tmp") /
            std::format("cu-daemon-{}-{}", ::getpid(), std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
  }

  ~composed_runtime() {
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
  }

  [[nodiscard]] auto socket() const -> std::filesystem::path {
    return dir / "centuriond-v1.sock";
  }

  composed_runtime(const composed_runtime&)                    = delete;
  auto operator=(const composed_runtime&) -> composed_runtime& = delete;
};

auto unix_socket_accepts(const std::filesystem::path& socket) -> bool {
  const auto& native = socket.native();
  if (native.empty() || native.size() >= sizeof(::sockaddr_un{}.sun_path)) {
    return false;
  }
  ::sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, native.c_str(), native.size());
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return false;
  }
  const bool connected = ::connect(fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0;
  ::close(fd);
  return connected;
}

auto unix_socket_ready(const std::filesystem::path& socket) -> bool {
  if (!unix_socket_accepts(socket)) {
    return false;
  }
  struct stat metadata{};
  return ::lstat(socket.c_str(), &metadata) == 0 && S_ISSOCK(metadata.st_mode) && metadata.st_uid == ::geteuid() &&
         (metadata.st_mode & 0077) == 0;
}

auto composed_service_plane(const std::filesystem::path& socket) -> centurion::config::service_plane_snapshot {
  centurion::config::service_plane_snapshot snapshot; // defaults: local enabled, remote off
  snapshot.local_.enabled_   = true;
  snapshot.local_.socket_    = socket;
  snapshot.local_.principal_ = "local-owner";
  snapshot.local_.scopes_    = {"centurion.local.v1"};
  return snapshot;
}

TEST_CASE("continuous daemon composes and hosts the service-plane Unix listener beside the loopback adapter",
          "[daemon][service-plane][composition][integration]") {
  daemon_workspace workspace;
  composed_runtime runtime;
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());

  const std::uint16_t                             test_port = reserve_ephemeral_port();
  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = test_port, .token_ = std::string(tcp_test_token)},
        .service_plane_            = composed_service_plane(runtime.socket()),
    });
    std::scoped_lock lock(outcome_mutex);
    outcome = std::move(result);
  });

  // Readiness is the composed set: the loopback TCP port and the owner-only Unix
  // socket must both accept with their completed owner-only boundary before the
  // daemon is serving. Poll briefly because bind can precede chmod during
  // listener initialization.
  const int loopback = tcp_connect(test_port);
  REQUIRE(loopback >= 0);
  ::close(loopback);

  bool unix_ready = false;
  for (int attempt = 0; attempt < 200 && !unix_ready; ++attempt) {
    unix_ready = unix_socket_ready(runtime.socket());
    if (!unix_ready) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  CHECK(unix_ready);

  // The composed Unix socket is owner-only beneath the owner-only runtime dir.
  struct stat metadata{};
  REQUIRE(::lstat(runtime.socket().c_str(), &metadata) == 0);
  CHECK(S_ISSOCK(metadata.st_mode));
  CHECK((metadata.st_mode & 0077) == 0);

  // Clean multi-listener drain: shutdown tears every composed listener down in the
  // listener-first window before executors/repositories die.
  daemon.request_stop();
  daemon.join();

  std::scoped_lock lock(outcome_mutex);
  REQUIRE(outcome.has_value());
  INFO((outcome->has_value() ? std::string_view{} : outcome->error()));
  CHECK(outcome->has_value());
  // A clean shutdown removes the owned socket.
  CHECK_FALSE(std::filesystem::exists(runtime.socket()));
}

TEST_CASE("daemon startup fails before readiness when a composed listener's config is unsafe",
          "[daemon][service-plane][composition][fail-before-ready]") {
  daemon_workspace workspace;
  composed_runtime runtime;
  // Widen the runtime directory to world access: an unsafe owner-only parent that
  // the Unix listener must reject before the daemon can become ready.
  std::filesystem::permissions(runtime.dir, std::filesystem::perms::all, std::filesystem::perm_options::replace);

  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());

  // Composition happens in continuous mode; an already-stopped token means that
  // even if (contrary to the invariant under test) startup were to SUCCEED, the
  // run loop exits immediately rather than blocking — so a broken invariant is a
  // failed assertion here, never a hung test.
  std::stop_source stopped;
  stopped.request_stop();

  // initialize() constructs the composed listeners before it reports ready, so a
  // listener that cannot bind safely fails startup here — run() returns an error
  // and no socket is left behind (ADR-0032: config errors fail before readiness).
  auto result = run_daemon(centurion::daemon::runtime_configuration{
      .database_path_  = workspace.database_path(),
      .mode_           = centurion::daemon::run_mode::continuous,
      .shutdown_token_ = stopped.get_token(),
      .transport_      = {.enabled_ = true, .port_ = reserve_ephemeral_port(), .token_ = std::string(tcp_test_token)},
      .service_plane_  = composed_service_plane(runtime.socket()),
  });
  REQUIRE_FALSE(result.has_value());
  CHECK_FALSE(std::filesystem::exists(runtime.socket()));
}

TEST_CASE("continuous daemon shuts down cleanly with an active loopback follower",
          "[daemon][tcp][shutdown][fault-matrix][recovery]") {
  daemon_workspace workspace;
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());

  const std::uint16_t                             test_port = reserve_ephemeral_port();
  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = test_port, .token_ = std::string(tcp_test_token)},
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

TEST_CASE("raw CLIProxyAPI discovery does not overstate chat readiness", "[daemon][console][chat][model][readiness]") {
  daemon_workspace  workspace;
  fake_model_server provider("chat_models_raw.json");
  verify_degraded_chat_startup(workspace, std::string(provider.base_url()), reserve_ephemeral_port());
}

TEST_CASE("absent CLIProxyAPI leaves non-chat console operations serving", "[daemon][console][chat][model][degraded]") {
  daemon_workspace workspace;
  verify_degraded_chat_startup(workspace, std::nullopt, reserve_ephemeral_port());
}

TEST_CASE("unreachable CLIProxyAPI leaves non-chat console operations serving", "[daemon][console][chat][model][degraded]") {
  daemon_workspace workspace;
  verify_degraded_chat_startup(workspace, "http://127.0.0.1:1/v1", reserve_ephemeral_port());
}

TEST_CASE("unhealthy CLIProxyAPI leaves non-chat console operations serving", "[daemon][console][chat][model][degraded]") {
  daemon_workspace  workspace;
  fake_model_server provider("chat_models_unhealthy.json");
  verify_degraded_chat_startup(workspace, std::string(provider.base_url()), reserve_ephemeral_port());
}

TEST_CASE("malformed CLIProxyAPI catalog leaves non-chat console operations serving",
          "[daemon][console][chat][model][degraded]") {
  daemon_workspace  workspace;
  fake_model_server provider("chat_models_malformed.json");
  verify_degraded_chat_startup(workspace, std::string(provider.base_url()), reserve_ephemeral_port());
}

TEST_CASE("interactive Auto distinguishes short and long rate limits and proven pre-effect transport",
          "[daemon][console][chat][model][routing][fallback][recovery][SCN-1948][SCN-1951]") {
  struct routing_case {
    std::string_view                     fixture_;
    centurion::daemon::model_child_fault fault_;
    bool                                 pre_effect_transport_{};
    std::string_view                     expected_failures_;
    std::string_view                     expected_routes_;
    std::int64_t                         expected_checkpoints_;
    std::size_t                          expected_requests_{2U};
  };
  constexpr std::array cases{
      routing_case{"chat_rate_limit_short.json", centurion::daemon::model_child_fault::none, false, "rate_limited_short",
                   "openai/gpt-5.4-mini,openai/gpt-5.4-mini", 1U},
      routing_case{"chat_success.json", centurion::daemon::model_child_fault::none, false, "rate_limited_long",
                   "openai/gpt-5.4-mini,openai/gpt-5.4", 2U},
      routing_case{"chat_multi_success.json", centurion::daemon::model_child_fault::none, true,
                   "transport_unreachable_pre_effect", "openai/gpt-5.4-mini,openai/gpt-5.4", 2U, 1U},
  };
  for (const auto& test : cases) {
    DYNAMIC_SECTION(test.fixture_) {
      daemon_workspace                                workspace;
      fake_model_server                               provider(test.fixture_);
      const auto                                      port = reserve_ephemeral_port();
      std::optional<std::expected<void, std::string>> outcome;
      std::jthread                                    daemon([&](std::stop_token token) {
        outcome = run_daemon_test(
            daemon_test_configuration{.database_path_            = workspace.database_path(),
                                      .mode_                     = centurion::daemon::run_mode::continuous,
                                      .max_activity_concurrency_ = 1U,
                                      .activity_poll_interval_   = std::chrono::milliseconds(1),
                                      .shutdown_token_           = token,
                                      .transport_      = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
                                      .model_base_url_ = std::string(provider.base_url()),
                                      .model_api_key_  = "test-key",
                                      .model_child_fault_ = test.fault_,
                                      .model_http_fetch_  = test.pre_effect_transport_ ? pre_effect_transport_once()
                                                                                       : centurion::daemon::model_http_fetch{}});
      });
      const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-000000000901");
      static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-000000000902", session, "route me"));
      wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", "completed");
      CHECK(provider.chat_request_count() == test.expected_requests_);
      CHECK(database_text(workspace.database_path(),
                          "SELECT group_concat(provider || '/' || model) FROM model_attempts ORDER BY ordinal") ==
            test.expected_routes_);
      CHECK(database_text(workspace.database_path(), "SELECT failure_class FROM model_attempts ORDER BY ordinal LIMIT 1") ==
            test.expected_failures_);
      CHECK(table_row_count(workspace.database_path(), "agent_turn_checkpoints") == test.expected_checkpoints_);
      if (test.expected_checkpoints_ == 2U) {
        CHECK(database_text(workspace.database_path(),
                            "SELECT kind || '|' || json_extract(remaining_budget_json, '$.maximum_attempts') || '|' || "
                            "json_extract(remaining_budget_json, '$.maximum_fallbacks') FROM agent_turn_checkpoints "
                            "ORDER BY ordinal DESC LIMIT 1") == "handoff|2|0");
        CHECK(database_text(workspace.database_path(),
                            "SELECT checkpoints.kind FROM model_attempts attempts JOIN agent_turn_checkpoints checkpoints "
                            "ON checkpoints.id = attempts.input_checkpoint_id WHERE attempts.ordinal = 2") == "handoff");
      }
      daemon.request_stop();
      daemon.join();
      REQUIRE(outcome.has_value());
      REQUIRE(outcome->has_value());
      if (test.expected_checkpoints_ == 2U) {
        auto                                    database = open_database(workspace.database_path());
        centurion::store::agent_turn_repository turns(database);
        centurion::store::tool_call_repository  tools(database);
        centurion::store::workflow_repository   runs(database);
        centurion::service::agent_service       inspection(turns, tools, runs);
        ::centurion::v1::GetAgentTurnRequest    request;
        request.set_console_session_id(session);
        const auto turn_id = database_text(workspace.database_path(), "SELECT id FROM agent_turns LIMIT 1");
        REQUIRE(turn_id.has_value());
        request.set_turn_id(*turn_id);
        const auto principal =
            database_text(workspace.database_path(), "SELECT owner_principal FROM console_sessions ORDER BY created_at LIMIT 1");
        REQUIRE(principal.has_value());
        auto inspected = inspection.get(request, *principal);
        INFO((inspected ? std::string_view{} : inspected.error().message()));
        REQUIRE(inspected.has_value());
        CHECK(inspected->snapshot().attempts_size() == 2);
        REQUIRE(inspected->snapshot().fallbacks_size() == 1);
        CHECK(inspected->snapshot().fallbacks(0).reason() == test.expected_failures_);
        CHECK(inspected->snapshot().fallbacks(0).checkpoint_id() == inspected->snapshot().attempts(1).input_checkpoint_id());
      }
    }
  }
}

TEST_CASE("pinned interactive route never crosses identity after a long rate limit",
          "[daemon][console][chat][model][routing][pin][recovery][SCN-1949]") {
  daemon_workspace                                workspace;
  fake_model_server                               provider("chat_success.json");
  const auto                                      port = reserve_ephemeral_port();
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon({.database_path_            = workspace.database_path(),
                          .mode_                     = centurion::daemon::run_mode::continuous,
                          .max_activity_concurrency_ = 1U,
                          .activity_poll_interval_   = std::chrono::milliseconds(1),
                          .shutdown_token_           = token,
                          .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
                          .model_base_url_           = std::string(provider.base_url()),
                          .model_api_key_            = "test-key"});
  });
  const auto                                      session = create_console_over_tcp(port, "019c0000-0000-7000-8000-000000000911");
  const auto principal = database_text(workspace.database_path(), "SELECT owner_principal FROM console_sessions LIMIT 1");
  REQUIRE(principal.has_value());
  {
    auto                                        database = open_database(workspace.database_path());
    centurion::store::model_registry_repository models(database);
    auto                                        current = models.current_console_selection(*principal, session);
    REQUIRE(current.has_value());
    REQUIRE(models
                .select_console_model({.selection_id_       = "019c0000-0000-7000-8000-000000000914",
                                       .console_session_id_ = session,
                                       .expected_revision_  = current->revision_,
                                       .mode_               = centurion::store::console_model_selection_mode::pinned,
                                       .provider_           = std::string{"openai"},
                                       .model_              = std::string{"gpt-5.4-mini"},
                                       .created_at_         = daemon_time(1)},
                                      {.principal_      = *principal,
                                       .request_id_     = "019c0000-0000-7000-8000-000000000912",
                                       .api_version_    = "centurion.v1",
                                       .service_        = "ConsoleService",
                                       .method_         = "SelectConsoleModel",
                                       .request_sha256_ = "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"})
                .has_value());
  }
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-000000000913", session, "stay pinned"));
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", "failed");
  CHECK(table_row_count(workspace.database_path(), "model_attempts") == 1);
  CHECK(database_text(workspace.database_path(), "SELECT provider || '/' || model FROM model_attempts") == "openai/gpt-5.4-mini");
  CHECK(database_text(workspace.database_path(), "SELECT failure_class FROM model_attempts") == "rate_limited_long");
  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("generalized protocol repair remains on the same frozen identity",
          "[daemon][console][chat][model][routing][repair][SCN-1949]") {
  daemon_workspace                                workspace;
  fake_model_server                               provider("chat_protocol_repair.json");
  const auto                                      port = reserve_ephemeral_port();
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon_test({.database_path_            = workspace.database_path(),
                               .mode_                     = centurion::daemon::run_mode::continuous,
                               .max_activity_concurrency_ = 1U,
                               .activity_poll_interval_   = std::chrono::milliseconds(1),
                               .shutdown_token_           = token,
                               .transport_      = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
                               .model_base_url_ = std::string(provider.base_url()),
                               .model_api_key_  = "test-key"});
  });
  const auto                                      session = create_console_over_tcp(port, "019c0000-0000-7000-8000-000000001201");
  const auto project_root                                 = workspace.database_path().parent_path() / "protocol-repair-project";
  std::filesystem::create_directories(project_root);
  const auto principal =
      database_text(workspace.database_path(), "SELECT owner_principal FROM console_sessions ORDER BY created_at LIMIT 1");
  REQUIRE(principal.has_value());
  {
    auto                                   database = open_database(workspace.database_path());
    centurion::store::workspace_repository workspaces(database);
    auto registered = workspaces.register_root({.id_                    = "019c0000-0000-7000-8000-000000001203",
                                                .grant_id_              = "019c0000-0000-7000-8000-000000001204",
                                                .workspace_key_         = "host-native:protocol-repair-project",
                                                .display_name_          = "Protocol repair project",
                                                .canonical_host_path_   = project_root.string(),
                                                .canonical_daemon_path_ = project_root.string(),
                                                .mount_mode_            = centurion::store::workspace_mount_mode::read_only,
                                                .registration_mode_ = centurion::store::workspace_registration_mode::host_native,
                                                .owner_principal_   = *principal,
                                                .created_at_        = daemon_time(1)});
    REQUIRE(registered.has_value());
    REQUIRE(workspaces.select(*principal, session, registered->workspace_.id_, registered->workspace_.revision_, daemon_time(2))
                .has_value());
  }
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-000000001202", session, "repair in place"));
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", "completed");
  CHECK(database_text(workspace.database_path(), "SELECT group_concat(provider || '/' || model || ':' || routing_reason, ',') "
                                                 "FROM (SELECT * FROM model_attempts ORDER BY ordinal)") ==
        "openai/gpt-5.4-mini:initial,openai/gpt-5.4-mini:repair");
  CHECK(table_row_count(workspace.database_path(), "agent_turn_checkpoints") == 1);
  CHECK(provider.chat_request_count() == 2U);
  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("same-route retry and Auto fallback share the frozen global attempt budget",
          "[daemon][console][chat][model][routing][fallback][budget][SCN-1950]") {
  daemon_workspace                                workspace;
  fake_model_server                               provider("chat_retry_fallback_budget.json");
  const auto                                      port = reserve_ephemeral_port();
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon_test({.database_path_            = workspace.database_path(),
                               .mode_                     = centurion::daemon::run_mode::continuous,
                               .max_activity_concurrency_ = 1U,
                               .activity_poll_interval_   = std::chrono::milliseconds(1),
                               .shutdown_token_           = token,
                               .transport_      = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
                               .model_base_url_ = std::string(provider.base_url()),
                               .model_api_key_  = "test-key"});
  });
  const auto                                      session = create_console_over_tcp(port, "019c0000-0000-7000-8000-000000001211");
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-000000001212", session, "spend globally"));
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", "completed");
  CHECK(provider.chat_request_count() == 3U);
  CHECK(database_text(workspace.database_path(), "SELECT group_concat(model || ':' || routing_reason, ',') "
                                                 "FROM (SELECT * FROM model_attempts ORDER BY ordinal)") ==
        "gpt-5.4-mini:initial,gpt-5.4-mini:retry,gpt-5.4:failover");
  CHECK(database_text(workspace.database_path(),
                      "SELECT json_extract(remaining_budget_json, '$.maximum_attempts') || '|' || "
                      "json_extract(remaining_budget_json, '$.maximum_fallbacks') FROM agent_turn_checkpoints "
                      "WHERE kind = 'handoff'") == "1|0");
  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("interactive failure classification survives daemon restart before route selection",
          "[daemon][console][chat][model][routing][restart][recovery]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  struct recovery_case {
    std::string_view                     fixture_;
    centurion::daemon::model_child_fault fault_;
    bool                                 pre_effect_transport_{};
    std::string_view                     first_failure_;
    std::string_view                     expected_routes_;
  };
  constexpr std::array cases{
      recovery_case{"chat_rate_limit_short.json", centurion::daemon::model_child_fault::none, false, "rate_limited_short",
                    "openai/gpt-5.4-mini,openai/gpt-5.4-mini"},
      recovery_case{"chat_success.json", centurion::daemon::model_child_fault::none, false, "rate_limited_long",
                    "openai/gpt-5.4-mini,openai/gpt-5.4"},
      recovery_case{"chat_multi_success.json", centurion::daemon::model_child_fault::none, true,
                    "transport_unreachable_pre_effect", "openai/gpt-5.4-mini,openai/gpt-5.4"},
  };
  for (const auto& test : cases) {
    DYNAMIC_SECTION(test.fixture_) {
      daemon_workspace  workspace;
      fake_model_server provider(test.fixture_);
      const auto        port  = reserve_ephemeral_port();
      const auto        child = ::fork();
      REQUIRE(child >= 0);
      if (child == 0) {
        const auto result = run_daemon_test(daemon_test_configuration{
            .database_path_            = workspace.database_path(),
            .mode_                     = centurion::daemon::run_mode::continuous,
            .max_activity_concurrency_ = 1U,
            .activity_poll_interval_   = std::chrono::milliseconds(1),
            .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
            .model_base_url_           = std::string(provider.base_url()),
            .model_api_key_            = "test-key",
            .model_child_fault_        = test.fault_,
            .model_http_fetch_ = test.pre_effect_transport_ ? pre_effect_transport_once() : centurion::daemon::model_http_fetch{},
            .tool_turn_fault_hook_ =
                [](fault_point point) {
                  if (point == fault_point::after_provider_failure_commit)
                    std::_Exit(87);
                },
        });
        std::_Exit(result ? 0 : 2);
      }
      const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-000000000921");
      static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-000000000922", session, "recover route"));
      const auto status = wait_for_child_exit(child);
      REQUIRE(WIFEXITED(status));
      REQUIRE(WEXITSTATUS(status) == 87);
      CHECK(database_text(workspace.database_path(), "SELECT failure_class FROM model_attempts ORDER BY ordinal LIMIT 1") ==
            test.first_failure_);
      expire_activity_leases(workspace.database_path());
      std::optional<std::expected<void, std::string>> outcome;
      std::jthread                                    daemon([&](std::stop_token token) {
        outcome = run_daemon({.database_path_            = workspace.database_path(),
                              .mode_                     = centurion::daemon::run_mode::continuous,
                              .max_activity_concurrency_ = 1U,
                              .activity_poll_interval_   = std::chrono::milliseconds(1),
                              .shutdown_token_           = token,
                              .transport_      = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
                              .model_base_url_ = std::string(provider.base_url()),
                              .model_api_key_  = "test-key"});
      });
      wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", "completed");
      CHECK(database_text(workspace.database_path(),
                          "SELECT group_concat(provider || '/' || model) FROM model_attempts ORDER BY ordinal") ==
            test.expected_routes_);
      daemon.request_stop();
      daemon.join();
      REQUIRE(outcome.has_value());
      REQUIRE(outcome->has_value());
    }
  }
}

TEST_CASE("retry and failover pending boundaries survive restart without duplicate provider I/O",
          "[daemon][console][chat][model][routing][restart][recovery][SCN-1947][SCN-1948]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  struct recovery_case {
    std::string_view fixture_;
    std::string_view first_failure_;
    std::string_view expected_routes_;
  };
  constexpr std::array cases{
      recovery_case{"chat_rate_limit_short.json", "rate_limited_short", "openai/gpt-5.4-mini:initial,openai/gpt-5.4-mini:retry"},
      recovery_case{"chat_success.json", "rate_limited_long", "openai/gpt-5.4-mini:initial,openai/gpt-5.4:failover"},
  };
  for (const auto& test : cases) {
    DYNAMIC_SECTION(test.first_failure_) {
      daemon_workspace  workspace;
      fake_model_server provider(test.fixture_);
      const auto        port  = reserve_ephemeral_port();
      const auto        child = ::fork();
      REQUIRE(child >= 0);
      if (child == 0) {
        const auto result = run_daemon_test({
            .database_path_            = workspace.database_path(),
            .mode_                     = centurion::daemon::run_mode::continuous,
            .max_activity_concurrency_ = 1U,
            .activity_poll_interval_   = std::chrono::milliseconds(1),
            .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
            .model_base_url_           = std::string(provider.base_url()),
            .model_api_key_            = "test-key",
            .tool_turn_fault_hook_ =
                [](fault_point point) {
                  if (point == fault_point::after_model_pending_commit)
                    std::_Exit(88);
                },
        });
        std::_Exit(result ? 0 : 2);
      }
      const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-000000001271");
      static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-000000001272", session, "recover pending"));
      const auto status = wait_for_child_exit(child);
      REQUIRE(WIFEXITED(status));
      REQUIRE(WEXITSTATUS(status) == 88);
      CHECK(provider.chat_request_count() == 1U);
      CHECK(table_row_count(workspace.database_path(), "model_attempts") == 1);
      CHECK(database_text(workspace.database_path(), "SELECT status FROM agent_turns") == "model_pending");
      CHECK(database_text(workspace.database_path(), "SELECT failure_class FROM model_attempts") == test.first_failure_);

      expire_activity_leases(workspace.database_path());
      std::optional<std::expected<void, std::string>> outcome;
      std::jthread                                    daemon([&](std::stop_token token) {
        outcome = run_daemon_test({.database_path_            = workspace.database_path(),
                                   .mode_                     = centurion::daemon::run_mode::continuous,
                                   .max_activity_concurrency_ = 1U,
                                   .activity_poll_interval_   = std::chrono::milliseconds(1),
                                   .shutdown_token_           = token,
                                   .transport_      = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
                                   .model_base_url_ = std::string(provider.base_url()),
                                   .model_api_key_  = "test-key"});
      });
      wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", "completed");
      CHECK(provider.chat_request_count() == 2U);
      CHECK(table_row_count(workspace.database_path(), "model_attempts") == 2);
      CHECK(database_text(workspace.database_path(),
                          "SELECT group_concat(provider || '/' || model || ':' || routing_reason, ',') "
                          "FROM (SELECT * FROM model_attempts ORDER BY ordinal)") == test.expected_routes_);
      daemon.request_stop();
      daemon.join();
      REQUIRE(outcome.has_value());
      REQUIRE(outcome->has_value());
    }
  }
}

TEST_CASE("interactive v2 rejects every mutated frozen routing authority before attempts after restart",
          "[daemon][console][chat][model][routing][authority][mutation][restart]") {
  struct mutation_case {
    std::string_view                        name_;
    std::function<std::string(std::string)> mutate_;
  };
  const std::array cases{
      mutation_case{"snapshot_id",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "snapshot_id", "019c0000-0000-7000-8000-00000000aff1");
                    }},
      mutation_case{"turn_id",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "turn_id", "019c0000-0000-7000-8000-00000000aff2");
                    }},
      mutation_case{"route_generation_id",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "route_generation_id",
                                                       "019c0000-0000-7000-8000-00000000aff3");
                    }},
      mutation_case{"routing_policy_version",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "routing_policy_version", "mutated-policy-v1");
                    }},
      mutation_case{"candidate_set_digest",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "candidate_set_digest", std::string(64U, 'c'));
                    }},
      mutation_case{"registry_generation",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "registry_generation", "mutated-registry");
                    }},
      mutation_case{"qualification_version",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "qualification_version", "mutated-qualification");
                    }},
      mutation_case{"qualification_set_digest",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "qualification_set_digest", std::string(64U, 'd'));
                    }},
      mutation_case{"qualified_generation_id",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "qualified_generation_id",
                                                       "019c0000-0000-7000-8000-00000000aff4");
                    }},
      mutation_case{
          "qualified_route_ordinal",
          [](std::string value) { return replace_json_integer_field(std::move(value), "qualified_route_ordinal", "99"); }},
      mutation_case{"registry_entry_id",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "registry_entry_id",
                                                       "019c0000-0000-7000-8000-00000000aff5");
                    }},
      mutation_case{
          "provider",
          [](std::string value) { return replace_json_string_field(std::move(value), "provider", "mutated-provider"); }},
      mutation_case{"model",
                    [](std::string value) { return replace_json_string_field(std::move(value), "model", "mutated-model"); }},
      mutation_case{"endpoint_adapter",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "endpoint_adapter",
                                                       "anthropic-via-openai-chat-completions-v1");
                    }},
      mutation_case{
          "registry_entry_version",
          [](std::string value) { return replace_json_string_field(std::move(value), "registry_entry_version", "999"); }},
      mutation_case{"candidate_registry_generation",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "registry_generation", "mutated-candidate", 1U);
                    }},
      mutation_case{"discovery_snapshot_id",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "discovery_snapshot_id",
                                                       "019c0000-0000-7000-8000-00000000aff6");
                    }},
      mutation_case{"qualification_hash",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "qualification_hash", std::string(64U, 'e'));
                    }},
      mutation_case{"candidate_qualification_version",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "qualification_version", "mutated-candidate", 1U);
                    }},
      mutation_case{"candidate_qualification_set_digest",
                    [](std::string value) {
                      return replace_json_string_field(std::move(value), "qualification_set_digest", std::string(64U, 'f'), 1U);
                    }},
  };
  for (const auto& test : cases) {
    DYNAMIC_SECTION(test.name_) {
      daemon_workspace  workspace;
      fake_model_server provider("chat_multi_success.json");
      REQUIRE(run_daemon({.database_path_  = workspace.database_path(),
                          .mode_           = centurion::daemon::run_mode::migrate_only,
                          .model_base_url_ = std::string(provider.base_url()),
                          .model_api_key_  = "test-key"})
                  .has_value());
      std::optional<std::expected<void, std::string>> initializer_outcome;
      std::jthread                                    initializer([&](std::stop_token token) {
        initializer_outcome = run_daemon({.database_path_            = workspace.database_path(),
                                          .mode_                     = centurion::daemon::run_mode::continuous,
                                          .max_activity_concurrency_ = 1U,
                                          .activity_poll_interval_   = std::chrono::milliseconds(1),
                                          .shutdown_token_           = token,
                                          .model_base_url_           = std::string(provider.base_url()),
                                          .model_api_key_            = "test-key"});
      });
      wait_for_database_text(workspace.database_path(),
                             "SELECT CAST(count(*) AS TEXT) FROM model_route_generations WHERE active = 1", "1");
      initializer.request_stop();
      initializer.join();
      REQUIRE(initializer_outcome.has_value());
      REQUIRE(initializer_outcome->has_value());
      admit_mutated_v2_turn(workspace.database_path(), test.mutate_);

      std::optional<std::expected<void, std::string>> outcome;
      std::jthread                                    daemon([&](std::stop_token token) {
        outcome = run_daemon({.database_path_            = workspace.database_path(),
                              .mode_                     = centurion::daemon::run_mode::continuous,
                              .max_activity_concurrency_ = 1U,
                              .activity_poll_interval_   = std::chrono::milliseconds(1),
                              .shutdown_token_           = token,
                              .model_base_url_           = std::string(provider.base_url()),
                              .model_api_key_            = "test-key"});
      });
      wait_for_database_text(workspace.database_path(),
                             "SELECT status FROM workflow_runs WHERE id = '019c0000-0000-7000-8000-00000000a103'", "failed");
      CHECK(table_row_count(workspace.database_path(), "model_attempts") == 0);
      const auto error_class =
          database_text(workspace.database_path(),
                        "SELECT json_extract(error_json, '$.code') FROM activities WHERE activity_type = 'agent.run' LIMIT 1");
      CHECK((error_class == "invalid_agent_input" || error_class == "turn_routing_snapshot_mismatch"));
      daemon.request_stop();
      daemon.join();
      REQUIRE(outcome.has_value());
      REQUIRE(outcome->has_value());
      CHECK(provider.chat_request_count() == 0U);
    }
  }
}

TEST_CASE("degraded real-daemon restart consumes an exact checkpoint and replays committed submission admission",
          "[daemon][console][chat][model][checkpoint][degraded][restart][recovery][SCN-1939]") {
  daemon_workspace  workspace;
  fake_model_server provider("chat_success.json");
  const auto        port            = reserve_ephemeral_port();
  const auto        restarted_child = ::fork();
  REQUIRE(restarted_child >= 0);
  if (restarted_child == 0) {
    const auto result = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::string(provider.base_url()),
        .model_api_key_            = "test-key",
    });
    std::_Exit(result ? 0 : 2);
  }

  const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-00000000e001");
  const auto first   = submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e002", session, "retry safely");
  REQUIRE(first.result().input_entry().has_turn());
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns ORDER BY created_at LIMIT 1", "completed");
  CHECK(table_row_count(workspace.database_path(), "console_entries") == 2);
  CHECK(table_row_count(workspace.database_path(), "model_attempts") == 2);
  CHECK(table_row_count(workspace.database_path(), "model_attempt_adapter_snapshots") == 2);
  CHECK(table_row_count(workspace.database_path(), "model_effects") == 4);
  CHECK(table_row_count(workspace.database_path(), "model_usage") == 2);
  CHECK(database_text(workspace.database_path(),
                      "SELECT group_concat(routing_reason, ',') FROM "
                      "(SELECT routing_reason FROM model_attempts ORDER BY ordinal)") == "initial,failover");
  CHECK(database_text(workspace.database_path(),
                      "SELECT group_concat(model, ',') FROM "
                      "(SELECT model FROM model_attempts ORDER BY ordinal)") == "gpt-5.4-mini,gpt-5.4");
  CHECK(database_text(workspace.database_path(), R"sql(
SELECT CAST(count(*) AS TEXT)
FROM model_attempts attempts
INNER JOIN model_registry_entries registry
  ON registry.provider = attempts.provider
  AND registry.model = attempts.model
  AND registry.entry_version = attempts.registry_entry_version
  AND registry.registry_generation = attempts.registry_generation
WHERE attempts.endpoint_adapter = 'openai-chat-completions-v1'
  AND attempts.discovery_snapshot_id IS NOT NULL
  AND length(attempts.qualification_hash) = 64
)sql") == "2");
  CHECK(database_text(workspace.database_path(), R"sql(
SELECT CAST(count(*) AS TEXT)
FROM model_attempt_adapter_snapshots snapshots
JOIN model_attempts attempts ON attempts.id = snapshots.attempt_id
JOIN agent_turn_checkpoints checkpoints ON checkpoints.id = attempts.input_checkpoint_id
JOIN console_turn_route_candidates candidates
  ON candidates.routing_snapshot_id = snapshots.routing_snapshot_id
 AND candidates.ordinal = snapshots.route_candidate_ordinal
WHERE snapshots.record_version = 2
  AND snapshots.provider = attempts.provider
  AND snapshots.model = attempts.model
  AND snapshots.adapter_profile = attempts.endpoint_adapter
  AND snapshots.adapter_version = '1'
  AND length(snapshots.adapter_sha256) = 64
  AND length(snapshots.capabilities_sha256) = 64
  AND length(snapshots.tool_presentation_sha256) = 64
  AND snapshots.response_schema_json = '{"type":"string"}'
  AND length(snapshots.response_schema_sha256) = 64
  AND snapshots.prompt_compiler_version = '1'
  AND snapshots.tokenizer_version = 'utf8-bytes-ceil-div-4-v1'
  AND json_extract(snapshots.capabilities_json, '$.streaming_chat') = 1
  AND json_extract(snapshots.capabilities_json, '$.structured_output') = 1
  AND json_extract(snapshots.capabilities_json, '$.tool_calls') = 1
  AND json_array_length(json_extract(snapshots.capabilities_json, '$.tool_capabilities')) = 0
  AND json_extract(snapshots.identity_rules_json, '$.rule_version') = 'exact-or-fixture-immutable-v1'
  AND json_extract(snapshots.identity_rules_json, '$.accepted_reported_models[0]') = snapshots.model
  AND snapshots.input_checkpoint_sha256 = checkpoints.content_sha256
  AND candidates.provider = snapshots.provider
  AND candidates.model = snapshots.model
)sql") == "2");
  CHECK(table_row_count(workspace.database_path(), "model_registry_entries") == 8);
  CHECK(table_row_count(workspace.database_path(), "model_discovery_entries") == 2);
  CHECK(table_row_count(workspace.database_path(), "model_qualified_routes") == 2);
  CHECK(table_row_count(workspace.database_path(), "agent_tool_snapshots") == 1);
  CHECK(table_row_count(workspace.database_path(), "agent_tool_snapshot_entries") == 0);
  CHECK(table_row_count(workspace.database_path(), "agent_turns") == 1);
  CHECK(table_row_count(workspace.database_path(), "agent_turn_checkpoints") == 2);
  wait_for_database_text(workspace.database_path(), "SELECT status || '|' || generation FROM agent_turns LIMIT 1",
                         "response_complete|7");
  CHECK(database_text(workspace.database_path(), R"sql(
SELECT CAST(turns.accepted_response_ref = 'activity-result:' || activities.id AS TEXT) || '|' ||
       length(turns.accepted_response_sha256)
FROM agent_turns turns
JOIN activities ON activities.id = turns.activity_id
)sql") == "1|64");
  CHECK(database_text(workspace.database_path(),
                      "SELECT json_extract(checkpoint_json, '$.record_version') || '|' || "
                      "json_extract(checkpoint_json, '$.routing.mode') FROM agent_turn_checkpoints WHERE ordinal = 1") ==
        "2|automatic");
  CHECK(database_text(workspace.database_path(), "SELECT json_extract(checkpoint_json, '$.tool.snapshot_id') = "
                                                 "(SELECT id FROM agent_tool_snapshots) FROM agent_turn_checkpoints "
                                                 "WHERE ordinal = 1") == "1");
  CHECK(database_text(workspace.database_path(), R"sql(
SELECT CAST(count(*) AS TEXT)
FROM agent_sessions sessions
INNER JOIN agent_tool_snapshots snapshots ON snapshots.session_id = sessions.id
WHERE snapshots.workspace_id IS NULL AND snapshots.workspace_grant_id IS NULL
)sql") == "1");
  CHECK(database_text(workspace.database_path(),
                      "SELECT json_extract(result_json, '$.model_effect.content.text') FROM activities "
                      "WHERE activity_type = 'agent.run'") == "durable hello");
  CHECK(database_text(workspace.database_path(),
                      "SELECT json_extract(result_json, '$.model_effect.content_sha256') FROM activities "
                      "WHERE activity_type = 'agent.run'") == "46534808d830ef3abe10247b97b1614418f9b025900d4c3aa348ae5279135d10");
  CHECK(database_text(workspace.database_path(), R"sql(
SELECT CAST(count(*) AS TEXT)
FROM activities agent
JOIN agent_sessions session ON session.activity_id = agent.id
JOIN model_attempts attempt
  ON attempt.session_id = session.id
 AND attempt.id = json_extract(agent.result_json, '$.model_effect.attempt_id')
JOIN model_effects effect
  ON effect.attempt_id = attempt.id
 AND effect.id = json_extract(agent.result_json, '$.model_effect.record_id')
WHERE agent.activity_type = 'agent.run'
  AND attempt.ordinal = 2
  AND attempt.routing_reason = 'failover'
  AND attempt.status = 'completed'
  AND effect.kind = 'response_complete'
  AND effect.provider_request_id = 'provider-request-2'
  AND effect.content_sha256 = json_extract(agent.result_json, '$.model_effect.content_sha256')
  AND json_extract(agent.result_json, '$.agent_session_id') = session.id
  AND json_extract(agent.result_json, '$.agent_activity_id') = agent.id
  AND json_extract(agent.result_json, '$.model_effect.status') = 'response_complete'
  AND json_extract(agent.result_json, '$.model_effect.final') = 1
)sql") == "1");
  CHECK(database_text(workspace.database_path(), "SELECT content_json FROM console_entries WHERE kind = 'assistant_output'") ==
        R"json({"text":"durable hello"})json");
  CHECK(database_text(workspace.database_path(), R"sql(
SELECT CAST(count(*) AS TEXT)
FROM activities response
JOIN activities agent ON response.input_json = agent.result_json
WHERE response.activity_type = 'console.response.commit'
  AND agent.activity_type = 'agent.run'
)sql") == "1");

  const auto snapshots_before   = table_row_count(workspace.database_path(), "model_discovery_snapshots");
  const auto generations_before = table_row_count(workspace.database_path(), "model_route_generations");
  const auto routes_before      = table_row_count(workspace.database_path(), "model_qualified_routes");
  const auto attempts_before    = database_text(workspace.database_path(), R"sql(
SELECT group_concat(provider || '|' || model || '|' || endpoint_adapter || '|' ||
                    registry_entry_version || '|' || registry_generation || '|' ||
                    discovery_snapshot_id || '|' || qualification_hash, ',')
FROM (SELECT * FROM model_attempts ORDER BY ordinal)
)sql");
  CHECK(database_text(workspace.database_path(), "SELECT CAST(count(*) AS TEXT) FROM model_route_generations WHERE active = 1") ==
        "1");

  REQUIRE(::kill(restarted_child, SIGKILL) == 0);
  REQUIRE(::waitpid(restarted_child, nullptr, 0) == restarted_child);
  rewind_completed_chat_to_agent_checkpoint(workspace.database_path());
  REQUIRE(database_text(workspace.database_path(), "SELECT status FROM activities WHERE activity_type = 'agent.run'") ==
          "running");
  REQUIRE(database_text(workspace.database_path(),
                        "SELECT json_extract(result_json, '$.model_effect.content.text') FROM activities "
                        "WHERE activity_type = 'agent.run'") == "durable hello");

  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
    });
  });
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns ORDER BY created_at LIMIT 1", "completed");
  CHECK(table_row_count(workspace.database_path(), "model_discovery_snapshots") == snapshots_before + 1);
  CHECK(database_text(workspace.database_path(),
                      "SELECT source || '|' || status || '|' || failure_class FROM model_discovery_snapshots "
                      "ORDER BY completed_at DESC, rowid DESC LIMIT 1") == "startup|failed|transport_unconfigured");
  CHECK(database_text(workspace.database_path(), "SELECT CAST(count(*) AS TEXT) FROM model_route_generations WHERE active = 1") ==
        "0");
  CHECK(table_row_count(workspace.database_path(), "model_route_generations") == generations_before);
  CHECK(table_row_count(workspace.database_path(), "model_qualified_routes") == routes_before);
  CHECK(database_text(workspace.database_path(), R"sql(
SELECT group_concat(provider || '|' || model || '|' || endpoint_adapter || '|' ||
                    registry_entry_version || '|' || registry_generation || '|' ||
                    discovery_snapshot_id || '|' || qualification_hash, ',')
FROM (SELECT * FROM model_attempts ORDER BY ordinal)
)sql") == attempts_before);
  CHECK(table_row_count(workspace.database_path(), "model_attempts") == 2);
  CHECK(table_row_count(workspace.database_path(), "model_effects") == 4);
  CHECK(table_row_count(workspace.database_path(), "model_usage") == 2);
  CHECK(table_row_count(workspace.database_path(), "console_entries") == 2);
  CHECK(table_row_count(workspace.database_path(), "console_turns") == 1);

  const auto replayed = submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e002", session, "retry safely");
  REQUIRE(replayed.result().has_input_entry());
  REQUIRE(replayed.result().input_entry().has_turn());
  CHECK(replayed.result().input_entry().id() == first.result().input_entry().id());
  CHECK(replayed.result().input_entry().turn().id() == first.result().input_entry().turn().id());
  CHECK(replayed.result().input_entry().turn().run_id() == first.result().input_entry().turn().run_id());
  CHECK(replayed.result().input_entry().run_links_size() == first.result().input_entry().run_links_size());
  CHECK(replayed.result().input_entry().run_links(0).run_id() == first.result().input_entry().run_links(0).run_id());
  CHECK(table_row_count(workspace.database_path(), "rpc_requests") == 2);
  CHECK(table_row_count(workspace.database_path(), "console_entries") == 2);
  CHECK(table_row_count(workspace.database_path(), "console_turns") == 1);
  CHECK(table_row_count(workspace.database_path(), "workflow_runs") == 1);

  const auto conflict = submit_chat_error_over_tcp(port, "019c0000-0000-7000-8000-00000000e002", session, "changed retry");
  CHECK(conflict.code() == ::centurion::v1::ERROR_CODE_CONFLICT);
  const auto unavailable =
      submit_chat_error_over_tcp(port, "019c0000-0000-7000-8000-00000000e003", session, "fresh degraded turn");
  CHECK(unavailable.code() == ::centurion::v1::ERROR_CODE_UNAVAILABLE);
  CHECK(table_row_count(workspace.database_path(), "rpc_requests") == 2);
  CHECK(table_row_count(workspace.database_path(), "console_entries") == 2);
  CHECK(table_row_count(workspace.database_path(), "console_turns") == 1);
  CHECK(table_row_count(workspace.database_path(), "workflow_runs") == 1);
  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("generalized adapter corruption fails closed before provider dispatch",
          "[daemon][console][chat][model][adapter-snapshot][corruption][dispatch]") {
  daemon_workspace  workspace;
  fake_model_server provider("chat_success.json");
  const auto        port = reserve_ephemeral_port();
  REQUIRE(run_daemon_test({.database_path_ = workspace.database_path(), .mode_ = centurion::daemon::run_mode::migrate_only})
              .has_value());
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon_test({.database_path_            = workspace.database_path(),
                               .mode_                     = centurion::daemon::run_mode::continuous,
                               .max_activity_concurrency_ = 1U,
                               .activity_poll_interval_   = std::chrono::milliseconds(1),
                               .shutdown_token_           = token,
                               .transport_      = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
                               .model_base_url_ = std::string(provider.base_url()),
                               .model_api_key_  = "test-key"});
  });
  wait_for_database_text(workspace.database_path(), "SELECT CAST(count(*) AS TEXT) FROM model_route_generations WHERE active = 1",
                         "1");
  execute_database_sql(workspace.database_path(), R"sql(
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
CREATE TRIGGER corrupt_new_adapter_snapshot
AFTER INSERT ON model_attempt_adapter_snapshots
BEGIN
  UPDATE model_attempt_adapter_snapshots SET capabilities_json = '{"corrupted":true}' WHERE id = new.id;
END;
)sql");

  const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-00000000f301");
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000f302", session, "reject corrupt adapter"));
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns ORDER BY created_at LIMIT 1", "failed");

  CHECK(table_row_count(workspace.database_path(), "model_attempts") == 1);
  CHECK(table_row_count(workspace.database_path(), "model_attempt_adapter_snapshots") == 1);
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM model_effects WHERE kind = 'request_dispatched'") == "0");
  CHECK(database_text(workspace.database_path(), "SELECT status || '|' || failure_class FROM model_attempts LIMIT 1") ==
        "failed|adapter_snapshot_validation_failed");
  CHECK(provider.chat_request_count() == 0U);
  CHECK(database_text(workspace.database_path(), "SELECT capabilities_json FROM model_attempt_adapter_snapshots LIMIT 1") ==
        R"json({"corrupted":true})json");
  CHECK(database_text(workspace.database_path(), "SELECT status || '|' || generation FROM agent_turns LIMIT 1") == "failed|3");
  CHECK(database_text(workspace.database_path(), "SELECT status || '|' || terminal_code FROM agent_sessions LIMIT 1") ==
        "failed|adapter_snapshot_validation_failed");

  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("generalized turn records model streaming immediately after durable dispatch",
          "[daemon][console][chat][model][supervisor][dispatch][fault]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  daemon_workspace  workspace;
  fake_model_server provider("chat_success.json");
  const auto        port  = reserve_ephemeral_port();
  const auto        child = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    const auto result = run_daemon_test({
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1U,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::string(provider.base_url()),
        .model_api_key_            = "test-key",
        .tool_turn_fault_hook_ =
            [](fault_point observed) {
              if (observed == fault_point::after_model_dispatch_commit)
                std::_Exit(88);
            },
    });
    std::_Exit(result ? 0 : 2);
  }

  const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-00000000f311");
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000f312", session, "stop after dispatch"));
  const auto child_status = wait_for_child_exit(child);
  REQUIRE(WIFEXITED(child_status));
  REQUIRE(WEXITSTATUS(child_status) == 88);

  CHECK(provider.chat_request_count() == 0U);
  CHECK(database_text(workspace.database_path(), "SELECT status || '|' || generation FROM agent_turns LIMIT 1") ==
        "model_streaming|3");
  CHECK(database_text(workspace.database_path(), "SELECT status FROM model_attempts LIMIT 1") == "running");
  CHECK(database_text(workspace.database_path(), "SELECT group_concat(kind, ',') FROM model_effects ORDER BY ordinal") ==
        "request_dispatched");
  CHECK(database_text(workspace.database_path(), "SELECT status FROM agent_sessions LIMIT 1") == "running");
}

TEST_CASE("generalized model attempt commit windows recover without duplicate dispatch",
          "[daemon][console][chat][model][dispatch][restart][recovery][fault-matrix][SCN-1947]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  struct recovery_case {
    std::string_view name_;
    fault_point      point_;
    std::string_view crashed_turn_status_;
    std::int64_t     crashed_dispatch_facts_;
    std::string_view recovered_turn_status_;
    std::size_t      expected_provider_requests_;
    std::int64_t     expected_attempts_;
  };
  constexpr std::array cases{
      recovery_case{"after frozen attempt", fault_point::after_model_attempt_freeze, "model_pending", 0, "completed", 2U, 2},
      recovery_case{"after dispatch fact", fault_point::after_model_dispatch_fact_commit, "model_pending", 1, "failed", 0U, 1},
  };

  for (std::size_t index = 0; index < cases.size(); ++index) {
    const auto& test = cases[index];
    DYNAMIC_SECTION(test.name_) {
      daemon_workspace  workspace;
      fake_model_server provider("chat_success.json");
      const auto        port  = reserve_ephemeral_port();
      const auto        child = ::fork();
      REQUIRE(child >= 0);
      if (child == 0) {
        const auto result = run_daemon_test({
            .database_path_            = workspace.database_path(),
            .mode_                     = centurion::daemon::run_mode::continuous,
            .max_activity_concurrency_ = 1U,
            .activity_poll_interval_   = std::chrono::milliseconds(1),
            .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
            .model_base_url_           = std::string(provider.base_url()),
            .model_api_key_            = "test-key",
            .tool_turn_fault_hook_ =
                [point = test.point_](fault_point observed) {
                  if (observed == point)
                    std::_Exit(89);
                },
        });
        std::_Exit(result ? 0 : 2);
      }

      const auto session =
          create_console_over_tcp(port, std::format("019c0000-0000-7000-8000-0000000013{:02x}", static_cast<unsigned>(index)));
      static_cast<void>(
          submit_chat_over_tcp(port, std::format("019c0000-0000-7000-8000-0000000014{:02x}", static_cast<unsigned>(index)),
                               session, "recover model commit window"));
      const auto child_status = wait_for_child_exit(child);
      REQUIRE(WIFEXITED(child_status));
      REQUIRE(WEXITSTATUS(child_status) == 89);
      CHECK(database_text(workspace.database_path(), "SELECT status FROM agent_turns LIMIT 1") == test.crashed_turn_status_);
      CHECK(table_row_count(workspace.database_path(), "model_attempts") == 1);
      CHECK(table_row_count(workspace.database_path(), "model_attempt_adapter_snapshots") == 1);
      CHECK(database_text(workspace.database_path(),
                          "SELECT CAST(count(*) AS TEXT) FROM model_effects WHERE kind = 'request_dispatched'") ==
            std::to_string(test.crashed_dispatch_facts_));
      CHECK(provider.chat_request_count() == 0U);
      const auto frozen_attempt_id = database_text(workspace.database_path(), "SELECT id FROM model_attempts LIMIT 1");
      const auto frozen_snapshot_id =
          database_text(workspace.database_path(), "SELECT id FROM model_attempt_adapter_snapshots LIMIT 1");
      REQUIRE(frozen_attempt_id.has_value());
      REQUIRE(frozen_snapshot_id.has_value());

      expire_activity_leases(workspace.database_path());
      std::optional<std::expected<void, std::string>> outcome;
      std::jthread                                    daemon([&](std::stop_token token) {
        outcome = run_daemon_test({.database_path_            = workspace.database_path(),
                                   .mode_                     = centurion::daemon::run_mode::continuous,
                                   .max_activity_concurrency_ = 1U,
                                   .activity_poll_interval_   = std::chrono::milliseconds(1),
                                   .shutdown_token_           = token,
                                   .transport_      = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
                                   .model_base_url_ = std::string(provider.base_url()),
                                   .model_api_key_  = "test-key"});
      });
      wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", test.recovered_turn_status_);
      daemon.request_stop();
      daemon.join();
      REQUIRE(outcome.has_value());
      REQUIRE(outcome->has_value());

      CHECK(provider.chat_request_count() == test.expected_provider_requests_);
      CHECK(table_row_count(workspace.database_path(), "model_attempts") == test.expected_attempts_);
      CHECK(table_row_count(workspace.database_path(), "model_attempt_adapter_snapshots") == test.expected_attempts_);
      CHECK(database_text(workspace.database_path(),
                          std::format("SELECT CAST(count(*) AS TEXT) FROM model_attempts WHERE id='{}'", *frozen_attempt_id)) ==
            "1");
      CHECK(database_text(workspace.database_path(),
                          std::format("SELECT CAST(count(*) AS TEXT) FROM model_attempt_adapter_snapshots WHERE id='{}'",
                                      *frozen_snapshot_id)) == "1");
      CHECK(database_text(workspace.database_path(),
                          std::format("SELECT CAST(count(*) AS TEXT) FROM model_effects WHERE attempt_id='{}' AND kind="
                                      "'request_dispatched'",
                                      *frozen_attempt_id)) == "1");
      if (test.recovered_turn_status_ == "completed") {
        CHECK(database_text(workspace.database_path(),
                            std::format("SELECT status FROM model_attempts WHERE id='{}'", *frozen_attempt_id)) == "failed");
        CHECK(database_text(workspace.database_path(),
                            "SELECT CAST(count(*) AS TEXT) FROM model_effects WHERE kind = 'request_dispatched'") == "2");
      } else {
        CHECK(database_text(workspace.database_path(), "SELECT status FROM model_attempts LIMIT 1") == "ambiguous");
        CHECK(database_text(workspace.database_path(), "SELECT failure_class FROM model_effects ORDER BY ordinal DESC LIMIT 1") ==
              "daemon_restart_after_dispatch");
      }
    }
  }
}

TEST_CASE("agent duration boundary fences provider responses before durable commit",
          "[daemon][console][chat][model][budget][duration][boundary]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  struct boundary_case {
    std::string_view name_;
    std::int64_t     response_time_ms_;
    std::string_view expected_turn_status_;
    std::string_view expected_session_status_;
    std::size_t      expected_provider_requests_;
    std::int64_t     expected_assistant_outputs_;
  };
  constexpr std::array cases{
      boundary_case{"before deadline", 1'000, "completed", "completed", 2U, 1},
      boundary_case{"at deadline", 120'000, "failed", "failed", 1U, 0},
      boundary_case{"after deadline", 120'001, "failed", "failed", 1U, 0},
  };

  for (std::size_t index = 0; index < cases.size(); ++index) {
    const auto& test = cases[index];
    DYNAMIC_SECTION(test.name_) {
      daemon_workspace                                workspace;
      fake_model_server                               provider("chat_success.json");
      std::atomic<std::int64_t>                       monotonic_milliseconds{};
      const auto                                      port = reserve_ephemeral_port();
      std::optional<std::expected<void, std::string>> outcome;
      std::jthread                                    daemon([&](std::stop_token token) {
        outcome = run_daemon_test(daemon_test_configuration{
            .database_path_            = workspace.database_path(),
            .mode_                     = centurion::daemon::run_mode::continuous,
            .max_activity_concurrency_ = 1,
            .activity_poll_interval_   = std::chrono::milliseconds(1),
            .shutdown_token_           = token,
            .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
            .model_base_url_           = std::string(provider.base_url()),
            .model_api_key_            = "test-key",
            .tool_turn_fault_hook_ =
                [&](fault_point observed) {
                  if (observed == fault_point::after_provider_response_received)
                    monotonic_milliseconds.store(test.response_time_ms_, std::memory_order_relaxed);
                },
            .agent_turn_clock_ =
                [&] {
                  return std::chrono::steady_clock::time_point(
                      std::chrono::milliseconds(monotonic_milliseconds.load(std::memory_order_relaxed)));
                },
        });
      });

      const auto session =
          create_console_over_tcp(port, std::format("019c0000-0000-7000-8000-000000000{:03x}", 0x900U + index * 2U));
      static_cast<void>(submit_chat_over_tcp(port, std::format("019c0000-0000-7000-8000-000000000{:03x}", 0x901U + index * 2U),
                                             session, "budget boundary"));
      wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", test.expected_turn_status_);
      CHECK(database_text(workspace.database_path(), "SELECT status FROM agent_sessions LIMIT 1") ==
            test.expected_session_status_);
      CHECK(provider.chat_request_count() == test.expected_provider_requests_);
      CHECK(table_row_count(workspace.database_path(), "tool_calls") == 0);
      CHECK(table_row_count(workspace.database_path(), "tool_call_attempts") == 0);
      CHECK(database_text(workspace.database_path(),
                          "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'assistant_output'") ==
            std::to_string(test.expected_assistant_outputs_));
      if (test.expected_turn_status_ == "failed") {
        CHECK(database_text(workspace.database_path(), "SELECT status FROM agent_turns LIMIT 1") == "deadline_exceeded");
        CHECK(database_text(workspace.database_path(), "SELECT terminal_code FROM agent_sessions LIMIT 1") ==
              "agent_duration_budget_exceeded");
        CHECK(database_text(workspace.database_path(), "SELECT failure_class FROM model_attempts LIMIT 1") ==
              "agent_duration_budget_exceeded");
      }

      daemon.request_stop();
      daemon.join();
      REQUIRE(outcome.has_value());
      REQUIRE(outcome->has_value());
    }
  }
}

TEST_CASE("bounded daemon model loop durably executes one workspace read and continues the same turn",
          "[daemon][console][chat][model][tool][workspace][integration][store-injection]") {
  daemon_workspace   workspace;
  auto               edge_database = migrated_database(workspace.database_path());
  std::atomic_size_t factory_opens{};
  const auto         stale_path      = workspace.database_path().parent_path() / "stale-agent-invocation.db";
  const auto         advertised_path = workspace.database_path().parent_path() / "unusable-agent-factory-path.db";
  fake_model_server  provider("chat_workspace_tool.json");
  const auto         project_root = workspace.database_path().parent_path() / "tool-project";
  std::filesystem::create_directories(project_root);
  {
    std::ofstream note(project_root / "note.txt");
    note << "durable workspace bytes";
  }
  const auto                                      port = reserve_ephemeral_port();
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = stale_path,
        .database_factory_         = injected_database_factory(advertised_path, workspace.database_path(), factory_opens),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::string(provider.base_url()),
        .model_api_key_            = "test-key",
    });
  });

  const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-00000000e401");
  const auto principal =
      database_text(workspace.database_path(), "SELECT owner_principal FROM console_sessions ORDER BY created_at LIMIT 1");
  REQUIRE(principal.has_value());
  {
    auto                                        database = open_database(workspace.database_path());
    centurion::store::workspace_repository      workspaces(database);
    centurion::store::model_registry_repository models(database);
    auto registered = workspaces.register_root({.id_                    = "019c0000-0000-7000-8000-00000000e410",
                                                .grant_id_              = "019c0000-0000-7000-8000-00000000e411",
                                                .workspace_key_         = "host-native:tool-project",
                                                .display_name_          = "Tool project",
                                                .canonical_host_path_   = project_root.string(),
                                                .canonical_daemon_path_ = project_root.string(),
                                                .mount_mode_            = centurion::store::workspace_mount_mode::read_only,
                                                .registration_mode_ = centurion::store::workspace_registration_mode::host_native,
                                                .owner_principal_   = *principal,
                                                .created_at_        = daemon_time(400)});
    INFO((registered.has_value() ? std::string_view{} : registered.error().message()));
    REQUIRE(registered.has_value());
    auto selected =
        workspaces.select(*principal, session, registered->workspace_.id_, registered->workspace_.revision_, daemon_time(401));
    INFO((selected.has_value() ? std::string_view{} : selected.error().message()));
    REQUIRE(selected.has_value());
  }

  const auto accepted = submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e402", session, "read the note");
  REQUIRE(accepted.result().input_entry().has_turn());
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns ORDER BY created_at LIMIT 1", "completed");
  CHECK(provider.chat_request_count() == 2U);
  CHECK(table_row_count(workspace.database_path(), "tool_calls") == 1);
  CHECK(table_row_count(workspace.database_path(), "tool_call_attempts") == 1);
  CHECK(database_text(workspace.database_path(), "SELECT status FROM tool_calls LIMIT 1") == "tool_succeeded");
  CHECK(database_text(workspace.database_path(), "SELECT json_extract(result_json, '$.content') FROM tool_calls LIMIT 1") ==
        "durable workspace bytes");
  CHECK(database_text(workspace.database_path(), "SELECT retention_status || '|' || audit_hold FROM tool_calls LIMIT 1") ==
        "retained|0");
  CHECK(database_text(workspace.database_path(),
                      "SELECT registration_mode || '|' || mount_mode || '|' || status FROM workspaces LIMIT 1") ==
        "host_native|read_only|active");
  CHECK(database_text(workspace.database_path(),
                      "SELECT definitions.name || '|' || calls.capability || '|' || calls.effect_class "
                      "FROM tool_calls AS calls JOIN tool_definitions AS definitions "
                      "ON definitions.id = calls.tool_definition_id LIMIT 1") ==
        "workspace.read_file.v1|filesystem.workspace.read|idempotent_read");
  CHECK(database_text(workspace.database_path(),
                      "SELECT definitions.name FROM agent_sessions AS sessions "
                      "JOIN workflow_runs AS runs ON runs.id = sessions.run_id "
                      "JOIN workflow_definitions AS definitions ON definitions.id = runs.definition_id LIMIT 1") ==
        "interactive.chat.turn");
  CHECK(database_text(workspace.database_path(),
                      "SELECT json_extract(result_json, '$.model_effect.content.text') FROM activities "
                      "WHERE activity_type = 'agent.run'") == "grounded answer");
  CHECK(database_text(workspace.database_path(), "SELECT status || '|' || generation FROM agent_turns LIMIT 1") ==
        "response_complete|9");
  CHECK(table_row_count(workspace.database_path(), "model_attempts") == 2);
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM model_attempts "
                      "WHERE turn_routing_snapshot_id IS NOT NULL AND turn_route_candidate_ordinal IS NOT NULL") == "2");
  CHECK(factory_opens.load(std::memory_order_relaxed) > 1U);
  CHECK(edge_database.is_open());
  CHECK_FALSE(std::filesystem::exists(stale_path));
  CHECK_FALSE(std::filesystem::exists(advertised_path));

  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("generalized turn supervises three model continuations and two terminal tool segments",
          "[daemon][console][chat][model][tool][workspace][supervisor][SCN-1944][SCN-1951]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  daemon_workspace  workspace;
  fake_model_server provider("chat_workspace_tool_twice.json");
  const auto        project_root = workspace.database_path().parent_path() / "turn-supervisor-project";
  std::filesystem::create_directories(project_root);
  {
    std::ofstream note(project_root / "note.txt");
    note << "two supervised reads";
  }
  const auto                                      port = reserve_ephemeral_port();
  std::atomic_size_t                              reads{};
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon_test(daemon_test_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::string(provider.base_url()),
        .model_api_key_            = "test-key",
        .tool_turn_fault_hook_ =
            [&](fault_point observed) {
              if (observed == fault_point::after_filesystem_result_received)
                reads.fetch_add(1U, std::memory_order_relaxed);
            },
    });
  });

  const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-000000000d00");
  const auto principal =
      database_text(workspace.database_path(), "SELECT owner_principal FROM console_sessions ORDER BY created_at LIMIT 1");
  REQUIRE(principal.has_value());
  {
    auto                                   database = open_database(workspace.database_path());
    centurion::store::workspace_repository workspaces(database);
    auto registered = workspaces.register_root({.id_                    = "019c0000-0000-7000-8000-000000000d01",
                                                .grant_id_              = "019c0000-0000-7000-8000-000000000d02",
                                                .workspace_key_         = "host-native:turn-supervisor-project",
                                                .display_name_          = "Turn supervisor project",
                                                .canonical_host_path_   = project_root.string(),
                                                .canonical_daemon_path_ = project_root.string(),
                                                .mount_mode_            = centurion::store::workspace_mount_mode::read_only,
                                                .registration_mode_ = centurion::store::workspace_registration_mode::host_native,
                                                .owner_principal_   = *principal,
                                                .created_at_        = daemon_time(1'000)});
    REQUIRE(registered.has_value());
    REQUIRE(
        workspaces.select(*principal, session, registered->workspace_.id_, registered->workspace_.revision_, daemon_time(1'001))
            .has_value());
  }
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-000000000d03", session, "read twice"));
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", "completed");

  CHECK(provider.chat_request_count() == 3U);
  CHECK(reads.load(std::memory_order_relaxed) == 3U);
  CHECK(table_row_count(workspace.database_path(), "model_attempts") == 3);
  CHECK(table_row_count(workspace.database_path(), "tool_calls") == 3);
  CHECK(table_row_count(workspace.database_path(), "tool_call_attempts") == 3);
  CHECK(database_text(workspace.database_path(),
                      "SELECT group_concat(status, ',') FROM (SELECT status FROM tool_calls ORDER BY started_at, id)") ==
        "tool_succeeded,tool_succeeded,tool_succeeded");
  CHECK(database_text(workspace.database_path(),
                      "SELECT group_concat(record_version || ':' || batch_ordinal || ':' || batch_position, ',') "
                      "FROM (SELECT * FROM tool_calls ORDER BY batch_ordinal, batch_position)") == "2:1:1,2:1:2,2:2:1");
  CHECK(database_text(workspace.database_path(), "SELECT status || '|' || generation FROM agent_turns LIMIT 1") ==
        "response_complete|14");
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'assistant_output'") == "1");

  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());

  auto                                    database = open_database(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  centurion::store::tool_call_repository  tools(database);
  centurion::store::workflow_repository   runs(database);
  centurion::service::agent_service       inspection(turns, tools, runs);
  ::centurion::v1::GetAgentTurnRequest    request;
  request.set_console_session_id(session);
  const auto turn_id = database_text(workspace.database_path(), "SELECT id FROM agent_turns LIMIT 1");
  REQUIRE(turn_id.has_value());
  request.set_turn_id(*turn_id);
  auto inspected = inspection.get(request, *principal);
  INFO((inspected ? std::string_view{} : inspected.error().message()));
  REQUIRE(inspected.has_value());
  CHECK(inspected->snapshot().turn().status() == ::centurion::v1::AGENT_TURN_STATUS_RESPONSE_COMPLETE);
  CHECK(inspected->snapshot().checkpoints_size() == 3);
  CHECK(inspected->snapshot().attempts_size() == 3);
  REQUIRE(inspected->snapshot().attempts(0).usage_size() == 1);
  CHECK(inspected->snapshot().attempts(0).usage(0).input_tokens() == 8U);
  CHECK(inspected->snapshot().attempts(0).usage(0).output_tokens() == 3U);
  CHECK(inspected->snapshot().attempts(1).usage(0).input_tokens() == 16U);
  CHECK(inspected->snapshot().attempts(2).usage(0).input_tokens() == 24U);
  CHECK(inspected->snapshot().aggregate_usage().input_tokens() == 48U);
  CHECK(inspected->snapshot().aggregate_usage().output_tokens() == 10U);
  CHECK(inspected->snapshot().tool_calls_size() == 3);
  CHECK(inspected->snapshot().fallbacks_size() == 0);
  CHECK(inspected->snapshot().tool_calls(0).batch_ordinal() == 1U);
  CHECK(inspected->snapshot().tool_calls(0).batch_position() == 1U);
  CHECK(inspected->snapshot().tool_calls(1).batch_position() == 2U);
  CHECK(inspected->snapshot().tool_calls(2).batch_ordinal() == 2U);
  CHECK(inspected->snapshot().tool_calls(2).batch_position() == 1U);
  std::string encoded;
  REQUIRE(inspected->SerializeToString(&encoded));
  CHECK(encoded.find("two supervised reads") == std::string::npos);

  auto tools_only = request;
  tools_only.mutable_view()->add_paths("tool_calls");
  auto selected = inspection.get(tools_only, *principal);
  REQUIRE(selected.has_value());
  CHECK_FALSE(selected->snapshot().has_turn());
  CHECK(selected->snapshot().checkpoints_size() == 0);
  CHECK(selected->snapshot().attempts_size() == 0);
  CHECK(selected->snapshot().tool_calls_size() == 3);
  CHECK(selected->snapshot().fallbacks_size() == 0);
  CHECK_FALSE(selected->snapshot().has_aggregate_usage());
  auto usage_only = request;
  usage_only.mutable_view()->add_paths("aggregate_usage");
  auto usage_selected = inspection.get(usage_only, *principal);
  REQUIRE(usage_selected.has_value());
  CHECK(usage_selected->snapshot().attempts_size() == 0);
  CHECK(usage_selected->snapshot().aggregate_usage().input_tokens() == 48U);
  CHECK(usage_selected->snapshot().aggregate_usage().output_tokens() == 10U);
  tools_only.mutable_view()->add_paths("raw_provider_bytes");
  auto unsupported_view = inspection.get(tools_only, *principal);
  REQUIRE_FALSE(unsupported_view.has_value());
  CHECK(unsupported_view.error().code() == centurion::service::error_code::invalid_argument);

  execute_database_sql(workspace.database_path(), R"sql(
DROP TRIGGER model_effects_require_next_ordinal;
WITH RECURSIVE ordinals(value) AS (
  SELECT 3
  UNION ALL
  SELECT value + 1 FROM ordinals WHERE value < 250
)
INSERT INTO model_effects (
  id, attempt_id, ordinal, kind, failure_class, created_at
)
SELECT
  printf('019cffff-ffff-7fff-8001-%012x', value),
  (SELECT id FROM model_attempts ORDER BY ordinal LIMIT 1),
  value,
  'request_failed',
  'synthetic_projection_bound',
  10000 + value
FROM ordinals;
WITH RECURSIVE ordinals(value) AS (
  SELECT 3
  UNION ALL
  SELECT value + 1 FROM ordinals WHERE value < 250
)
INSERT INTO model_usage (
  id, attempt_id, effect_id, input_tokens, output_tokens, cached_tokens, latency_ms, created_at
)
SELECT
  printf('019cffff-ffff-7fff-8002-%012x', value),
  (SELECT id FROM model_attempts ORDER BY ordinal LIMIT 1),
  printf('019cffff-ffff-7fff-8001-%012x', value),
  0,
  0,
  0,
  0,
  10000 + value
FROM ordinals;
)sql");
  CHECK(table_row_count(workspace.database_path(), "model_usage") == 251);
  auto attempts_only = request;
  attempts_only.mutable_view()->add_paths("attempts");
  auto attempts_at_bound = inspection.get(attempts_only, *principal);
  REQUIRE(attempts_at_bound.has_value());
  CHECK(attempts_at_bound->snapshot().attempts_size() == 3);
  auto combined_overflow = inspection.get(request, *principal);
  REQUIRE_FALSE(combined_overflow.has_value());
  CHECK(combined_overflow.error().code() == centurion::service::error_code::resource_exhausted);
  auto bounded_tools_only = request;
  bounded_tools_only.mutable_view()->add_paths("tool_calls");
  auto tools_with_unselected_usage = inspection.get(bounded_tools_only, *principal);
  REQUIRE(tools_with_unselected_usage.has_value());
  CHECK(tools_with_unselected_usage->snapshot().tool_calls_size() == 3);
  auto bounded_aggregate = inspection.get(usage_only, *principal);
  REQUIRE(bounded_aggregate.has_value());
  CHECK(bounded_aggregate->snapshot().aggregate_usage().input_tokens() == 48U);

  execute_database_sql(workspace.database_path(), R"sql(
WITH RECURSIVE ordinals(value) AS (
  SELECT 251
  UNION ALL
  SELECT value + 1 FROM ordinals WHERE value < 256
)
INSERT INTO model_effects (
  id, attempt_id, ordinal, kind, failure_class, created_at
)
SELECT
  printf('019cffff-ffff-7fff-8001-%012x', value),
  (SELECT id FROM model_attempts ORDER BY ordinal LIMIT 1),
  value,
  'request_failed',
  'synthetic_projection_bound',
  10000 + value
FROM ordinals;
WITH RECURSIVE ordinals(value) AS (
  SELECT 251
  UNION ALL
  SELECT value + 1 FROM ordinals WHERE value < 256
)
INSERT INTO model_usage (
  id, attempt_id, effect_id, input_tokens, output_tokens, cached_tokens, latency_ms, created_at
)
SELECT
  printf('019cffff-ffff-7fff-8002-%012x', value),
  (SELECT id FROM model_attempts ORDER BY ordinal LIMIT 1),
  printf('019cffff-ffff-7fff-8001-%012x', value),
  0,
  0,
  0,
  0,
  10000 + value
FROM ordinals;
)sql");
  CHECK(table_row_count(workspace.database_path(), "model_usage") == 257);
  auto attempts_overflow = inspection.get(attempts_only, *principal);
  REQUIRE_FALSE(attempts_overflow.has_value());
  CHECK(attempts_overflow.error().code() == centurion::service::error_code::resource_exhausted);
  auto tools_with_unselected_usage_overflow = inspection.get(bounded_tools_only, *principal);
  REQUIRE(tools_with_unselected_usage_overflow.has_value());
  CHECK(tools_with_unselected_usage_overflow->snapshot().tool_calls_size() == 3);
  auto aggregate_with_usage_overflow = inspection.get(usage_only, *principal);
  REQUIRE_FALSE(aggregate_with_usage_overflow.has_value());
  CHECK(aggregate_with_usage_overflow.error().code() == centurion::service::error_code::resource_exhausted);
  auto default_overflow = inspection.get(request, *principal);
  REQUIRE_FALSE(default_overflow.has_value());
  CHECK(default_overflow.error().code() == centurion::service::error_code::resource_exhausted);

  auto foreign = inspection.get(request, "centurion:test:foreign");
  REQUIRE_FALSE(foreign.has_value());
  CHECK(foreign.error().code() == centurion::service::error_code::not_found);
  request.set_console_session_id("019c0000-0000-7000-8000-00000000ffff");
  auto wrong_console = inspection.get(request, *principal);
  REQUIRE_FALSE(wrong_console.has_value());
  CHECK(wrong_console.error().code() == centurion::service::error_code::not_found);
}

TEST_CASE("generalized malformed or denied tool batches perform no workspace effect",
          "[daemon][console][chat][model][tool][workspace][batch][security][SCN-1945][SCN-1946]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  struct rejected_case {
    std::string_view fixture_;
    std::string_view terminal_code_;
  };
  constexpr std::array cases{
      rejected_case{"chat_workspace_tool_empty_batch.json", "mixed_terminal_output"},
      rejected_case{"chat_workspace_tool_unknown_batch.json", "unknown_tool"},
  };
  for (std::size_t index = 0; index < cases.size(); ++index) {
    DYNAMIC_SECTION(cases[index].terminal_code_) {
      daemon_workspace  workspace;
      fake_model_server provider(cases[index].fixture_);
      const auto        project_root = workspace.database_path().parent_path() / std::format("rejected-batch-{}", index);
      std::filesystem::create_directories(project_root);
      {
        std::ofstream note(project_root / "note.txt");
        note << "must not be read";
      }
      std::atomic_size_t                              reads{};
      std::optional<std::expected<void, std::string>> outcome;
      const auto                                      port = reserve_ephemeral_port();
      std::jthread                                    daemon([&](std::stop_token token) {
        outcome = run_daemon_test(daemon_test_configuration{
            .database_path_            = workspace.database_path(),
            .mode_                     = centurion::daemon::run_mode::continuous,
            .max_activity_concurrency_ = 1,
            .activity_poll_interval_   = std::chrono::milliseconds(1),
            .shutdown_token_           = token,
            .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
            .model_base_url_           = std::string(provider.base_url()),
            .model_api_key_            = "test-key",
            .tool_turn_fault_hook_ =
                [&](fault_point observed) {
                  if (observed == fault_point::after_filesystem_result_received)
                    reads.fetch_add(1U, std::memory_order_relaxed);
                },
        });
      });
      const auto                                      session =
          create_console_over_tcp(port, std::format("019c0000-0000-7000-8000-000000000e{:02x}", static_cast<unsigned>(index)));
      const auto principal =
          database_text(workspace.database_path(), "SELECT owner_principal FROM console_sessions ORDER BY created_at LIMIT 1");
      REQUIRE(principal.has_value());
      {
        auto                                   database = open_database(workspace.database_path());
        centurion::store::workspace_repository workspaces(database);
        auto                                   registered = workspaces.register_root({
            .id_                    = std::format("019c0000-0000-7000-8000-000000000f{:02x}", static_cast<unsigned>(index)),
            .grant_id_              = std::format("019c0000-0000-7000-8000-0000000010{:02x}", static_cast<unsigned>(index)),
            .workspace_key_         = std::format("host-native:rejected-batch-{}", index),
            .display_name_          = "Rejected batch project",
            .canonical_host_path_   = project_root.string(),
            .canonical_daemon_path_ = project_root.string(),
            .mount_mode_            = centurion::store::workspace_mount_mode::read_only,
            .registration_mode_     = centurion::store::workspace_registration_mode::host_native,
            .owner_principal_       = *principal,
            .created_at_            = daemon_time(1'100 + static_cast<std::int64_t>(index)),
        });
        REQUIRE(registered.has_value());
        REQUIRE(workspaces
                    .select(*principal, session, registered->workspace_.id_, registered->workspace_.revision_,
                            daemon_time(1'110 + static_cast<std::int64_t>(index)))
                    .has_value());
      }
      static_cast<void>(
          submit_chat_over_tcp(port, std::format("019c0000-0000-7000-8000-0000000011{:02x}", static_cast<unsigned>(index)),
                               session, "reject this batch"));
      wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", "failed");
      CHECK(provider.chat_request_count() == 1U);
      CHECK(reads.load(std::memory_order_relaxed) == 0U);
      CHECK(table_row_count(workspace.database_path(), "tool_calls") == 0);
      CHECK(table_row_count(workspace.database_path(), "tool_call_attempts") == 0);
      daemon.request_stop();
      daemon.join();
      REQUIRE(outcome.has_value());
      REQUIRE(outcome->has_value());
    }
  }
}

TEST_CASE("console-bound workflow agent shares workspace authority and freezes revocation on the next run",
          "[daemon][console][workflow][agent][tool][workspace][routing][integration]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  daemon_workspace  workspace;
  fake_model_server provider("workflow_agent_revocation.json");
  const auto        project_root = workspace.database_path().parent_path() / "workflow-agent-project";
  std::filesystem::create_directories(project_root);
  {
    std::ofstream note(project_root / "note.txt");
    note << "workflow workspace bytes";
  }
  const auto                                      port = reserve_ephemeral_port();
  std::atomic_size_t                              reads{};
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon_test(daemon_test_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::string(provider.base_url()),
        .model_api_key_            = "test-key",
        .tool_turn_fault_hook_ =
            [&](fault_point observed) {
              if (observed == fault_point::after_filesystem_result_received)
                reads.fetch_add(1U, std::memory_order_relaxed);
            },
    });
  });

  const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-00000000e501");
  const auto principal =
      database_text(workspace.database_path(), "SELECT owner_principal FROM console_sessions ORDER BY created_at LIMIT 1");
  REQUIRE(principal.has_value());
  {
    auto                                        database = open_database(workspace.database_path());
    centurion::store::workspace_repository      workspaces(database);
    centurion::store::model_registry_repository models(database);
    auto registered = workspaces.register_root({.id_                    = "019c0000-0000-7000-8000-00000000e510",
                                                .grant_id_              = "019c0000-0000-7000-8000-00000000e511",
                                                .workspace_key_         = "host-native:workflow-agent-project",
                                                .display_name_          = "Workflow agent project",
                                                .canonical_host_path_   = project_root.string(),
                                                .canonical_daemon_path_ = project_root.string(),
                                                .mount_mode_            = centurion::store::workspace_mount_mode::read_only,
                                                .registration_mode_ = centurion::store::workspace_registration_mode::host_native,
                                                .owner_principal_   = *principal,
                                                .created_at_        = daemon_time(500)});
    REQUIRE(registered.has_value());
    REQUIRE(workspaces.select(*principal, session, registered->workspace_.id_, registered->workspace_.revision_, daemon_time(501))
                .has_value());
    auto current = models.current_console_selection(*principal, session);
    REQUIRE(current.has_value());
    REQUIRE(models
                .select_console_model({.selection_id_       = "019c0000-0000-7000-8000-00000000e514",
                                       .console_session_id_ = session,
                                       .expected_revision_  = current->revision_,
                                       .mode_               = centurion::store::console_model_selection_mode::pinned,
                                       .provider_           = std::string{"openai"},
                                       .model_              = std::string{"gpt-5.4"},
                                       .created_at_         = daemon_time(501)},
                                      {.principal_      = *principal,
                                       .request_id_     = "019c0000-0000-7000-8000-00000000e512",
                                       .api_version_    = "centurion.v1",
                                       .service_        = "ConsoleService",
                                       .method_         = "SelectConsoleModel",
                                       .request_sha256_ = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"})
                .has_value());
  }

  const auto first_command =
      std::format("/workflow run {} '{{\"prompt\":\"read-note\"}}'", centurion::store::workflow_agent_run_definition_id);
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e502", session, first_command));
  wait_for_database_text(workspace.database_path(),
                         "SELECT CAST(count(*) AS TEXT) FROM workflow_runs AS runs JOIN workflow_definitions AS definitions "
                         "ON definitions.id = runs.definition_id WHERE definitions.name = 'builtin.workflow-agent' "
                         "AND runs.status = 'completed'",
                         "1");
  CHECK(provider.chat_request_count() == 2U);
  CHECK(reads.load(std::memory_order_relaxed) == 1U);
  CHECK(table_row_count(workspace.database_path(), "tool_calls") == 1);
  CHECK(database_text(workspace.database_path(), "SELECT json_extract(result_json, '$.content') FROM tool_calls") ==
        "workflow workspace bytes");
  CHECK(database_text(workspace.database_path(),
                      "SELECT snapshots.context_kind || '|' || snapshots.compiler_name || '|' || "
                      "snapshots.selected_entry_count || '|' || (snapshots.turn_id IS NULL) "
                      "FROM agent_context_snapshots AS snapshots") == "workflow_run|workflow-activity-input|0|1");
  CHECK(database_text(workspace.database_path(),
                      "SELECT sessions.maximum_model_attempts || '|' || sessions.maximum_model_tokens || '|' || "
                      "sessions.model_profile || '|' || activities.command_key FROM agent_sessions AS sessions JOIN activities "
                      "ON activities.id = sessions.activity_id") == "2|4096|workflow.agent.default|workflow.agent.run");
  CHECK(table_row_count(workspace.database_path(), "agent_turns") == 1);
  CHECK(table_row_count(workspace.database_path(), "agent_turn_checkpoints") == 2);
  CHECK(database_text(workspace.database_path(),
                      "SELECT (turns.console_turn_id IS NULL) || '|' || "
                      "json_extract(checkpoints.checkpoint_json, '$.routing.mode') FROM agent_turns AS turns "
                      "JOIN agent_turn_checkpoints AS checkpoints ON checkpoints.id = turns.initial_checkpoint_id") ==
        "1|workflow");
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM model_attempts "
                      "WHERE turn_routing_snapshot_id IS NOT NULL OR turn_route_candidate_ordinal IS NOT NULL") == "0");
  CHECK(table_row_count(workspace.database_path(), "model_attempt_adapter_snapshots") == 2);
  CHECK(database_text(workspace.database_path(),
                      "SELECT group_concat(DISTINCT routing_authority_kind || '|' || (routing_snapshot_id = turn_id)) "
                      "FROM model_attempt_adapter_snapshots") == "workflow_profile|1");
  CHECK(table_row_count(workspace.database_path(), "console_turns") == 0);
  CHECK(database_text(workspace.database_path(), "SELECT group_concat(DISTINCT provider || '/' || model) FROM model_attempts") ==
        "openai/gpt-5.4-mini");

  {
    auto                                        database = open_database(workspace.database_path());
    centurion::store::workspace_repository      workspaces(database);
    centurion::store::model_registry_repository models(database);
    auto                                        released = workspaces.release_selection(*principal, session, daemon_time(502));
    REQUIRE(released.has_value());
    REQUIRE(released->has_value());
    auto current = models.current_console_selection(*principal, session);
    REQUIRE(current.has_value());
    REQUIRE(models
                .select_console_model({.selection_id_       = "019c0000-0000-7000-8000-00000000e515",
                                       .console_session_id_ = session,
                                       .expected_revision_  = current->revision_,
                                       .mode_               = centurion::store::console_model_selection_mode::automatic,
                                       .provider_           = std::nullopt,
                                       .model_              = std::nullopt,
                                       .created_at_         = daemon_time(502)},
                                      {.principal_      = *principal,
                                       .request_id_     = "019c0000-0000-7000-8000-00000000e513",
                                       .api_version_    = "centurion.v1",
                                       .service_        = "ConsoleService",
                                       .method_         = "SelectConsoleModel",
                                       .request_sha256_ = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"})
                .has_value());
  }
  const auto second_command =
      std::format("/workflow run {} '{{\"prompt\":\"after-release\"}}'", centurion::store::workflow_agent_run_definition_id);
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e503", session, second_command));
  wait_for_database_text(workspace.database_path(),
                         "SELECT CAST(count(*) AS TEXT) FROM workflow_runs AS runs JOIN workflow_definitions AS definitions "
                         "ON definitions.id = runs.definition_id WHERE definitions.name = 'builtin.workflow-agent' "
                         "AND runs.status = 'completed'",
                         "2");
  CHECK(provider.chat_request_count() == 3U);
  CHECK(reads.load(std::memory_order_relaxed) == 1U);
  CHECK(table_row_count(workspace.database_path(), "tool_calls") == 1);
  CHECK(table_row_count(workspace.database_path(), "tool_call_attempts") == 1);
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM agent_tool_snapshots AS snapshots "
                      "LEFT JOIN agent_tool_snapshot_entries AS entries ON entries.snapshot_id = snapshots.id "
                      "WHERE snapshots.workspace_id IS NULL AND entries.snapshot_id IS NULL") == "1");
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM console_run_links WHERE relationship = 'workflow_command'") == "2");
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM activities WHERE activity_type = 'console.response.commit'") == "0");
  CHECK(database_text(workspace.database_path(), "SELECT group_concat(DISTINCT provider || '/' || model) FROM model_attempts") ==
        "openai/gpt-5.4-mini");
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM model_attempts WHERE turn_routing_snapshot_id IS NOT NULL OR "
                      "turn_route_candidate_ordinal IS NOT NULL") == "0");
  CHECK(table_row_count(workspace.database_path(), "model_attempt_adapter_snapshots") == 3);
  CHECK(table_row_count(workspace.database_path(), "agent_turn_checkpoints") == 3);
  CHECK(database_text(workspace.database_path(),
                      "SELECT group_concat(DISTINCT status || '|' || (accepted_response_ref IS NOT NULL)) FROM agent_turns") ==
        "response_complete|1");

  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("workflow profile ignores console pin and hands off across frozen providers within one budget",
          "[daemon][console][workflow][agent][routing][fallback][budget][SCN-1948][SCN-1950]") {
  daemon_workspace                                workspace;
  fake_model_server                               provider("workflow_agent_cross_provider.json");
  const auto                                      port = reserve_ephemeral_port();
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon_test({.database_path_            = workspace.database_path(),
                               .mode_                     = centurion::daemon::run_mode::continuous,
                               .max_activity_concurrency_ = 1,
                               .activity_poll_interval_   = std::chrono::milliseconds(1),
                               .shutdown_token_           = token,
                               .transport_      = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
                               .model_base_url_ = std::string(provider.base_url()),
                               .model_api_key_  = "test-key"});
  });

  const auto session   = create_console_over_tcp(port, "019c0000-0000-7000-8000-00000000e601");
  const auto principal = database_text(workspace.database_path(), "SELECT owner_principal FROM console_sessions LIMIT 1");
  REQUIRE(principal.has_value());
  {
    auto                                        database = open_database(workspace.database_path());
    centurion::store::model_registry_repository models(database);
    auto                                        current = models.current_console_selection(*principal, session);
    REQUIRE(current.has_value());
    REQUIRE(models
                .select_console_model({.selection_id_       = "019c0000-0000-7000-8000-00000000e604",
                                       .console_session_id_ = session,
                                       .expected_revision_  = current->revision_,
                                       .mode_               = centurion::store::console_model_selection_mode::pinned,
                                       .provider_           = std::string{"openai"},
                                       .model_              = std::string{"gpt-5.4-mini"},
                                       .created_at_         = daemon_time(700)},
                                      {.principal_      = *principal,
                                       .request_id_     = "019c0000-0000-7000-8000-00000000e602",
                                       .api_version_    = "centurion.v1",
                                       .service_        = "ConsoleService",
                                       .method_         = "SelectConsoleModel",
                                       .request_sha256_ = "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"})
                .has_value());
  }

  const auto command =
      std::format("/workflow run {} '{{\"prompt\":\"cross-provider\"}}'", centurion::store::workflow_agent_run_definition_id);
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e603", session, command));
  wait_for_database_text(workspace.database_path(),
                         "SELECT status FROM workflow_runs WHERE definition_id = '00000000-0000-7000-8000-0000000000c5'",
                         "completed");

  CHECK(provider.chat_request_count() == 2U);
  CHECK(database_text(workspace.database_path(),
                      "SELECT group_concat(route) FROM (SELECT provider || '/' || model AS route FROM model_attempts "
                      "ORDER BY ordinal)") == "openai/gpt-5.4-mini,anthropic/claude-opus-4-6");
  CHECK(database_text(workspace.database_path(), "SELECT failure_class FROM model_attempts ORDER BY ordinal LIMIT 1") ==
        "rate_limited_long");
  CHECK(database_text(workspace.database_path(),
                      "SELECT group_concat(kind) FROM (SELECT kind FROM agent_turn_checkpoints ORDER BY ordinal)") ==
        "input,handoff");
  CHECK(database_text(workspace.database_path(),
                      "SELECT kind || '|' || json_extract(remaining_budget_json, '$.maximum_attempts') || '|' || "
                      "json_extract(remaining_budget_json, '$.maximum_fallbacks') FROM agent_turn_checkpoints "
                      "ORDER BY ordinal DESC LIMIT 1") == "handoff|1|0");
  CHECK(database_text(workspace.database_path(),
                      "SELECT group_concat(authority) FROM (SELECT routing_authority_kind || '|' || "
                      "route_candidate_ordinal AS authority FROM model_attempt_adapter_snapshots ORDER BY created_at)") ==
        "workflow_profile|1,workflow_profile|2");
  CHECK(database_text(workspace.database_path(),
                      "SELECT status || '|' || (accepted_response_ref IS NOT NULL) FROM agent_turns") == "response_complete|1");
  CHECK(database_text(workspace.database_path(),
                      "SELECT json_extract(input_json, '$.model_profile') || '|' || "
                      "json_array_length(json_extract(input_json, '$.routing_snapshot')) FROM workflow_runs "
                      "WHERE definition_id = '00000000-0000-7000-8000-0000000000c5'") == "workflow.agent.default|2");

  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("workflow global attempt budget stops before an extra fallback dispatch",
          "[daemon][console][workflow][agent][routing][fallback][budget][SCN-1950]") {
  daemon_workspace                                workspace;
  fake_model_server                               provider("chat_retry_fallback_budget.json");
  const auto                                      port = reserve_ephemeral_port();
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon_test({.database_path_            = workspace.database_path(),
                               .mode_                     = centurion::daemon::run_mode::continuous,
                               .max_activity_concurrency_ = 1,
                               .activity_poll_interval_   = std::chrono::milliseconds(1),
                               .shutdown_token_           = token,
                               .transport_      = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
                               .model_base_url_ = std::string(provider.base_url()),
                               .model_api_key_  = "test-key"});
  });

  const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-00000000e701");
  const auto command =
      std::format("/workflow run {} '{{\"prompt\":\"exhaust-attempts\"}}'", centurion::store::workflow_agent_run_definition_id);
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e702", session, command));
  wait_for_database_text(workspace.database_path(),
                         "SELECT status FROM workflow_runs WHERE definition_id = '00000000-0000-7000-8000-0000000000c5'",
                         "failed");

  CHECK(provider.chat_request_count() == 2U);
  CHECK(table_row_count(workspace.database_path(), "model_attempts") == 2);
  CHECK(table_row_count(workspace.database_path(), "model_attempt_adapter_snapshots") == 2);
  CHECK(table_row_count(workspace.database_path(), "agent_turn_checkpoints") == 1);
  CHECK(database_text(workspace.database_path(), "SELECT status || '|' || failure_class FROM agent_turns") ==
        "failed|rate_limited_long");
  CHECK(database_text(workspace.database_path(), "SELECT json_extract(budget_json, '$.maximum_attempts') || '|' || "
                                                 "json_extract(budget_json, '$.maximum_fallbacks') FROM agent_turns") == "2|1");

  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("workflow admission freezes empty tools for each unavailable selected authority state",
          "[daemon][console][workflow][agent][tool][workspace][authority][integration]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  daemon_workspace  workspace;
  fake_model_server provider("workflow_agent_empty_authority.json");
  const auto        project_root = workspace.database_path().parent_path() / "workflow-agent-empty-authority";
  std::filesystem::create_directories(project_root);
  {
    std::ofstream note(project_root / "note.txt");
    note << "must never be read";
  }
  const auto                                      port = reserve_ephemeral_port();
  std::atomic_size_t                              reads{};
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon_test(daemon_test_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::string(provider.base_url()),
        .model_api_key_            = "test-key",
        .tool_turn_fault_hook_ =
            [&](fault_point observed) {
              if (observed == fault_point::after_filesystem_result_received)
                reads.fetch_add(1U, std::memory_order_relaxed);
            },
    });
  });

  struct authority_case {
    std::string_view name_;
    enum class mutation { release, revoke, expire, remove, drift } mutation_;
  };
  constexpr std::array cases{
      authority_case{"release", authority_case::mutation::release},
      authority_case{"revoke", authority_case::mutation::revoke},
      authority_case{"expiry", authority_case::mutation::expire},
      authority_case{"removal", authority_case::mutation::remove},
      authority_case{"revision-drift", authority_case::mutation::drift},
  };

  for (std::size_t index = 0; index < cases.size(); ++index) {
    const auto session   = create_console_over_tcp(port, std::format("019c0000-0000-7000-8000-00000000f3{:02x}", index));
    const auto principal = database_text(workspace.database_path(),
                                         std::format("SELECT owner_principal FROM console_sessions WHERE id = '{}'", session));
    REQUIRE(principal.has_value());
    const auto workspace_id = std::format("019c0000-0000-7000-8000-00000000f1{:02x}", index);
    const auto grant_id     = std::format("019c0000-0000-7000-8000-00000000f2{:02x}", index);
    {
      auto                                   database = open_database(workspace.database_path());
      centurion::store::workspace_repository workspaces(database);
      auto                                   registered =
          workspaces.register_root({.id_                    = workspace_id,
                                    .grant_id_              = grant_id,
                                    .workspace_key_         = std::format("empty-authority:{}", cases[index].name_),
                                    .display_name_          = std::format("Empty authority {}", cases[index].name_),
                                    .canonical_host_path_   = project_root.string(),
                                    .canonical_daemon_path_ = project_root.string(),
                                    .mount_mode_            = centurion::store::workspace_mount_mode::read_only,
                                    .registration_mode_     = centurion::store::workspace_registration_mode::host_native,
                                    .owner_principal_       = *principal,
                                    .created_at_            = daemon_time(600 + static_cast<std::int64_t>(index))});
      REQUIRE(registered.has_value());
      REQUIRE(workspaces
                  .select(*principal, session, workspace_id, registered->workspace_.revision_,
                          daemon_time(610 + static_cast<std::int64_t>(index)))
                  .has_value());
      switch (cases[index].mutation_) {
      case authority_case::mutation::release:
        REQUIRE(workspaces.release_selection(*principal, session, daemon_time(620)).value().has_value());
        break;
      case authority_case::mutation::revoke:
        execute_database_sql(workspace.database_path(),
                             std::format("UPDATE workspace_grants SET status = 'revoked', revision = revision + 1, "
                                         "revoked_at = 1 WHERE id = '{}'",
                                         grant_id));
        break;
      case authority_case::mutation::expire:
        execute_database_sql(
            workspace.database_path(),
            std::format("UPDATE workspace_grants SET status = 'revoked', revision = revision + 1, revoked_at = 1 "
                        "WHERE id = '{}'; UPDATE workspace_grants SET status = 'active', revision = revision + 1, "
                        "revoked_at = NULL, expires_at = 1780000001000 WHERE id = '{}'",
                        grant_id, grant_id));
        break;
      case authority_case::mutation::remove:
        REQUIRE(workspaces.release_selection(*principal, session, daemon_time(621)).value().has_value());
        REQUIRE(
            workspaces.transition(*principal, workspace_id, 1U, centurion::store::workspace_status::disabling, daemon_time(622))
                .has_value());
        REQUIRE(
            workspaces.transition(*principal, workspace_id, 2U, centurion::store::workspace_status::disabled, daemon_time(623))
                .has_value());
        break;
      case authority_case::mutation::drift:
        REQUIRE(
            workspaces.transition(*principal, workspace_id, 1U, centurion::store::workspace_status::unavailable, daemon_time(624))
                .has_value());
        break;
      }
    }

    const auto command = std::format("/workflow run {} '{{\"prompt\":\"{}\"}}'",
                                     centurion::store::workflow_agent_run_definition_id, cases[index].name_);
    static_cast<void>(
        submit_chat_over_tcp(port, std::format("019c0000-0000-7000-8000-00000000f4{:02x}", index), session, command));
    wait_for_database_text(workspace.database_path(),
                           "SELECT CAST(count(*) AS TEXT) FROM workflow_runs AS runs JOIN workflow_definitions AS definitions "
                           "ON definitions.id = runs.definition_id WHERE definitions.name = 'builtin.workflow-agent' "
                           "AND runs.status = 'completed'",
                           std::to_string(index + 1U));
    CHECK(table_row_count(workspace.database_path(), "tool_calls") == 0);
    CHECK(table_row_count(workspace.database_path(), "tool_call_attempts") == 0);
    CHECK(reads.load(std::memory_order_relaxed) == 0U);
  }

  CHECK(provider.chat_request_count() == cases.size());
  CHECK_FALSE(provider.request_ledger_contains("workspace.read_file.v1"));
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM agent_tool_snapshots AS snapshots "
                      "LEFT JOIN agent_tool_snapshot_entries AS entries ON entries.snapshot_id = snapshots.id "
                      "WHERE snapshots.workspace_id IS NULL AND entries.snapshot_id IS NULL") == std::to_string(cases.size()));

  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("sequential tool budget rejects the excess continuation without another call or read",
          "[daemon][console][chat][model][tool][workspace][budget][sequential][SCN-1950]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  daemon_workspace  workspace;
  fake_model_server provider("chat_workspace_tool_sequential_twice.json");
  const auto        project_root = workspace.database_path().parent_path() / "tool-budget-project";
  std::filesystem::create_directories(project_root);
  {
    std::ofstream note(project_root / "note.txt");
    note << "one budgeted read";
  }
  const auto                                      port = reserve_ephemeral_port();
  std::atomic_size_t                              reads{};
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto limits                               = centurion::store::workspace_read_tool_limits{};
    limits.maximum_sequential_calls_per_turn_ = 1;
    limits.maximum_continuations_per_turn_    = 1;
    outcome                                   = run_daemon_test(daemon_test_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::string(provider.base_url()),
        .model_api_key_            = "test-key",
        .tool_turn_fault_hook_ =
            [&](fault_point observed) {
              if (observed == fault_point::after_filesystem_result_received)
                reads.fetch_add(1U, std::memory_order_relaxed);
            },
        .workspace_read_tool_limits_ = limits,
    });
  });

  const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-000000000b00");
  const auto principal =
      database_text(workspace.database_path(), "SELECT owner_principal FROM console_sessions ORDER BY created_at LIMIT 1");
  REQUIRE(principal.has_value());
  {
    auto                                   database = open_database(workspace.database_path());
    centurion::store::workspace_repository workspaces(database);
    auto                                   registered = workspaces.register_root({
        .id_                    = "019c0000-0000-7000-8000-000000000b01",
        .grant_id_              = "019c0000-0000-7000-8000-000000000b02",
        .workspace_key_         = "host-native:tool-budget-project",
        .display_name_          = "Tool budget project",
        .canonical_host_path_   = project_root.string(),
        .canonical_daemon_path_ = project_root.string(),
        .mount_mode_            = centurion::store::workspace_mount_mode::read_only,
        .registration_mode_     = centurion::store::workspace_registration_mode::host_native,
        .owner_principal_       = *principal,
        .created_at_            = daemon_time(800),
    });
    REQUIRE(registered.has_value());
    REQUIRE(workspaces.select(*principal, session, registered->workspace_.id_, registered->workspace_.revision_, daemon_time(801))
                .has_value());
  }
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-000000000b03", session, "read twice"));
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", "failed");
  CHECK(provider.chat_request_count() == 2U);
  CHECK(reads.load(std::memory_order_relaxed) == 1U);
  CHECK(table_row_count(workspace.database_path(), "tool_calls") == 1);
  CHECK(table_row_count(workspace.database_path(), "tool_call_attempts") == 1);
  CHECK(database_text(workspace.database_path(), "SELECT status FROM tool_calls LIMIT 1") == "tool_succeeded");
  CHECK(table_row_count(workspace.database_path(), "model_attempts") == 2);
  CHECK(database_text(workspace.database_path(), "SELECT failure_class FROM model_attempts ORDER BY ordinal DESC LIMIT 1") ==
        "tool_budget_exceeded");
  CHECK(database_text(workspace.database_path(), "SELECT terminal_code FROM agent_sessions LIMIT 1") == "tool_budget_exceeded");
  CHECK(database_text(workspace.database_path(), "SELECT status || '|' || generation FROM agent_turns LIMIT 1") == "failed|9");

  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("agent duration boundary fences workspace read results before terminal commit",
          "[daemon][console][chat][model][tool][workspace][budget][duration][boundary]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  struct boundary_case {
    std::string_view name_;
    std::int64_t     result_time_ms_;
    std::string_view expected_turn_status_;
    std::string_view expected_call_status_;
    std::size_t      expected_provider_requests_;
  };
  constexpr std::array cases{
      boundary_case{"before deadline", 1'000, "completed", "tool_succeeded", 2U},
      boundary_case{"at deadline", 120'000, "failed", "tool_failed", 1U},
      boundary_case{"after deadline", 120'001, "failed", "tool_failed", 1U},
  };

  for (std::size_t index = 0; index < cases.size(); ++index) {
    const auto& test = cases[index];
    DYNAMIC_SECTION(test.name_) {
      daemon_workspace          workspace;
      fake_model_server         provider("chat_workspace_tool.json");
      std::atomic<std::int64_t> monotonic_milliseconds{};
      const auto                project_root = workspace.database_path().parent_path() / "read-boundary-project";
      std::filesystem::create_directories(project_root);
      {
        std::ofstream note(project_root / "note.txt");
        note << "boundary bytes";
      }
      const auto                                      port = reserve_ephemeral_port();
      std::optional<std::expected<void, std::string>> outcome;
      std::jthread                                    daemon([&](std::stop_token token) {
        outcome = run_daemon_test(daemon_test_configuration{
            .database_path_            = workspace.database_path(),
            .mode_                     = centurion::daemon::run_mode::continuous,
            .max_activity_concurrency_ = 1,
            .activity_poll_interval_   = std::chrono::milliseconds(1),
            .shutdown_token_           = token,
            .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
            .model_base_url_           = std::string(provider.base_url()),
            .model_api_key_            = "test-key",
            .tool_turn_fault_hook_ =
                [&](fault_point observed) {
                  if (observed == fault_point::after_filesystem_result_received)
                    monotonic_milliseconds.store(test.result_time_ms_, std::memory_order_relaxed);
                },
            .agent_turn_clock_ =
                [&] {
                  return std::chrono::steady_clock::time_point(
                      std::chrono::milliseconds(monotonic_milliseconds.load(std::memory_order_relaxed)));
                },
        });
      });

      const auto session =
          create_console_over_tcp(port, std::format("019c0000-0000-7000-8000-000000000{:03x}", 0xc00U + index * 4U));
      const auto principal =
          database_text(workspace.database_path(), "SELECT owner_principal FROM console_sessions ORDER BY created_at LIMIT 1");
      REQUIRE(principal.has_value());
      {
        auto                                   database = open_database(workspace.database_path());
        centurion::store::workspace_repository workspaces(database);
        auto                                   registered = workspaces.register_root({
            .id_                    = std::format("019c0000-0000-7000-8000-000000000{:03x}", 0xc01U + index * 4U),
            .grant_id_              = std::format("019c0000-0000-7000-8000-000000000{:03x}", 0xc02U + index * 4U),
            .workspace_key_         = "host-native:read-boundary-project",
            .display_name_          = "Read boundary project",
            .canonical_host_path_   = project_root.string(),
            .canonical_daemon_path_ = project_root.string(),
            .mount_mode_            = centurion::store::workspace_mount_mode::read_only,
            .registration_mode_     = centurion::store::workspace_registration_mode::host_native,
            .owner_principal_       = *principal,
            .created_at_            = daemon_time(900 + static_cast<std::int64_t>(index)),
        });
        REQUIRE(registered.has_value());
        REQUIRE(workspaces
                    .select(*principal, session, registered->workspace_.id_, registered->workspace_.revision_,
                            daemon_time(910 + static_cast<std::int64_t>(index)))
                    .has_value());
      }
      static_cast<void>(submit_chat_over_tcp(port, std::format("019c0000-0000-7000-8000-000000000{:03x}", 0xc03U + index * 4U),
                                             session, "read boundary"));
      wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", test.expected_turn_status_);
      CHECK(database_text(workspace.database_path(), "SELECT status FROM tool_calls LIMIT 1") == test.expected_call_status_);
      CHECK(table_row_count(workspace.database_path(), "tool_calls") == 1);
      CHECK(table_row_count(workspace.database_path(), "tool_call_attempts") == 1);
      CHECK(provider.chat_request_count() == test.expected_provider_requests_);
      if (test.expected_turn_status_ == "failed") {
        CHECK(database_text(workspace.database_path(), "SELECT result_json FROM tool_calls LIMIT 1") == std::nullopt);
        CHECK(database_text(workspace.database_path(),
                            "SELECT json_extract(error_json, '$.error.class') FROM tool_calls LIMIT 1") == "deadline_exceeded");
        CHECK(database_text(workspace.database_path(), "SELECT terminal_code FROM agent_sessions LIMIT 1") ==
              "agent_duration_budget_exceeded");
      }

      daemon.request_stop();
      daemon.join();
      REQUIRE(outcome.has_value());
      REQUIRE(outcome->has_value());
    }
  }
}

TEST_CASE("restart revalidates frozen workspace authority before the first filesystem dispatch",
          "[daemon][console][chat][model][tool][workspace][authority][restart][recovery]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  struct authority_case {
    std::string_view name_;
    std::string_view mutation_;
  };
  constexpr std::array cases{
      authority_case{"workspace revision changed", R"sql(
DROP TRIGGER workspaces_validate_transition;
UPDATE workspaces SET revision = revision + 1;
)sql"},
      authority_case{"grant revision changed", R"sql(
DROP TRIGGER workspace_grants_validate_transition;
UPDATE workspace_grants SET revision = revision + 1;
)sql"},
      authority_case{"grant revoked", R"sql(
UPDATE workspace_grants
SET status = 'revoked', revision = revision + 1,
    revoked_at = CAST(unixepoch('now', 'subsec') * 1000 AS INTEGER);
)sql"},
      authority_case{"grant expired", R"sql(
DROP TRIGGER workspace_grants_validate_transition;
UPDATE workspace_grants SET expires_at = created_at + 1;
)sql"},
      authority_case{"only another principal grant remains", R"sql(
UPDATE workspace_grants
SET status = 'revoked', revision = revision + 1,
    revoked_at = CAST(unixepoch('now', 'subsec') * 1000 AS INTEGER);
INSERT INTO workspace_grants (
  id, workspace_id, principal, scopes_json, revision, status, created_at
)
SELECT '019c0000-0000-7000-8000-000000000f99', id, 'centurion:test:attacker',
       '["filesystem.workspace.read"]', 1, 'active',
       CAST(unixepoch('now', 'subsec') * 1000 AS INTEGER)
FROM workspaces;
)sql"},
  };

  for (std::size_t index = 0; index < cases.size(); ++index) {
    const auto& test = cases[index];
    DYNAMIC_SECTION(test.name_) {
      daemon_workspace  workspace;
      fake_model_server provider("chat_workspace_tool.json");
      const auto        project_root = workspace.database_path().parent_path() / "authority-restart-project";
      std::filesystem::create_directories(project_root);
      {
        std::ofstream note(project_root / "note.txt");
        note << "must not be read after authority drift";
      }
      const auto port  = reserve_ephemeral_port();
      const auto child = ::fork();
      REQUIRE(child >= 0);
      if (child == 0) {
        const auto result = run_daemon_test(daemon_test_configuration{
            .database_path_            = workspace.database_path(),
            .mode_                     = centurion::daemon::run_mode::continuous,
            .max_activity_concurrency_ = 1,
            .activity_poll_interval_   = std::chrono::milliseconds(1),
            .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
            .model_base_url_           = std::string(provider.base_url()),
            .model_api_key_            = "test-key",
            .tool_turn_fault_hook_ =
                [](fault_point observed) {
                  if (observed == fault_point::after_call_admission)
                    std::_Exit(86);
                },
        });
        std::_Exit(result ? 0 : 2);
      }

      const auto session =
          create_console_over_tcp(port, std::format("019c0000-0000-7000-8000-000000000{:03x}", 0xa00U + index * 4U));
      const auto principal =
          database_text(workspace.database_path(), "SELECT owner_principal FROM console_sessions ORDER BY created_at LIMIT 1");
      REQUIRE(principal.has_value());
      {
        auto                                   database = open_database(workspace.database_path());
        centurion::store::workspace_repository workspaces(database);
        auto                                   registered = workspaces.register_root({
            .id_                    = std::format("019c0000-0000-7000-8000-000000000{:03x}", 0xa01U + index * 4U),
            .grant_id_              = std::format("019c0000-0000-7000-8000-000000000{:03x}", 0xa02U + index * 4U),
            .workspace_key_         = "host-native:authority-restart-project",
            .display_name_          = "Authority restart project",
            .canonical_host_path_   = project_root.string(),
            .canonical_daemon_path_ = project_root.string(),
            .mount_mode_            = centurion::store::workspace_mount_mode::read_only,
            .registration_mode_     = centurion::store::workspace_registration_mode::host_native,
            .owner_principal_       = *principal,
            .created_at_            = daemon_time(700 + static_cast<std::int64_t>(index)),
        });
        REQUIRE(registered.has_value());
        REQUIRE(workspaces
                    .select(*principal, session, registered->workspace_.id_, registered->workspace_.revision_,
                            daemon_time(710 + static_cast<std::int64_t>(index)))
                    .has_value());
      }
      static_cast<void>(submit_chat_over_tcp(port, std::format("019c0000-0000-7000-8000-000000000{:03x}", 0xa03U + index * 4U),
                                             session, "read the note"));
      const auto child_status = wait_for_child_exit(child);
      REQUIRE(WIFEXITED(child_status));
      REQUIRE(WEXITSTATUS(child_status) == 86);
      CHECK(database_text(workspace.database_path(), "SELECT status FROM tool_calls LIMIT 1") == "tool_call_accepted");

      execute_database_sql(workspace.database_path(), test.mutation_);
      expire_activity_leases(workspace.database_path());
      std::atomic_size_t                              restart_reads{};
      std::optional<std::expected<void, std::string>> outcome;
      std::jthread                                    daemon([&](std::stop_token token) {
        outcome = run_daemon_test(daemon_test_configuration{
            .database_path_            = workspace.database_path(),
            .mode_                     = centurion::daemon::run_mode::continuous,
            .max_activity_concurrency_ = 1,
            .activity_poll_interval_   = std::chrono::milliseconds(1),
            .shutdown_token_           = token,
            .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
            .model_base_url_           = std::string(provider.base_url()),
            .model_api_key_            = "test-key",
            .tool_turn_fault_hook_ =
                [&](fault_point observed) {
                  if (observed == fault_point::after_filesystem_result_received)
                    restart_reads.fetch_add(1U, std::memory_order_relaxed);
                },
        });
      });
      wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns LIMIT 1", "completed");
      CHECK(database_text(workspace.database_path(), "SELECT status FROM tool_calls LIMIT 1") == "tool_failed");
      CHECK(
          database_text(workspace.database_path(), "SELECT json_extract(error_json, '$.error.class') FROM tool_calls LIMIT 1") ==
          "workspace_authority_changed");
      CHECK(table_row_count(workspace.database_path(), "tool_call_attempts") == 0);
      CHECK(restart_reads.load(std::memory_order_relaxed) == 0U);
      CHECK(provider.chat_request_count() == 2U);

      daemon.request_stop();
      daemon.join();
      REQUIRE(outcome.has_value());
      REQUIRE(outcome->has_value());
    }
  }
}

TEST_CASE("workspace tool transaction boundaries recover from a reopened database without repeating completed reads",
          "[daemon][console][chat][model][tool][workspace][restart][recovery][fault-matrix][SCN-1947]") {
  using fault_point = centurion::daemon::tool_turn_fault_point;
  struct fault_case {
    std::string_view name_;
    fault_point      point_;
    std::string_view fixture_;
    std::string_view crashed_status_;
    std::string_view recovered_turn_status_;
    std::size_t      expected_provider_requests_;
    std::size_t      expected_restart_reads_;
    bool             terminal_result_committed_;
    bool             continuation_checkpoint_committed_{};
  };
  constexpr std::array cases{
      fault_case{"before durable admission", fault_point::before_call_admission, "chat_workspace_tool_reproduced.json", "",
                 "completed", 3U, 1U, false},
      fault_case{"immediately after admission", fault_point::after_call_admission, "chat_workspace_tool.json",
                 "tool_call_accepted", "completed", 2U, 1U, false},
      fault_case{"after pending transition", fault_point::after_pending_transition, "chat_workspace_tool.json", "tool_pending",
                 "completed", 2U, 1U, false},
      fault_case{"after dispatch", fault_point::after_dispatch_transition, "chat_workspace_tool.json", "tool_dispatched",
                 "failed", 1U, 0U, false},
      fault_case{"after filesystem result receipt", fault_point::after_filesystem_result_received, "chat_workspace_tool.json",
                 "tool_dispatched", "failed", 1U, 0U, false},
      fault_case{"after terminal result commit", fault_point::after_terminal_result_commit, "chat_workspace_tool.json",
                 "tool_succeeded", "completed", 2U, 0U, true},
      fault_case{"after continuation checkpoint", fault_point::after_continuation_checkpoint_commit, "chat_workspace_tool.json",
                 "tool_succeeded", "completed", 2U, 0U, true, true},
      fault_case{"during continuation retry", fault_point::before_continuation_provider_retry, "chat_workspace_tool.json",
                 "tool_succeeded", "completed", 2U, 0U, true, true},
  };

  for (std::size_t index = 0; index < cases.size(); ++index) {
    const auto& test = cases[index];
    DYNAMIC_SECTION(test.name_) {
      daemon_workspace  workspace;
      fake_model_server provider(test.fixture_);
      const auto        project_root = workspace.database_path().parent_path() / "tool-restart-project";
      std::filesystem::create_directories(project_root);
      {
        std::ofstream note(project_root / "note.txt");
        note << "restart-stable workspace bytes";
      }
      const auto port  = reserve_ephemeral_port();
      const auto child = ::fork();
      REQUIRE(child >= 0);
      if (child == 0) {
        const auto result = run_daemon_test(daemon_test_configuration{
            .database_path_            = workspace.database_path(),
            .mode_                     = centurion::daemon::run_mode::continuous,
            .max_activity_concurrency_ = 1,
            .activity_poll_interval_   = std::chrono::milliseconds(1),
            .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
            .model_base_url_           = std::string(provider.base_url()),
            .model_api_key_            = "test-key",
            .tool_turn_fault_hook_ =
                [point = test.point_](fault_point observed) {
                  if (observed == point)
                    std::_Exit(86);
                },
        });
        std::_Exit(result ? 0 : 2);
      }

      const auto session =
          create_console_over_tcp(port, std::format("019c0000-0000-7000-8000-000000000{:03x}", 0x500U + index * 3U));
      const auto principal =
          database_text(workspace.database_path(), "SELECT owner_principal FROM console_sessions ORDER BY created_at LIMIT 1");
      REQUIRE(principal.has_value());
      {
        auto                                   database = open_database(workspace.database_path());
        centurion::store::workspace_repository workspaces(database);
        auto                                   registered = workspaces.register_root({
            .id_                    = std::format("019c0000-0000-7000-8000-000000000{:03x}", 0x501U + index * 3U),
            .grant_id_              = std::format("019c0000-0000-7000-8000-000000000{:03x}", 0x502U + index * 3U),
            .workspace_key_         = "host-native:tool-restart-project",
            .display_name_          = "Tool restart project",
            .canonical_host_path_   = project_root.string(),
            .canonical_daemon_path_ = project_root.string(),
            .mount_mode_            = centurion::store::workspace_mount_mode::read_write,
            .registration_mode_     = centurion::store::workspace_registration_mode::host_native,
            .owner_principal_       = *principal,
            .created_at_            = daemon_time(500 + static_cast<std::int64_t>(index)),
        });
        INFO((registered.has_value() ? std::string_view{} : registered.error().message()));
        REQUIRE(registered.has_value());
        auto selected = workspaces.select(*principal, session, registered->workspace_.id_, registered->workspace_.revision_,
                                          daemon_time(510 + static_cast<std::int64_t>(index)));
        INFO((selected.has_value() ? std::string_view{} : selected.error().message()));
        REQUIRE(selected.has_value());
      }
      static_cast<void>(submit_chat_over_tcp(port, std::format("019c0000-0000-7000-8000-000000000{:03x}", 0x503U + index * 3U),
                                             session, "read the note"));
      const auto child_status = wait_for_child_exit(child);
      REQUIRE(WIFEXITED(child_status));
      REQUIRE(WEXITSTATUS(child_status) == 86);

      if (test.crashed_status_.empty()) {
        CHECK(table_row_count(workspace.database_path(), "tool_calls") == 0);
      } else {
        CHECK(database_text(workspace.database_path(), "SELECT status FROM tool_calls LIMIT 1") == test.crashed_status_);
      }
      const auto exact_result_before = database_text(workspace.database_path(), "SELECT result_json FROM tool_calls LIMIT 1");
      CHECK(exact_result_before.has_value() == test.terminal_result_committed_);
      CHECK(table_row_count(workspace.database_path(), "agent_turn_checkpoints") ==
            (test.continuation_checkpoint_committed_ ? 2 : 1));
      if (test.continuation_checkpoint_committed_) {
        CHECK(database_text(workspace.database_path(), R"sql(
SELECT json_extract(checkpoint_json, '$.tool_calls[0].terminal')
FROM agent_turn_checkpoints WHERE kind = 'tool_results'
)sql") == exact_result_before);
        CHECK(database_text(workspace.database_path(), R"sql(
SELECT json_extract(checkpoint_json, '$.source_reference_sha256') = source_reference_sha256
FROM agent_turn_checkpoints WHERE kind = 'tool_results'
)sql") == "1");
      }
      expire_activity_leases(workspace.database_path());

      std::atomic_size_t                              restart_reads{};
      std::optional<std::expected<void, std::string>> outcome;
      std::jthread                                    daemon([&](std::stop_token token) {
        outcome = run_daemon_test(daemon_test_configuration{
            .database_path_            = workspace.database_path(),
            .mode_                     = centurion::daemon::run_mode::continuous,
            .max_activity_concurrency_ = 1,
            .activity_poll_interval_   = std::chrono::milliseconds(1),
            .shutdown_token_           = token,
            .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
            .model_base_url_           = std::string(provider.base_url()),
            .model_api_key_            = "test-key",
            .tool_turn_fault_hook_ =
                [&](fault_point observed) {
                  if (observed == fault_point::after_filesystem_result_received)
                    restart_reads.fetch_add(1U, std::memory_order_relaxed);
                },
        });
      });
      wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns ORDER BY created_at LIMIT 1",
                             test.recovered_turn_status_);
      wait_for_database_text(workspace.database_path(), "SELECT status FROM workflow_runs ORDER BY created_at LIMIT 1",
                             test.recovered_turn_status_ == "failed" ? "failed" : "completed");
      daemon.request_stop();
      daemon.join();
      REQUIRE(outcome.has_value());
      REQUIRE(outcome->has_value());

      CHECK(restart_reads.load(std::memory_order_relaxed) == test.expected_restart_reads_);
      CHECK(provider.chat_request_count() == test.expected_provider_requests_);
      if (test.terminal_result_committed_)
        CHECK(database_text(workspace.database_path(), "SELECT result_json FROM tool_calls LIMIT 1") == exact_result_before);
      if (test.recovered_turn_status_ == "failed") {
        CHECK(database_text(workspace.database_path(), "SELECT status FROM tool_calls LIMIT 1") == "tool_dispatched");
        CHECK(database_text(workspace.database_path(), "SELECT terminal_code FROM agent_sessions LIMIT 1") ==
              "ambiguous_tool_dispatch");
      } else {
        CHECK(database_text(workspace.database_path(), "SELECT status FROM tool_calls LIMIT 1") == "tool_succeeded");
        CHECK(database_text(workspace.database_path(), "SELECT json_extract(result_json, '$.content') FROM tool_calls LIMIT 1") ==
              "restart-stable workspace bytes");
        CHECK(provider.request_ledger_contains("restart-stable workspace bytes"));
        CHECK(table_row_count(workspace.database_path(), "agent_turn_checkpoints") == 2);
        CHECK(database_text(workspace.database_path(), R"sql(
SELECT checkpoints.id = turns.current_checkpoint_id
FROM agent_turn_checkpoints checkpoints JOIN agent_turns turns ON turns.id = checkpoints.turn_id
WHERE checkpoints.kind = 'tool_results'
)sql") == "1");
      }
    }
  }
}

TEST_CASE("provider failure continuously commits one notice and admits a later turn",
          "[daemon][console][chat][model][failure][recovery]") {
  daemon_workspace                                workspace;
  fake_model_server                               provider("chat_failure_then_success.json");
  const auto                                      port = reserve_ephemeral_port();
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::string(provider.base_url()),
        .model_api_key_            = "test-key",
    });
  });

  const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-00000000e101");
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e102", session, "fail visibly"));
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns ORDER BY created_at LIMIT 1", "failed");
  CHECK(table_row_count(workspace.database_path(), "console_entries") == 2);
  CHECK(table_row_count(workspace.database_path(), "model_effects") == 2);
  CHECK(database_text(workspace.database_path(), "SELECT kind FROM console_entries ORDER BY sequence DESC LIMIT 1") ==
        "daemon_notice");
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'assistant_output'") == "0");
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'daemon_notice'") == "1");

  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e103", session, "recover next turn"));
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns ORDER BY created_at DESC LIMIT 1",
                         "completed");
  wait_for_database_text(workspace.database_path(), "SELECT status FROM workflow_runs ORDER BY created_at DESC LIMIT 1",
                         "completed");
  CHECK(table_row_count(workspace.database_path(), "console_entries") == 4);
  CHECK(table_row_count(workspace.database_path(), "console_turns") == 2);
  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("chat rejects an unrelated reported model identity",
          "[daemon][console][chat][model][identity][security-gate][SCN-1949]") {
  daemon_workspace                                workspace;
  fake_model_server                               provider("chat_model_identity_mismatch.json");
  const auto                                      port = reserve_ephemeral_port();
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::string(provider.base_url()),
        .model_api_key_            = "test-key",
    });
  });

  const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-00000000e201");
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e202", session, "reject wrong model"));
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns ORDER BY created_at LIMIT 1", "failed");
  CHECK(database_text(workspace.database_path(), "SELECT failure_class FROM model_attempts ORDER BY started_at DESC LIMIT 1") ==
        "model_identity_mismatch");
  CHECK(table_row_count(workspace.database_path(), "model_attempts") == 1);
  CHECK(table_row_count(workspace.database_path(), "agent_turn_checkpoints") == 1);
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'assistant_output'") == "0");
  CHECK(database_text(workspace.database_path(), "SELECT kind FROM console_entries ORDER BY sequence DESC LIMIT 1") ==
        "daemon_notice");

  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("terminal run committed before lagging response projection converges once and releases turn admission",
          "[daemon][console][chat][terminal][race][recovery]") {
  daemon_workspace                                workspace;
  fake_model_server                               provider("chat_success.json");
  const auto                                      port = reserve_ephemeral_port();
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::seconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::string(provider.base_url()),
        .model_api_key_            = "test-key",
    });
  });

  const auto session  = create_console_over_tcp(port, "019c0000-0000-7000-8000-00000000e201");
  const auto accepted = submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e202", session, "lag this response");
  REQUIRE(accepted.result().input_entry().run_links_size() == 1);
  const auto run_id = accepted.result().input_entry().run_links(0).run_id();
  {
    auto                                  database = open_database(workspace.database_path());
    centurion::store::workflow_repository workflows(database);
    auto                                  run = workflows.run(run_id);
    REQUIRE(run.has_value());
    REQUIRE(run->has_value());
    REQUIRE((**run).status_ == centurion::store::run_status::pending);
    auto cancelled = workflows.transition_run({
        .run_id_             = run_id,
        .expected_status_    = (**run).status_,
        .expected_sequence_  = (**run).last_event_sequence_,
        .target_status_      = centurion::store::run_status::cancelled,
        .result_json_        = std::nullopt,
        .error_json_         = R"json({"class":"operator_cancelled"})json",
        .event_id_           = "019c0000-0000-7000-8000-00000000e203",
        .event_type_         = "workflow.cancelled",
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = run_id,
        .payload_json_       = R"json({"reason":"test"})json",
        .created_at_         = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()),
    });
    REQUIRE(cancelled.has_value());
  }
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns ORDER BY created_at LIMIT 1", "cancelled");
  CHECK(table_row_count(workspace.database_path(), "console_entries") == 2);
  CHECK(database_text(workspace.database_path(), "SELECT kind FROM console_entries ORDER BY sequence DESC LIMIT 1") ==
        "daemon_notice");
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'assistant_output'") == "0");
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'daemon_notice'") == "1");

  const auto next = submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e204", session, "new turn admitted");
  CHECK(next.result().input_entry().has_turn());
  CHECK(table_row_count(workspace.database_path(), "console_turns") == 2);
  CHECK(table_row_count(workspace.database_path(), "console_entries") == 3);
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'assistant_output'") == "0");
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'daemon_notice'") == "1");
  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("daemon restart closes a terminal child-fault attempt before provider redispatch",
          "[daemon][console][chat][ambiguity][restart][recovery][fault-matrix]") {
  daemon_workspace  workspace;
  fake_model_server provider("chat_recovered_ambiguity.json");
  const auto        port  = reserve_ephemeral_port();
  const auto        child = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    const auto result = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::string(provider.base_url()),
        .model_api_key_            = "test-key",
    });
    std::_Exit(result ? 0 : 2);
  }

  const auto session = create_console_over_tcp(port, "019c0000-0000-7000-8000-00000000e301");
  static_cast<void>(submit_chat_over_tcp(port, "019c0000-0000-7000-8000-00000000e302", session, "interrupt after dispatch"));
  const auto dispatch_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < dispatch_deadline &&
         table_row_count(workspace.database_path(), "model_effects") != 1) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  REQUIRE(table_row_count(workspace.database_path(), "model_effects") == 1);
  REQUIRE(::kill(child, SIGKILL) == 0);
  REQUIRE(::waitpid(child, nullptr, 0) == child);

  {
    auto                                 database = open_database(workspace.database_path());
    centurion::store::console_repository repository(database);
    const auto attempt_id = database_text(workspace.database_path(), "SELECT id FROM model_attempts LIMIT 1");
    const auto provider_request_id =
        database_text(workspace.database_path(), "SELECT provider_request_id FROM model_attempts LIMIT 1");
    REQUIRE(attempt_id.has_value());
    REQUIRE(provider_request_id.has_value());
    REQUIRE(repository
                .finish_model_attempt({
                    .effect_ = {.id_                  = "019c0000-0000-7000-8000-00000000e304",
                                .attempt_id_          = *attempt_id,
                                .ordinal_             = 2U,
                                .kind_                = centurion::store::model_effect_kind::response_ambiguous,
                                .provider_request_id_ = *provider_request_id,
                                .content_sha256_      = std::nullopt,
                                .finish_reason_       = std::nullopt,
                                .failure_class_       = "model_dispatch_exception",
                                .created_at_          = daemon_time(200)},
                    .usage_  = {.id_            = "019c0000-0000-7000-8000-00000000e305",
                                .attempt_id_    = *attempt_id,
                                .effect_id_     = "019c0000-0000-7000-8000-00000000e304",
                                .input_tokens_  = 0U,
                                .output_tokens_ = 0U,
                                .cached_tokens_ = 0U,
                                .latency_ms_    = 0U,
                                .created_at_    = daemon_time(200)},
                })
                .has_value());
  }
  REQUIRE(database_text(workspace.database_path(), "SELECT status FROM model_attempts LIMIT 1") == "ambiguous");
  REQUIRE(database_text(workspace.database_path(), "SELECT status FROM agent_sessions LIMIT 1") == "running");
  REQUIRE(table_row_count(workspace.database_path(), "model_effects") == 2);
  REQUIRE(table_row_count(workspace.database_path(), "model_usage") == 1);
  REQUIRE(provider.chat_request_count() == 1);
  expire_activity_leases(workspace.database_path());

  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    outcome = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
        .model_base_url_           = std::string(provider.base_url()),
        .model_api_key_            = "test-key",
    });
  });
  wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns ORDER BY created_at LIMIT 1", "failed");
  CHECK(table_row_count(workspace.database_path(), "model_attempts") == 1);
  CHECK(table_row_count(workspace.database_path(), "model_effects") == 2);
  CHECK(table_row_count(workspace.database_path(), "model_usage") == 1);
  CHECK(table_row_count(workspace.database_path(), "console_entries") == 2);
  CHECK(database_text(workspace.database_path(), "SELECT failure_class FROM model_effects ORDER BY ordinal DESC LIMIT 1") ==
        "model_dispatch_exception");
  CHECK(database_text(workspace.database_path(), "SELECT status FROM agent_sessions LIMIT 1") == "failed");
  CHECK(database_text(workspace.database_path(),
                      "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'daemon_notice'") == "1");
  CHECK(table_row_count(workspace.database_path(), "console_turns") == 1);
  CHECK(provider.chat_request_count() == 1);
  daemon.request_stop();
  daemon.join();
  REQUIRE(outcome.has_value());
  REQUIRE(outcome->has_value());
}

TEST_CASE("model child dispatch faults terminalize durable lineage and replay without duplicate notices",
          "[daemon][console][chat][model][dispatch][fault][restart][recovery][fault-matrix]") {
  struct fault_case {
    centurion::daemon::model_child_fault fault_;
    std::string_view                     attempt_status_;
    std::string_view                     effect_kind_;
    std::string_view                     failure_class_;
  };
  constexpr auto cases = std::array{
      fault_case{centurion::daemon::model_child_fault::rejected, "failed", "request_failed", "model_dispatch_rejected"},
      fault_case{centurion::daemon::model_child_fault::exception, "ambiguous", "response_ambiguous", "model_dispatch_exception"},
      fault_case{centurion::daemon::model_child_fault::no_outcome, "ambiguous", "response_ambiguous",
                 "model_dispatch_no_outcome"},
  };
  fake_model_server provider("chat_success.json");
  for (std::size_t index = 0; index < cases.size(); ++index) {
    const auto& test_case = cases[index];
    DYNAMIC_SECTION(test_case.failure_class_) {
      daemon_workspace                                workspace;
      const auto                                      port = reserve_ephemeral_port();
      std::optional<std::expected<void, std::string>> outcome;
      std::jthread                                    daemon([&](std::stop_token token) {
        outcome = run_daemon_test(daemon_test_configuration{
            .database_path_            = workspace.database_path(),
            .mode_                     = centurion::daemon::run_mode::continuous,
            .max_activity_concurrency_ = 1,
            .activity_poll_interval_   = std::chrono::milliseconds(1),
            .shutdown_token_           = token,
            .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
            .model_base_url_           = std::string(provider.base_url()),
            .model_api_key_            = "test-key",
            .model_child_fault_        = test_case.fault_,
        });
      });

      const auto session = create_console_over_tcp(port, std::format("019c0000-0000-7000-8000-00000000f{:03}", index + 1U));
      static_cast<void>(submit_chat_over_tcp(port, std::format("019c0000-0000-7000-8000-00000000f{:03}", index + 4U), session,
                                             "exercise child fault"));
      wait_for_database_text(workspace.database_path(), "SELECT status FROM console_turns ORDER BY created_at LIMIT 1", "failed");
      CHECK(database_text(workspace.database_path(), "SELECT status FROM model_attempts LIMIT 1") == test_case.attempt_status_);
      CHECK(database_text(workspace.database_path(), "SELECT status FROM agent_sessions LIMIT 1") == "failed");
      CHECK(database_text(workspace.database_path(), "SELECT kind FROM model_effects ORDER BY ordinal DESC LIMIT 1") ==
            test_case.effect_kind_);
      CHECK(database_text(workspace.database_path(), "SELECT failure_class FROM model_effects ORDER BY ordinal DESC LIMIT 1") ==
            test_case.failure_class_);
      CHECK(database_text(workspace.database_path(),
                          "SELECT CAST(count(*) AS TEXT) FROM model_attempts WHERE status = 'running'") == "0");
      CHECK(database_text(workspace.database_path(),
                          "SELECT CAST(count(*) AS TEXT) FROM agent_sessions WHERE status = 'running'") == "0");
      CHECK(table_row_count(workspace.database_path(), "console_entries") == 2);
      CHECK(table_row_count(workspace.database_path(), "model_effects") == 2);
      CHECK(table_row_count(workspace.database_path(), "model_usage") == 1);
      CHECK(database_text(workspace.database_path(),
                          "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'assistant_output'") == "0");
      CHECK(database_text(workspace.database_path(),
                          "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'daemon_notice'") == "1");

      daemon.request_stop();
      daemon.join();
      REQUIRE(outcome.has_value());
      REQUIRE(outcome->has_value());

      std::optional<std::expected<void, std::string>> restarted_outcome;
      std::jthread                                    restarted([&](std::stop_token token) {
        restarted_outcome = run_daemon(centurion::daemon::runtime_configuration{
            .database_path_            = workspace.database_path(),
            .mode_                     = centurion::daemon::run_mode::continuous,
            .max_activity_concurrency_ = 1,
            .activity_poll_interval_   = std::chrono::milliseconds(1),
            .shutdown_token_           = token,
        });
      });
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      restarted.request_stop();
      restarted.join();
      REQUIRE(restarted_outcome.has_value());
      REQUIRE(restarted_outcome->has_value());
      CHECK(table_row_count(workspace.database_path(), "console_entries") == 2);
      CHECK(table_row_count(workspace.database_path(), "model_effects") == 2);
      CHECK(table_row_count(workspace.database_path(), "model_usage") == 1);
      CHECK(database_text(workspace.database_path(),
                          "SELECT CAST(count(*) AS TEXT) FROM console_entries WHERE kind = 'daemon_notice'") == "1");
    }
  }
}

// The four tests below lock tech-spec 524 §2's phased initialize(): the fixed
// phase order, the one engine-owned early-return point (`--once`), and the
// reverse-order teardown a failing phase drives through the unchanged
// shutdown() (task phase-ordering-test). They observe order through the
// test-only `on_phase_enter_` hook in `engine_test_config`, which is unset (a no-op)
// in every other test and in production.

TEST_CASE("engine initialize() runs its phases in the fixed order for continuous mode and tears down cleanly",
          "[daemon][lifecycle][phases][scenario-2649]") {
  daemon_workspace           workspace;
  std::vector<std::string>   observed;
  centurion::daemon::runtime runtime(
      centurion::daemon::runtime_configuration{
          .database_path_            = workspace.database_path(),
          .mode_                     = centurion::daemon::run_mode::continuous,
          .max_activity_concurrency_ = 1,
          .activity_poll_interval_   = std::chrono::milliseconds(1),
      },
      centurion::daemon::engine_test_config{
          .on_phase_enter_ = [&observed](std::string_view phase) { observed.emplace_back(phase); }});
  auto initialized = runtime.initialize();
  INFO((initialized.has_value() ? std::string_view{} : initialized.error()));
  REQUIRE(initialized.has_value());
  CHECK(runtime.running());

  // Fixed order (tech-spec 524 §2): open_store -> seed_registries ->
  // build_repositories -> recover_and_reconcile -> register_activities ->
  // wire_supervisors -> start_transport. Continuous mode runs every phase and
  // never enters drain_once.
  const std::vector<std::string> expected{
      "open_store",          "seed_registries",  "build_repositories", "recover_and_reconcile",
      "register_activities", "wire_supervisors", "start_transport",
  };
  CHECK(observed == expected);

  auto stopped = runtime.shutdown();
  INFO((stopped.has_value() ? std::string_view{} : stopped.error()));
  CHECK(stopped.has_value());
  CHECK_FALSE(runtime.running());
}

TEST_CASE("transport configuration controls listener admission independently of runtime lifecycle policy",
          "[daemon][lifecycle][transport][configuration]") {
  const int blocker = ::socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(blocker >= 0);
  ::sockaddr_in occupied_address{};
  occupied_address.sin_family      = AF_INET;
  occupied_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  occupied_address.sin_port        = 0;
  REQUIRE(::bind(blocker, reinterpret_cast<::sockaddr*>(&occupied_address), sizeof(occupied_address)) == 0);
  REQUIRE(::listen(blocker, 1) == 0);
  ::socklen_t occupied_address_size = sizeof(occupied_address);
  REQUIRE(::getsockname(blocker, reinterpret_cast<::sockaddr*>(&occupied_address), &occupied_address_size) == 0);

  daemon_workspace           disabled_workspace;
  std::vector<std::string>   disabled_phases;
  centurion::daemon::runtime disabled(
      centurion::daemon::runtime_configuration{
          .database_path_            = disabled_workspace.database_path(),
          .mode_                     = centurion::daemon::run_mode::continuous,
          .max_activity_concurrency_ = 1,
          .activity_poll_interval_   = std::chrono::milliseconds(1),
          .transport_                = {.enabled_             = false,
                                        .port_                = ntohs(occupied_address.sin_port),
                                        .token_               = {},
                                        .bind_all_interfaces_ = true,
                                        .poll_interval_       = std::chrono::milliseconds::zero()},
      },
      centurion::daemon::engine_test_config{
          .on_phase_enter_ = [&disabled_phases](std::string_view phase) { disabled_phases.emplace_back(phase); }});
  auto disabled_initialized = disabled.initialize();
  INFO((disabled_initialized.has_value() ? std::string_view{} : disabled_initialized.error()));
  REQUIRE(disabled_initialized.has_value());
  CHECK(disabled.running());
  CHECK(disabled_phases == std::vector<std::string>{"open_store", "seed_registries", "build_repositories",
                                                    "recover_and_reconcile", "register_activities", "wire_supervisors",
                                                    "start_transport"});
  CHECK(disabled.shutdown().has_value());
  // An enabled transport would fail to bind this occupied port. Successful
  // initialization proves the disabled phase constructed no listener.
  ::close(blocker);

  daemon_workspace           enabled_workspace;
  centurion::daemon::runtime enabled(centurion::daemon::runtime_configuration{
      .database_path_            = enabled_workspace.database_path(),
      .mode_                     = centurion::daemon::run_mode::continuous,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
      .transport_                = {.enabled_ = true, .port_ = 0, .token_ = {}, .bind_all_interfaces_ = true},
  });
  auto                       enabled_initialized = enabled.initialize();
  REQUIRE_FALSE(enabled_initialized.has_value());
  CHECK(enabled_initialized.error().contains("resolved port and bearer token"));
  CHECK(enabled.shutdown().has_value());

  daemon_workspace           zero_poll_workspace;
  std::vector<std::string>   zero_poll_phases;
  centurion::daemon::runtime zero_poll(
      centurion::daemon::runtime_configuration{
          .database_path_            = zero_poll_workspace.database_path(),
          .mode_                     = centurion::daemon::run_mode::continuous,
          .max_activity_concurrency_ = 1,
          .activity_poll_interval_   = std::chrono::milliseconds(1),
          .transport_                = {.enabled_       = true,
                                        .port_          = reserve_ephemeral_port(),
                                        .token_         = "transport-zero-poll-test-token",
                                        .poll_interval_ = std::chrono::milliseconds::zero()},
      },
      centurion::daemon::engine_test_config{
          .on_phase_enter_ = [&zero_poll_phases](std::string_view phase) { zero_poll_phases.emplace_back(phase); }});
  auto zero_poll_initialized = zero_poll.initialize();
  REQUIRE_FALSE(zero_poll_initialized.has_value());
  CHECK(zero_poll_initialized.error().contains("enabled transport requires a positive follow poll interval"));
  CHECK(zero_poll_phases == std::vector<std::string>{"open_store", "seed_registries", "build_repositories",
                                                     "recover_and_reconcile", "register_activities", "wire_supervisors",
                                                     "start_transport"});
  CHECK_FALSE(zero_poll.running());
  CHECK(zero_poll.shutdown().has_value());
}

TEST_CASE("migrate-only runs at the edge without constructing an engine", "[daemon][lifecycle][migration]") {
  daemon_workspace workspace;
  auto             migrated = centurion::daemon::migrate_database(workspace.database_path());
  INFO((migrated.has_value() ? std::string_view{} : migrated.error()));
  REQUIRE(migrated.has_value());

  // `migrate_database` is the process-edge API: it neither accepts a runtime
  // nor a test configuration, so no engine can be constructed on this path.
  auto database   = open_database(workspace.database_path());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  auto status = migrations->status(database);
  REQUIRE(status.has_value());
  CHECK(std::ranges::all_of(*status, &centurion::store::migration_status::applied_));
}

TEST_CASE("engine initialize() drains once after register_activities and stops before continuous supervision",
          "[daemon][lifecycle][phases][once][store-injection]") {
  daemon_workspace           workspace;
  auto                       edge_database = migrated_database(workspace.database_path());
  std::atomic_size_t         factory_opens{};
  std::vector<std::string>   observed;
  centurion::daemon::runtime runtime(
      centurion::daemon::runtime_configuration{
          .database_path_            = workspace.database_path(),
          .database_factory_         = injected_database_factory(workspace.database_path(), factory_opens),
          .mode_                     = centurion::daemon::run_mode::once,
          .max_activity_concurrency_ = 1,
          .activity_poll_interval_   = std::chrono::milliseconds(1),
      },
      centurion::daemon::engine_test_config{
          .on_phase_enter_ = [&observed](std::string_view phase) { observed.emplace_back(phase); }});
  auto initialized = runtime.initialize();
  INFO((initialized.has_value() ? std::string_view{} : initialized.error()));
  REQUIRE(initialized.has_value());
  CHECK(factory_opens.load(std::memory_order_relaxed) > 1U);
  CHECK(edge_database.is_open());
  CHECK(observed == std::vector<std::string>{"open_store", "seed_registries", "build_repositories", "recover_and_reconcile",
                                             "register_activities", "drain_once"});
  CHECK(runtime.shutdown().has_value());
}

TEST_CASE("runtime fixture starts and drains a durable activity before supervision",
          "[daemon][lifecycle][once][store-injection][workflow][activity][scenario-2648]") {
  daemon_workspace workspace;
  auto             edge_database = migrated_database(workspace.database_path());
  const auto       run_id =
      seed_recovery_run(workspace.database_path(), true, centurion::store::run_status::runnable, "fake-1", "fake.echo(input)");
  std::atomic_size_t         factory_opens{};
  std::vector<std::string>   observed;
  centurion::daemon::runtime runtime(
      centurion::daemon::runtime_configuration{
          .database_path_            = workspace.database_path(),
          .database_factory_         = injected_database_factory(workspace.database_path(), factory_opens),
          .mode_                     = centurion::daemon::run_mode::once,
          .max_activity_concurrency_ = 1,
          .max_workflow_concurrency_ = 1,
          .activity_poll_interval_   = std::chrono::milliseconds(1),
      },
      centurion::daemon::engine_test_config{
          .on_phase_enter_ = [&observed](std::string_view phase) { observed.emplace_back(phase); }});

  auto initialized = runtime.initialize();
  INFO((initialized.has_value() ? std::string_view{} : initialized.error()));
  REQUIRE(initialized.has_value());

  // Tech-spec 524 §2 requires the injected connection factory to carry the
  // bounded drain through both claimable workflow and activity work, then
  // return before continuous supervisors are wired.
  CHECK(factory_opens.load(std::memory_order_relaxed) > 1U);
  CHECK(edge_database.is_open());
  CHECK_FALSE(runtime.running());
  CHECK(observed == std::vector<std::string>{"open_store", "seed_registries", "build_repositories", "recover_and_reconcile",
                                             "register_activities", "drain_once"});

  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  centurion::store::activity_repository activities(database);
  auto                                  run = workflows.run(run_id);
  REQUIRE(run.has_value());
  REQUIRE(run->has_value());
  CHECK((**run).status_ == centurion::store::run_status::completed);
  auto history = workflows.events(run_id);
  REQUIRE(history.has_value());
  const auto scheduled = std::ranges::find_if(
      *history, [](const centurion::store::workflow_event& event) { return event.event_type_ == "activity.scheduled"; });
  REQUIRE(scheduled != history->end());
  REQUIRE(scheduled->activity_id_.has_value());
  CHECK(std::ranges::count(*history, "activity.completed", &centurion::store::workflow_event::event_type_) == 1);
  auto attempts = activities.attempts(*scheduled->activity_id_);
  REQUIRE(attempts.has_value());
  REQUIRE(attempts->size() == 1U);
  CHECK(attempts->front().status_ == centurion::store::attempt_status::completed);
  CHECK(runtime.shutdown().has_value());
}

TEST_CASE("engine mints its connection from an edge-migrated injected factory", "[daemon][lifecycle][store-injection]") {
  daemon_workspace           workspace;
  auto                       edge_database = migrated_database(workspace.database_path());
  std::atomic_size_t         factory_opens{};
  centurion::daemon::runtime runtime(centurion::daemon::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .database_factory_         = injected_database_factory(workspace.database_path(), factory_opens),
      .max_activity_concurrency_ = 1,
  });

  auto initialized = runtime.initialize();
  INFO((initialized.has_value() ? std::string_view{} : initialized.error()));
  REQUIRE(initialized.has_value());
  CHECK(factory_opens.load(std::memory_order_relaxed) > 1U);
  CHECK(edge_database.is_open());
  CHECK(runtime.running());
  CHECK(runtime.shutdown().has_value());
}

TEST_CASE("engine wires repositories and scoped reads to the injected factory database",
          "[daemon][lifecycle][store-injection][topology]") {
  daemon_workspace           workspace;
  const auto                 injected_path   = workspace.database_path();
  const auto                 stale_path      = injected_path.parent_path() / "stale-invocation.db";
  const auto                 advertised_path = injected_path.parent_path() / "unusable-factory-path.db";
  auto                       edge_database   = migrated_database(injected_path);
  std::atomic_size_t         factory_opens{};
  centurion::daemon::runtime runtime(centurion::daemon::runtime_configuration{
      .database_path_            = stale_path,
      .database_factory_         = injected_database_factory(advertised_path, injected_path, factory_opens),
      .mode_                     = centurion::daemon::run_mode::once,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(1),
      .start_run_                = true,
      .start_request_id_         = "019c0000-0000-7000-8000-00000000f001",
  });

  auto initialized = runtime.initialize();
  INFO((initialized.has_value() ? std::string_view{} : initialized.error()));
  REQUIRE(initialized.has_value());

  // The factory supplies the engine-owned serialized writer, independently
  // scoped reads, and the embedded startup write. The advertised factory path
  // and runtime configuration path are both deliberately unmigrated; any
  // daemon path that directly opens either one bypasses the injected callback.
  CHECK(factory_opens.load(std::memory_order_relaxed) > 1U);
  CHECK(edge_database.is_open());
  CHECK_FALSE(std::filesystem::exists(stale_path));
  CHECK_FALSE(std::filesystem::exists(advertised_path));

  auto                                  database = open_database(injected_path);
  centurion::store::workflow_repository workflows(database);
  auto started = workflows.run(ledger_run_id(injected_path, "019c0000-0000-7000-8000-00000000f001"));
  REQUIRE(started.has_value());
  REQUIRE(started->has_value());
  CHECK((**started).status_ == centurion::store::run_status::completed);

  CHECK(runtime.shutdown().has_value());
}

TEST_CASE("unmigrated injected store fails closed without closing or migrating the edge connection",
          "[daemon][lifecycle][store-injection][failure]") {
  daemon_workspace workspace;
  auto edge_database = centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path()});
  INFO((edge_database.has_value() ? std::string_view{} : edge_database.error().message()));
  REQUIRE(edge_database.has_value());
  std::atomic_size_t         factory_opens{};
  centurion::daemon::runtime runtime(centurion::daemon::runtime_configuration{
      .database_path_            = workspace.database_path(),
      .database_factory_         = injected_database_factory(workspace.database_path(), factory_opens),
      .max_activity_concurrency_ = 1,
  });

  auto initialized = runtime.initialize();
  REQUIRE_FALSE(initialized.has_value());
  CHECK(factory_opens.load(std::memory_order_relaxed) == 1U);
  CHECK(edge_database->is_open());
  CHECK_FALSE(runtime.running());
  CHECK(runtime.shutdown().has_value());

  // A migration performed by the engine would make this a zero-migration run.
  // The edge still owns both the decision and the connection after failure.
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  auto migrated = migrations->run(*edge_database);
  REQUIRE(migrated.has_value());
  CHECK(*migrated > 0U);
}

TEST_CASE("engine initialize() unwinds already-constructed phases in reverse within a hard deadline when start_transport fails",
          "[daemon][lifecycle][phases][shutdown]") {
  daemon_workspace workspace;
  constexpr auto   cleanup_deadline = std::chrono::seconds(5);

  // Natural failure trigger (no fault-injection seam needed): pre-bind and
  // listen on a kernel-assigned loopback port, then tell the engine to use
  // that same port, so uv_tcp_bind() inside start_transport fails with
  // EADDRINUSE. libuv sets SO_REUSEADDR on its own socket unconditionally,
  // but that option does not let a second socket bind to a port another
  // socket is actively listening on.
  const int blocker = ::socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(blocker >= 0);
  ::sockaddr_in address{};
  address.sin_family      = AF_INET;
  address.sin_port        = 0;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(::bind(blocker, reinterpret_cast<::sockaddr*>(&address), sizeof(address)) == 0);
  REQUIRE(::listen(blocker, 1) == 0);
  ::socklen_t address_size = sizeof(address);
  REQUIRE(::getsockname(blocker, reinterpret_cast<::sockaddr*>(&address), &address_size) == 0);
  const std::uint16_t occupied_port = ntohs(address.sin_port);

  std::vector<std::string>                             observed;
  std::optional<std::chrono::steady_clock::time_point> transport_started;
  centurion::daemon::runtime                           runtime(
      centurion::daemon::runtime_configuration{
          .database_path_            = workspace.database_path(),
          .mode_                     = centurion::daemon::run_mode::continuous,
          .max_activity_concurrency_ = 1,
          .activity_poll_interval_   = std::chrono::milliseconds(1),
          .transport_ = {.enabled_ = true, .port_ = occupied_port, .token_ = std::string("phase-ordering-test-token")},
      },
      centurion::daemon::engine_test_config{.on_phase_enter_ = [&observed, &transport_started](std::string_view phase) {
        observed.emplace_back(phase);
        if (phase == "start_transport") {
          transport_started = std::chrono::steady_clock::now();
        }
      }});

  auto initialized = runtime.initialize();
  REQUIRE_FALSE(initialized.has_value());
  CHECK(initialized.error().contains("listener"));
  REQUIRE(transport_started.has_value());
  const auto cleanup_elapsed = std::chrono::steady_clock::now() - *transport_started;
  INFO(std::format("late listener failure cleanup took {} ms",
                   std::chrono::duration_cast<std::chrono::milliseconds>(cleanup_elapsed).count()));
  CHECK(cleanup_elapsed < cleanup_deadline);

  // Every phase up to and including the failing one entered exactly once, in
  // order; no phase after start_transport ran.
  CHECK(observed == std::vector<std::string>{"open_store", "seed_registries", "build_repositories", "recover_and_reconcile",
                                             "register_activities", "wire_supervisors", "start_transport"});

  // The reverse-order teardown a failing phase drives through shutdown()
  // (engine::state's declaration order, unchanged) has already released every
  // already-constructed subsystem: the engine reports not running, and a
  // second shutdown() call -- as the destructor would issue -- is a harmless
  // no-op rather than a second failure.
  CHECK_FALSE(runtime.running());
  CHECK(runtime.shutdown().has_value());

  ::close(blocker);
}

TEST_CASE("the composed daemon forwards its host lifecycle probes to the loopback transport",
          "[daemon][tcp][drain][lifecycle][SCN-2929][SCN-2930]") {
  // The listener fields are useless if the composition root does not fill them,
  // and "configured, validated, and read by nothing" is a defect this milestone
  // has already shipped once. This asserts the edge itself: probes are set only on
  // `runtime_configuration`, and the refusal is observed at the far end of a real
  // loopback socket served by a real `centuriond` runtime.
  daemon_workspace workspace;
  REQUIRE(run_daemon(centurion::daemon::runtime_configuration{
                         .database_path_ = workspace.database_path(),
                         .mode_          = centurion::daemon::run_mode::migrate_only,
                     })
              .has_value());

  std::atomic<bool> accepting{true};
  const auto        probe = [&accepting]() -> std::shared_ptr<void> {
    if (!accepting.load(std::memory_order_acquire)) {
      return nullptr;
    }
    return std::make_shared<int>(0);
  };

  const std::uint16_t                             test_port = reserve_ephemeral_port();
  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .admission_probe_          = probe,
        .quiescence_probe_         = probe,
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = test_port, .token_ = std::string(tcp_test_token)},
    });
    std::scoped_lock lock(outcome_mutex);
    outcome = std::move(result);
  });

  // Accepting: a durable mutation commits through the composed transport.
  const int accepting_fd = tcp_connect(test_port);
  REQUIRE(accepting_fd >= 0);
  ::centurion::v1::CreateConsoleSessionRequest admitted;
  admitted.set_request_id("019c3000-0000-7000-8000-00000000a001");
  admitted.set_title("composed console");
  std::string encoded;
  REQUIRE(admitted.SerializeToString(&encoded));
  REQUIRE(tcp_send(accepting_fd, tcp_method_create_console, encoded));
  auto created = tcp_read(accepting_fd);
  REQUIRE(created.has_value());
  REQUIRE(created->kind_ == tcp_frame_message);
  ::close(accepting_fd);

  // Draining: the same mutation is refused, retryably, by the probe the daemon
  // composed. Without the two lines that forward it into `tcp_listener::config`,
  // this call succeeds.
  accepting.store(false, std::memory_order_release);
  const int draining_fd = tcp_connect(test_port);
  REQUIRE(draining_fd >= 0);
  ::centurion::v1::CreateConsoleSessionRequest refused;
  refused.set_request_id("019c3000-0000-7000-8000-00000000a002");
  refused.set_title("refused console");
  REQUIRE(refused.SerializeToString(&encoded));
  REQUIRE(tcp_send(draining_fd, tcp_method_create_console, encoded));
  auto refusal = tcp_read(draining_fd);
  REQUIRE(refusal.has_value());
  REQUIRE(refusal->kind_ == tcp_frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(refusal->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_UNAVAILABLE);
  CHECK(detail.retryable());
  ::close(draining_fd);

  daemon.request_stop();
  daemon.join();
  std::scoped_lock lock(outcome_mutex);
  REQUIRE(outcome.has_value());
  INFO((outcome->has_value() ? std::string_view{} : outcome->error()));
  CHECK(outcome->has_value());

  // The refused console session was never created: a drain refusal on this
  // transport writes nothing durable, so no half-made session is left behind and
  // no ledger row strands the refused request identity.
  CHECK(table_row_count(workspace.database_path(), "console_sessions") == 1);
  CHECK(table_row_count(workspace.database_path(), "rpc_requests") == 1);
}

// ---------------------------------------------------------------------------
// Scenario 2934 — every transport the runtime composes carries both probes
// (task 6743, decision 1096).
//
// The per-transport suites prove that each listener leases the durable mutations
// it serves. What none of them can see is the *set*: a fifth transport composed in
// `engine::start_transport` without the pair would leave a drain that silently
// fails to cover whatever it serves, and every existing suite would still pass.
// So this reads the composition itself.
//
// Reading the source is the assertion, not a shortcut around one: the composition
// site is the only place the set exists. Adding a transport, or dropping either
// probe from an existing composition, fails here. A transport composed by some
// route other than `X::create(` would not be seen, which is the bound of this
// check and is why the four names are pinned rather than merely counted.
//
// Bundle installation stays outside every transport probe by construction — it is
// a host-side call (ADR-0047) that no listener routes, and `tcp_listener`'s
// `unrouted_on_loopback` consteval guard is what keeps it that way on the one
// transport that routes by method byte. Its remedy is named in ADR-0051, and is
// host-side.
TEST_CASE("every transport the runtime composes carries both host lifecycle probes",
          "[daemon][transport][drain][composition][SCN-2934]") {
  std::ifstream source{std::filesystem::path(CENTURION_ENGINE_SOURCE)};
  REQUIRE(source.is_open());
  const std::string text{std::istreambuf_iterator<char>(source), std::istreambuf_iterator<char>()};
  REQUIRE_FALSE(text.empty());

  // The composition function, bounded by the next function definition at column 0.
  constexpr std::string_view signature = "auto engine::start_transport(state& runtime) -> std::expected<void, error> {";
  const auto                 begin     = text.find(signature);
  REQUIRE(begin != std::string::npos);
  const auto end = text.find("\n}\n", begin);
  REQUIRE(end != std::string::npos);
  const std::string body = text.substr(begin, end - begin);

  // Every `X::create(` in the body, in composition order, with the text of each
  // composition running to the next one (or to the end of the function).
  std::vector<std::pair<std::string, std::string>> compositions;
  for (std::size_t at = body.find("::create("); at != std::string::npos; at = body.find("::create(", at + 1)) {
    auto first = at;
    while (first > 0 && (std::isalnum(static_cast<unsigned char>(body[first - 1])) != 0 || body[first - 1] == '_')) {
      --first;
    }
    compositions.emplace_back(body.substr(first, at - first), std::string{});
  }
  REQUIRE_FALSE(compositions.empty());
  {
    std::size_t index = 0;
    for (std::size_t at = body.find("::create("); at != std::string::npos; at = body.find("::create(", at + 1)) {
      const auto next              = body.find("::create(", at + 1);
      compositions[index++].second = body.substr(at, (next == std::string::npos ? body.size() : next) - at);
    }
  }

  std::vector<std::string> names;
  names.reserve(compositions.size());
  for (const auto& [name, unused] : compositions) {
    names.push_back(name);
  }
  std::ranges::sort(names);
  const std::vector<std::string> expected{"inprocess_server", "tcp_listener", "tls_listener", "unix_listener"};
  INFO("composed transports: " << std::format("{}", names));
  CHECK(names == expected);

  // Each composition forwards *both* probes. Whitespace is normalized away so the
  // check survives clang-format's alignment, and nothing else.
  for (const auto& [name, composition] : compositions) {
    std::string squeezed;
    squeezed.reserve(composition.size());
    std::ranges::copy_if(composition, std::back_inserter(squeezed),
                         [](char character) { return std::isspace(static_cast<unsigned char>(character)) == 0; });
    INFO("transport " << name);
    CHECK(squeezed.contains(".admission_=configuration.admission_probe_"));
    CHECK(squeezed.contains(".quiescence_=configuration.quiescence_probe_"));
  }
}

// Decision 1096's both-or-neither contract, enforced before any probe is forwarded.
//
// Each of the four listeners refuses a half-wired pair at its own construction, but
// only the transports a composition enables ever reach that refusal -- and this case
// composes none at all: every transport is disabled and the mode drains and stops
// before `start_transport` runs, so every listener check is unreachable and only
// `engine::initialize`'s own check can fail the startup.
//
// Deleting that check fails this: initialization succeeds and the daemon runs with
// half a boundary.
TEST_CASE("a half-wired host lifecycle probe pair fails daemon startup even with every transport disabled",
          "[daemon][transport][drain][composition][SCN-2932]") {
  const auto probes = [] {
    return std::pair{
        centurion::service::admission_probe([]() -> centurion::service::admission_lease { return std::make_shared<int>(1); }),
        centurion::service::quiescence_probe([]() -> centurion::service::quiescence_lease { return std::make_shared<int>(1); })};
  };

  SECTION("admission without quiescence") {
    daemon_workspace           workspace;
    centurion::daemon::runtime runtime(centurion::daemon::runtime_configuration{
        .database_path_   = workspace.database_path(),
        .migrations_path_ = std::filesystem::path(CENTURION_MIGRATIONS),
        .admission_probe_ = probes().first,
        .mode_            = centurion::daemon::run_mode::once,
    });
    auto                       initialized = runtime.initialize();
    INFO((initialized.has_value() ? std::string("initialized") : initialized.error()));
    REQUIRE_FALSE(initialized.has_value());
    CHECK(initialized.error().contains("both the admission and quiescence probes or neither"));
    CHECK(runtime.shutdown().has_value());
  }

  SECTION("quiescence without admission") {
    daemon_workspace           workspace;
    centurion::daemon::runtime runtime(centurion::daemon::runtime_configuration{
        .database_path_    = workspace.database_path(),
        .migrations_path_  = std::filesystem::path(CENTURION_MIGRATIONS),
        .quiescence_probe_ = probes().second,
        .mode_             = centurion::daemon::run_mode::once,
    });
    auto                       initialized = runtime.initialize();
    INFO((initialized.has_value() ? std::string("initialized") : initialized.error()));
    REQUIRE_FALSE(initialized.has_value());
    CHECK(initialized.error().contains("both the admission and quiescence probes or neither"));
    CHECK(runtime.shutdown().has_value());
  }

  SECTION("both probes, or neither, start normally") {
    daemon_workspace           both_workspace;
    auto                       pair = probes();
    centurion::daemon::runtime both(centurion::daemon::runtime_configuration{
        .database_path_    = both_workspace.database_path(),
        .migrations_path_  = std::filesystem::path(CENTURION_MIGRATIONS),
        .admission_probe_  = std::move(pair.first),
        .quiescence_probe_ = std::move(pair.second),
        .mode_             = centurion::daemon::run_mode::once,
    });
    auto                       started = both.initialize();
    INFO((started.has_value() ? std::string{} : started.error()));
    CHECK(started.has_value());
    CHECK(both.shutdown().has_value());

    daemon_workspace           neither_workspace;
    centurion::daemon::runtime neither(centurion::daemon::runtime_configuration{
        .database_path_   = neither_workspace.database_path(),
        .migrations_path_ = std::filesystem::path(CENTURION_MIGRATIONS),
        .mode_            = centurion::daemon::run_mode::once,
    });
    auto                       unprobed = neither.initialize();
    INFO((unprobed.has_value() ? std::string{} : unprobed.error()));
    CHECK(unprobed.has_value());
    CHECK(neither.shutdown().has_value());
  }
}

TEST_CASE("Health lists each configured vendor's version check, and never a credential", "[daemon][provider][health][6943]") {
  // Decision 1158: an operator learns from Health which vendors can run and
  // why the others cannot. The missing CLI is named by path; the credential
  // variable's VALUE appears nowhere.
  daemon_workspace workspace;
  REQUIRE(::setenv("CENTURION_6943_CANARY", "cnry-health-6943-Zq8Lm2Vx", 1) == 0);
  auto available        = fixture_provider(workspace.path() / "fixture-state");
  available.credential_ = centurion::config::provider_credential{
      .source_ = centurion::config::credential_source::environment, .variable_ = "CENTURION_6943_CANARY", .file_ = {}};
  auto missing           = fixture_provider(workspace.path() / "codex-state");
  missing.vendor_        = "codex";
  missing.command_       = workspace.path() / "no-such-codex";
  missing.version_range_ = {.at_least_ = "0.1.0", .below_ = "1.0.0"};
  const auto port        = reserve_ephemeral_port();

  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  std::jthread                                    daemon([&](std::stop_token token) {
    auto             result = run_daemon(centurion::daemon::runtime_configuration{
        .database_path_            = workspace.database_path(),
        .providers_                = centurion::config::provider_configuration{.providers_ = {available, missing}},
        .mode_                     = centurion::daemon::run_mode::continuous,
        .max_activity_concurrency_ = 1,
        .activity_poll_interval_   = std::chrono::milliseconds(1),
        .shutdown_token_           = token,
        .transport_                = {.enabled_ = true, .port_ = port, .token_ = std::string(tcp_test_token)},
    });
    std::scoped_lock lock(outcome_mutex);
    outcome = std::move(result);
  });

  ::centurion::v1::CheckResponse health;
  const auto                     deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (std::chrono::steady_clock::now() < deadline) {
    const int fd = tcp_connect(port);
    if (fd >= 0) {
      ::centurion::v1::CheckRequest request;
      std::string                   encoded;
      REQUIRE(request.SerializeToString(&encoded));
      REQUIRE(tcp_send(fd, tcp_method_health, encoded));
      auto frame = tcp_read(fd);
      ::close(fd);
      if (frame && frame->kind_ == tcp_frame_message && health.ParseFromString(frame->payload_) && health.providers_size() > 0) {
        break;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  daemon.request_stop();
  daemon.join();
  ::unsetenv("CENTURION_6943_CANARY");

  REQUIRE(health.providers_size() == 2);
  const auto& fixture = health.providers(0);
  CHECK(fixture.vendor() == "fixture");
  CHECK(fixture.available());
  CHECK(fixture.version() == "1.4.2");
  CHECK(fixture.version_range() == "[1.4.0, 2.0.0)");
  CHECK(fixture.diagnostic().empty());
  const auto& codex = health.providers(1);
  CHECK(codex.vendor() == "codex");
  CHECK_FALSE(codex.available());
  CHECK_FALSE(codex.has_version());
  CHECK(codex.diagnostic().contains("no-such-codex"));
  std::string serialized;
  REQUIRE(health.SerializeToString(&serialized));
  CHECK_FALSE(serialized.contains("cnry-health-6943"));
}
