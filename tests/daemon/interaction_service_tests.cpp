/**
 * @file
 * @brief Verifies interaction service transitions and console integration.
 *
 * The suite covers owner-scoped listing, answer validation, request replay, conflict fences, workflow release signals,
 * and the bridge injected into the console engine.
 */
#include "interaction_console_bridge.hpp"
#include "interaction_service.hpp"

#include <array>
#include <barrier>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <expected>
#include <filesystem>
#include <format>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

import centurion.store;
import centurion.runtime.policy;

namespace {

class service_workspace {
  std::filesystem::path _path;

public:
  service_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-interaction-service-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~service_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr std::string_view console_id = "019c0000-0000-7000-8000-000000000080";
constexpr std::string_view principal  = "principal:operator";

constexpr auto at(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'770'000'000'000 + offset));
}

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto opened = centurion::store::database::open({.path_ = path, .create_ = true});
  INFO((opened ? std::string_view{} : opened.error().message()));
  REQUIRE(opened.has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  REQUIRE(migrations->run(*opened).has_value());
  return std::move(*opened);
}

auto default_admission_snapshots() -> std::pair<std::string, std::string> {
  const auto configuration = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

auto execute(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code = sqlite3_exec(raw, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? "" : message));
  sqlite3_free(message);
  REQUIRE(code == SQLITE_OK);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
}

auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement{};
  REQUIRE(sqlite3_prepare_v2(raw, std::string(sql).c_str(), -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto value = sqlite3_column_int64(statement, 0);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
  return value;
}

auto execute_code(const std::filesystem::path& path, std::string_view sql) -> int {
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code = sqlite3_exec(raw, std::string(sql).c_str(), nullptr, nullptr, &message);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
  return code;
}

auto prepare(const std::filesystem::path& path, centurion::store::database& database) -> void {
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows
              .insert_definition({.id_                    = "019c0000-0000-7000-8000-000000000001",
                                  .name_                  = "interaction-service-test",
                                  .version_               = 1,
                                  .source_                = "return true\n",
                                  .source_sha256_         = std::string(64, 'a'),
                                  .lua_version_           = "5.5",
                                  .engine_version_        = "lua-5.5-v2",
                                  .capabilities_json_     = "{}",
                                  .default_policy_json_   = "{}",
                                  .origin_                = centurion::store::workflow_origin::builtin,
                                  .created_by_session_id_ = std::nullopt,
                                  .created_at_            = at()})
              .has_value());
  execute(path, std::format(R"sql(
INSERT INTO console_sessions (id, owner_principal, status, created_at, updated_at)
VALUES ('{}', '{}', 'open', 1, 1);
INSERT INTO console_entries (id, console_session_id, sequence, kind, content_json, created_at)
VALUES ('019c0000-0000-7000-8000-000000000081', '{}', 1, 'command_request', '{{}}', 1);
)sql",
                            console_id, principal, console_id));
}

auto seed(centurion::store::database& database, const std::filesystem::path& path, std::string suffix,
          centurion::store::interaction_type type = centurion::store::interaction_type::approval, std::int64_t offset = 0,
          bool expiring = false) -> centurion::store::interaction {
  const auto                            run_id = std::format("019c0000-0000-7000-8000-{}", suffix);
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows
              .create_run({.id_                    = run_id,
                           .definition_id_         = "019c0000-0000-7000-8000-000000000001",
                           .parent_run_id_         = std::nullopt,
                           .root_run_id_           = std::nullopt,
                           .continued_from_run_id_ = std::nullopt,
                           .history_generation_    = 0,
                           .parent_command_key_    = std::nullopt,
                           .input_json_            = "{}",
                           .policy_snapshot_json_  = default_admission_snapshots().first,
                           .budget_snapshot_json_  = default_admission_snapshots().second,
                           .auto_resume_           = true,
                           .event_id_              = std::format("019c0000-0000-7000-8001-{}", suffix),
                           .correlation_id_        = run_id,
                           .started_payload_json_  = "{}",
                           .created_at_            = at(offset)})
              .has_value());
  const auto transition = [&](centurion::store::run_status from, centurion::store::run_status to, std::uint64_t sequence,
                              std::string event_id, std::string event_type) {
    return workflows.transition_run({.run_id_             = run_id,
                                     .expected_status_    = from,
                                     .expected_sequence_  = sequence,
                                     .target_status_      = to,
                                     .result_json_        = std::nullopt,
                                     .error_json_         = std::nullopt,
                                     .event_id_           = std::move(event_id),
                                     .event_type_         = std::move(event_type),
                                     .command_key_        = std::nullopt,
                                     .activity_id_        = std::nullopt,
                                     .causation_event_id_ = std::nullopt,
                                     .correlation_id_     = run_id,
                                     .payload_json_       = "{}",
                                     .created_at_         = at(offset + static_cast<std::int64_t>(sequence))});
  };
  REQUIRE(transition(centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                     std::format("019c0000-0000-7000-8002-{}", suffix), "workflow.resumed")
              .has_value());
  REQUIRE(transition(centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                     std::format("019c0000-0000-7000-8003-{}", suffix), "workflow.running")
              .has_value());
  execute(path, std::format(R"sql(
INSERT INTO console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
VALUES ('{}', '{}', '019c0000-0000-7000-8000-000000000081', 'workflow_command', {});
)sql",
                            console_id, run_id, offset + 1));
  const auto choice = type == centurion::store::interaction_type::choice;
  REQUIRE_FALSE((expiring && (choice || offset != 40)));
  centurion::store::interaction value{
      .id_                  = std::format("019c0000-0000-7000-8004-{}", suffix),
      .run_id_              = run_id,
      .command_key_         = "operator-input",
      .activity_id_         = std::nullopt,
      .session_id_          = std::nullopt,
      .interaction_version_ = 1,
      .type_                = type,
      .status_              = centurion::store::interaction_status::pending,
      .prompt_              = choice ? "Pick" : "Proceed?",
      .options_json_        = choice ? std::optional<std::string>{R"json(["red","blue"])json"} : std::nullopt,
      .spec_json_       = choice     ? R"json({"options":["red","blue"],"prompt":"Pick","type":"choice","version":1})json"
                          : expiring ? R"json({"expires_at":1770000000045,"prompt":"Proceed?","type":"approval","version":1})json"
                                     : R"json({"prompt":"Proceed?","type":"approval","version":1})json",
      .spec_sha256_     = choice     ? "57a31567913561e132ee9386e513de3bc7c9fd8181666f64785631636c13d3a1"
                          : expiring ? "2069a7fef06f212c1b31dcd218fae4c718ae467bdcb9e6c961e0dc57c8571ee2"
                                     : "2bfad897a33d14f581146a66b1da6dd4a187255a5b95e2a19bd5a606b258b21d",
      .response_json_   = std::nullopt,
      .response_sha256_ = std::nullopt,
      .requested_event_sequence_ = 4,
      .terminal_event_sequence_  = std::nullopt,
      .requested_at_             = at(offset + 4),
      .resolved_at_              = std::nullopt,
      .expires_at_               = expiring ? std::optional{at(45)} : std::nullopt};
  centurion::store::interaction_repository interactions(database);
  auto admitted = interactions.admit({.value_                       = value,
                                      .expected_event_sequence_     = 3,
                                      .expected_control_generation_ = 0,
                                      .event_id_                    = std::format("019c0000-0000-7000-8005-{}", suffix),
                                      .correlation_id_              = run_id});
  INFO((admitted ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  return value;
}

auto answer_request(std::string request_id, const centurion::store::interaction& interaction, std::string answer)
    -> centurion::service::answer_interaction_request {
  centurion::service::answer_interaction_request request;
  request.set_request_id(std::move(request_id));
  request.set_console_session_id(console_id);
  request.set_interaction_id(interaction.id_);
  request.set_answer(std::move(answer));
  request.set_expected_run_sequence(4);
  return request;
}

} // namespace

TEST_CASE("interaction service pages safe selected-console projections with bound cursors", "[interaction][service][page]") {
  service_workspace workspace;
  auto              database = open_database(workspace.database_path());
  prepare(workspace.database_path(), database);
  const auto first  = seed(database, workspace.database_path(), "000000000010", centurion::store::interaction_type::approval, 0);
  const auto second = seed(database, workspace.database_path(), "000000000020", centurion::store::interaction_type::choice, 20);
  centurion::store::interaction_repository repository(database);
  centurion::store::console_repository     consoles(database);
  centurion::service::interaction_service  service(repository, consoles, [] { return at(100); });

  centurion::service::list_interactions_request request;
  request.set_console_session_id(console_id);
  request.mutable_page()->set_page_size(1);
  auto page = service.list(request, principal);
  REQUIRE(page.has_value());
  REQUIRE(page->interactions_size() == 1);
  CHECK(page->interactions(0).id() == first.id_);
  CHECK(page->interactions(0).requested_event_sequence() == 4U);
  CHECK_FALSE(page->page().next_page_token().empty());
  const auto first_token = page->page().next_page_token();

  request.mutable_page()->set_page_token(page->page().next_page_token());
  auto next = service.list(request, principal);
  REQUIRE(next.has_value());
  REQUIRE(next->interactions_size() == 1);
  CHECK(next->interactions(0).id() == second.id_);
  CHECK(next->interactions(0).options_size() == 2);
  CHECK(next->page().next_page_token().empty());

  request.mutable_page()->set_page_token(
      "ix1.019c0000-0000-7000-8000-000000000080.p.1770000000024.019c0000-0000-7000-8004-000000000020");
  auto beyond_end = service.list(request, principal);
  REQUIRE_FALSE(beyond_end.has_value());
  CHECK(beyond_end.error().code() == centurion::service::error_code::invalid_argument);

  request.mutable_page()->clear_page_token();
  auto foreign = service.list(request, "principal:foreign");
  REQUIRE_FALSE(foreign.has_value());
  CHECK(foreign.error().code() == centurion::service::error_code::not_found);
  request.set_console_session_id("019c0000-0000-7000-8000-000000009999");
  auto missing = service.list(request, principal);
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == centurion::service::error_code::not_found);
  CHECK(missing.error().message() == foreign.error().message());
  request.set_console_session_id(console_id);
  request.mutable_page()->set_page_token("ix1.invalid");
  auto malformed = service.list(request, principal);
  REQUIRE_FALSE(malformed.has_value());
  CHECK(malformed.error().code() == centurion::service::error_code::invalid_argument);
  request.mutable_page()->set_page_token(
      "ix1.019c0000-0000-7000-8000-000000000080.p.1770000000004.019c0000-0000-7000-8004-000000009999");
  auto missing_boundary = service.list(request, principal);
  REQUIRE_FALSE(missing_boundary.has_value());
  CHECK(missing_boundary.error().code() == centurion::service::error_code::invalid_argument);
  auto answered = service.answer(answer_request("019c0000-0000-7000-8000-000000000089", first, "approve"), principal);
  REQUIRE(answered.has_value());
  request.mutable_page()->set_page_token(first_token);
  auto stale_boundary = service.list(request, principal);
  REQUIRE_FALSE(stale_boundary.has_value());
  CHECK(stale_boundary.error().code() == centurion::service::error_code::invalid_argument);
  request.mutable_page()->clear_page_token();
  request.mutable_page()->set_page_size(101);
  auto oversized = service.list(request, principal);
  REQUIRE_FALSE(oversized.has_value());
  CHECK(oversized.error().code() == centurion::service::error_code::resource_exhausted);
}

TEST_CASE("interaction service answer replays after restart and validates frozen choices", "[interaction][service][answer]") {
  service_workspace workspace;
  auto              database = open_database(workspace.database_path());
  prepare(workspace.database_path(), database);
  const auto approval = seed(database, workspace.database_path(), "000000000030");
  const auto choice   = seed(database, workspace.database_path(), "000000000040", centurion::store::interaction_type::choice, 20);
  std::vector<std::pair<std::string, std::uint64_t>> releases;
  centurion::store::interaction_repository           repository(database);
  centurion::store::console_repository               consoles(database);
  centurion::service::interaction_service            service(repository, consoles, [] { return at(100); });
  auto request  = answer_request("019c0000-0000-7000-8000-000000000090", approval, "approve");
  auto answered = service.answer(request, principal);
  INFO((answered ? std::string_view{} : answered.error().message()));
  REQUIRE(answered.has_value());
  CHECK(answered->result().interaction().response() == "approve");
  CHECK(answered->result().run_released());
  CHECK(answered->result().run_event_sequence() == 5U);
  CHECK(releases.empty());

  centurion::service::interaction_service restarted(
      repository, consoles, [] { return at(101); },
      [&releases](std::string_view run_id, std::uint64_t sequence) { releases.emplace_back(run_id, sequence); });
  auto replayed = restarted.answer(request, principal);
  REQUIRE(replayed.has_value());
  CHECK(replayed->result().replayed());
  REQUIRE(releases.size() == 1U);
  CHECK(releases.back() == std::pair{approval.run_id_, std::uint64_t{5}});

  auto achieved_request = answer_request("019c0000-0000-7000-8000-000000000091", approval, "approve");
  achieved_request.clear_expected_run_sequence();
  auto achieved = restarted.answer(achieved_request, principal);
  REQUIRE(achieved.has_value());
  CHECK(achieved->result().achieved_state());
  CHECK_FALSE(achieved->result().run_released());
  REQUIRE(releases.size() == 2U);
  CHECK(releases.back() == std::pair{approval.run_id_, std::uint64_t{5}});

  auto achieved_replay = restarted.answer(achieved_request, principal);
  REQUIRE(achieved_replay.has_value());
  CHECK(achieved_replay->result().replayed());
  CHECK(achieved_replay->result().achieved_state());
  REQUIRE(releases.size() == 3U);
  CHECK(releases.back() == std::pair{approval.run_id_, std::uint64_t{5}});

  auto conflict_request = answer_request("019c0000-0000-7000-8000-000000000092", approval, "reject");
  auto conflict         = restarted.answer(conflict_request, principal);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::service::error_code::conflict);

  auto invalid_choice = answer_request("019c0000-0000-7000-8000-000000000093", choice, "green");
  auto invalid        = restarted.answer(invalid_choice, principal);
  REQUIRE_FALSE(invalid.has_value());
  CHECK(invalid.error().code() == centurion::service::error_code::invalid_argument);
  auto valid_choice = answer_request("019c0000-0000-7000-8000-000000000094", choice, "blue");
  auto selected     = restarted.answer(valid_choice, principal);
  REQUIRE(selected.has_value());
  CHECK(selected->result().interaction().response() == "blue");
}

TEST_CASE("failed interaction answer replay reauthorizes selected-console lineage", "[interaction][service][answer][auth]") {
  service_workspace workspace;
  auto              database = open_database(workspace.database_path());
  prepare(workspace.database_path(), database);
  const auto choice = seed(database, workspace.database_path(), "000000000045", centurion::store::interaction_type::choice);
  centurion::store::interaction_repository repository(database);
  centurion::store::console_repository     consoles(database);
  centurion::service::interaction_service  service(repository, consoles, [] { return at(100); });
  auto                                     request = answer_request("019c0000-0000-7000-8000-000000000145", choice, "green");

  auto failed = service.answer(request, principal);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == centurion::service::error_code::invalid_argument);
  const auto original_message = failed.error().message();

  execute(workspace.database_path(),
          std::format("UPDATE console_sessions SET owner_principal = 'principal:foreign' WHERE id = '{}';", console_id));
  auto hidden_replay = service.answer(request, principal);
  REQUIRE_FALSE(hidden_replay.has_value());
  CHECK(hidden_replay.error().code() == centurion::service::error_code::not_found);

  execute(workspace.database_path(),
          std::format("UPDATE console_sessions SET owner_principal = '{}' WHERE id = '{}';", principal, console_id));
  auto authorized_replay = service.answer(request, principal);
  REQUIRE_FALSE(authorized_replay.has_value());
  CHECK(authorized_replay.error().code() == centurion::service::error_code::invalid_argument);
  CHECK(authorized_replay.error().message() == original_message);
}

TEST_CASE("interaction answer rolls back every SQLite commit boundary and converges after restart",
          "[interaction][service][answer][fault-matrix][recovery]") {
  struct fault_case {
    std::string_view name_;
    std::string_view trigger_;
  };
  constexpr std::array faults{
      fault_case{"interaction response",
                 R"sql(CREATE TRIGGER fault_interaction_response BEFORE UPDATE ON interactions
                        WHEN NEW.status = 'answered'
                        BEGIN SELECT RAISE(ABORT, 'fault interaction response'); END)sql"},
      fault_case{"terminal event",
                 R"sql(CREATE TRIGGER fault_interaction_event BEFORE INSERT ON workflow_events
                        WHEN NEW.event_type = 'interaction.answered'
                        BEGIN SELECT RAISE(ABORT, 'fault interaction event'); END)sql"},
      fault_case{"run release",
                 R"sql(CREATE TRIGGER fault_interaction_release BEFORE UPDATE ON workflow_runs
                        WHEN OLD.status = 'waiting_user' AND NEW.status = 'runnable'
                        BEGIN SELECT RAISE(ABORT, 'fault interaction release'); END)sql"},
      fault_case{"ledger completion",
                 R"sql(CREATE TRIGGER fault_interaction_ledger BEFORE UPDATE ON rpc_requests
                        WHEN NEW.status = 'completed' AND NEW.response_type = 'centurion.store.InteractionAnswer'
                        BEGIN SELECT RAISE(ABORT, 'fault interaction ledger'); END)sql"},
  };

  for (const auto& fault : faults) {
    DYNAMIC_SECTION(fault.name_) {
      service_workspace workspace;
      auto              database = open_database(workspace.database_path());
      prepare(workspace.database_path(), database);
      const auto                               value = seed(database, workspace.database_path(), "000000000150");
      centurion::store::interaction_repository repository(database);
      centurion::store::console_repository     consoles(database);
      centurion::service::interaction_service  service(repository, consoles, [] { return at(100); });
      execute(workspace.database_path(), fault.trigger_);
      const auto request = answer_request("019c0000-0000-7000-8000-000000000151", value, "approve");

      auto failed = service.answer(request, principal);
      REQUIRE_FALSE(failed.has_value());
      CHECK(failed.error().code() == centurion::service::error_code::conflict);
      auto unchanged = repository.get(value.id_);
      REQUIRE(unchanged.has_value());
      REQUIRE(unchanged->has_value());
      CHECK((**unchanged).status_ == centurion::store::interaction_status::pending);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM workflow_events WHERE event_type = 'interaction.answered'") ==
            0);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM rpc_requests WHERE request_id = "
                                              "'019c0000-0000-7000-8000-000000000151'") == 0);
      CHECK(scalar(workspace.database_path(),
                   "SELECT count(*) FROM workflow_runs WHERE id = '019c0000-0000-7000-8000-000000000150' "
                   "AND status = 'waiting_user' AND last_event_sequence = 4") == 1);

      execute(workspace.database_path(),
              std::format("DROP TRIGGER fault_{}", fault.name_ == "interaction response" ? "interaction_response"
                                                   : fault.name_ == "terminal event"     ? "interaction_event"
                                                   : fault.name_ == "run release"        ? "interaction_release"
                                                                                         : "interaction_ledger"));
      REQUIRE(database.close().has_value());

      auto                                     restarted_database = open_database(workspace.database_path());
      centurion::store::interaction_repository restarted_repository(restarted_database);
      centurion::store::console_repository     restarted_consoles(restarted_database);
      centurion::service::interaction_service  restarted(restarted_repository, restarted_consoles, [] { return at(101); });
      auto                                     recovered = restarted.answer(request, principal);
      REQUIRE(recovered.has_value());
      CHECK(recovered->result().run_released());
      auto replayed = restarted.answer(request, principal);
      REQUIRE(replayed.has_value());
      CHECK(replayed->result().replayed());
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM workflow_events WHERE event_type = 'interaction.answered'") ==
            1);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM rpc_requests WHERE request_id = "
                                              "'019c0000-0000-7000-8000-000000000151' AND status = 'completed'") == 1);

      CHECK(execute_code(workspace.database_path(), "UPDATE interactions SET prompt = 'changed' WHERE id = "
                                                    "'019c0000-0000-7000-8004-000000000150'") == SQLITE_CONSTRAINT);
      CHECK(execute_code(workspace.database_path(),
                         "DELETE FROM interactions WHERE id = '019c0000-0000-7000-8004-000000000150'") == SQLITE_CONSTRAINT);
      CHECK(execute_code(workspace.database_path(),
                         "INSERT INTO workflow_events "
                         "(id, run_id, sequence, event_type, interaction_id, correlation_id, payload_json, created_at) VALUES "
                         "('019c0000-0000-7000-8000-000000000159', "
                         "'019c0000-0000-7000-8000-000000000150', 6, 'workflow.resumed', "
                         "'019c0000-0000-7000-8004-000000000150', "
                         "'019c0000-0000-7000-8000-000000000150', '{}', 102)") == SQLITE_CONSTRAINT);
    }
  }
}

TEST_CASE("production console interaction bridge repeats the postcommit workflow wake", "[interaction][service][bridge][wake]") {
  service_workspace workspace;
  auto              database = open_database(workspace.database_path());
  prepare(workspace.database_path(), database);
  const auto                                                value = seed(database, workspace.database_path(), "000000000046");
  const centurion::service::console_interaction_answer_call call{
      .principal_          = std::string(principal),
      .request_id_         = "019c0000-0000-7000-8000-000000000146",
      .console_session_id_ = std::string(console_id),
      .interaction_id_     = value.id_,
      .answer_             = "approve",
  };

  auto before_restart = centurion::service::make_console_interaction_operations(workspace.database_path());
  auto committed      = before_restart.answer_(call);
  REQUIRE(committed.has_value());
  CHECK(committed->run_released_);

  std::vector<std::pair<std::string, std::uint64_t>> wakes;
  auto                                               after_restart = centurion::service::make_console_interaction_operations(
      workspace.database_path(),
      [&wakes](std::string_view run_id, std::uint64_t sequence) { wakes.emplace_back(run_id, sequence); });
  auto replayed = after_restart.answer_(call);
  REQUIRE(replayed.has_value());
  CHECK(replayed->replayed_);
  REQUIRE(wakes.size() == 1U);
  CHECK(wakes.front() == std::pair{value.run_id_, std::uint64_t{5}});

  auto achieved_call        = call;
  achieved_call.request_id_ = "019c0000-0000-7000-8000-000000000147";
  auto achieved             = after_restart.answer_(achieved_call);
  REQUIRE(achieved.has_value());
  CHECK(achieved->achieved_state_);
  REQUIRE(wakes.size() == 2U);
  CHECK(wakes.back() == std::pair{value.run_id_, std::uint64_t{5}});
}

TEST_CASE("interaction service rejects malformed identities and bounded answers", "[interaction][service][validation]") {
  service_workspace workspace;
  auto              database = open_database(workspace.database_path());
  prepare(workspace.database_path(), database);
  const auto                               value = seed(database, workspace.database_path(), "000000000050");
  centurion::store::interaction_repository repository(database);
  centurion::store::console_repository     consoles(database);
  centurion::service::interaction_service  service(repository, consoles, [] { return at(100); });

  auto malformed = answer_request("not-a-request-id", value, "approve");
  auto invalid   = service.answer(malformed, principal);
  REQUIRE_FALSE(invalid.has_value());
  CHECK(invalid.error().code() == centurion::service::error_code::invalid_argument);
  auto empty = answer_request("019c0000-0000-7000-8000-000000000095", value, "");
  invalid    = service.answer(empty, principal);
  REQUIRE_FALSE(invalid.has_value());
  CHECK(invalid.error().code() == centurion::service::error_code::invalid_argument);
  auto oversized = answer_request("019c0000-0000-7000-8000-000000000096", value, std::string(16U * 1024U + 1U, 'x'));
  invalid        = service.answer(oversized, principal);
  REQUIRE_FALSE(invalid.has_value());
  CHECK(invalid.error().code() == centurion::service::error_code::resource_exhausted);
}

TEST_CASE("interaction service rejects expired and cancelled terminal rows", "[interaction][service][terminal]") {
  service_workspace workspace;
  auto              database = open_database(workspace.database_path());
  prepare(workspace.database_path(), database);
  const auto expired_value =
      seed(database, workspace.database_path(), "000000000060", centurion::store::interaction_type::approval, 40, true);
  const auto cancelled_value =
      seed(database, workspace.database_path(), "000000000070", centurion::store::interaction_type::approval, 60);
  centurion::store::interaction_repository repository(database);
  auto expired = repository.expire_due(at(45), 10, [](const centurion::store::interaction&, std::string_view) {
    return std::expected<std::string, centurion::store::error>{"019c0000-0000-7000-8000-000000000061"};
  });
  REQUIRE(expired.has_value());
  REQUIRE(expired->size() == 1U);

  centurion::store::run_control_repository controls(database);
  std::uint64_t                            event = 80;
  auto cancelled = controls.control({.operation_               = centurion::store::run_control_operation::cancel,
                                     .console_session_id_      = std::string(console_id),
                                     .run_id_                  = cancelled_value.run_id_,
                                     .expected_event_sequence_ = 4,
                                     .correlation_id_          = cancelled_value.run_id_,
                                     .reason_                  = "operator cancelled",
                                     .requested_at_            = at(70),
                                     .rpc_request_             = {.principal_      = std::string(principal),
                                                                  .request_id_     = "019c0000-0000-7000-8000-000000000097",
                                                                  .api_version_    = "centurion.v1",
                                                                  .service_        = "centurion.v1.RunService",
                                                                  .method_         = "CancelRun",
                                                                  .request_sha256_ = std::string(64, 'd')},
                                     .event_factory_ = [&event](std::string_view, std::string_view,
                                                                std::optional<std::string_view>, std::uint64_t, std::uint64_t) {
                                       ++event;
                                       return std::expected<centurion::store::run_control_event_values, centurion::store::error>{
                                           {.id_ = std::format("019c0000-0000-7000-8000-{:012x}", event), .payload_json_ = "{}"}};
                                     }});
  REQUIRE(cancelled.has_value());

  centurion::store::console_repository    consoles(database);
  centurion::service::interaction_service service(repository, consoles, [] { return at(100); });
  auto                                    expired_answer =
      service.answer(answer_request("019c0000-0000-7000-8000-000000000098", expired_value, "approve"), principal);
  REQUIRE_FALSE(expired_answer.has_value());
  CHECK(expired_answer.error().code() == centurion::service::error_code::failed_precondition);
  auto cancelled_answer =
      service.answer(answer_request("019c0000-0000-7000-8000-000000000099", cancelled_value, "approve"), principal);
  REQUIRE_FALSE(cancelled_answer.has_value());
  CHECK(cancelled_answer.error().code() == centurion::service::error_code::failed_precondition);
}

TEST_CASE("concurrent interaction answers converge to release and achieved state", "[interaction][service][race]") {
  service_workspace workspace;
  auto              setup = open_database(workspace.database_path());
  prepare(workspace.database_path(), setup);
  const auto value           = seed(setup, workspace.database_path(), "000000000100");
  auto       first_database  = centurion::store::database::open({.path_ = workspace.database_path(), .create_ = false});
  auto       second_database = centurion::store::database::open({.path_ = workspace.database_path(), .create_ = false});
  REQUIRE(first_database.has_value());
  REQUIRE(second_database.has_value());
  centurion::store::interaction_repository first_repository(*first_database);
  centurion::store::interaction_repository second_repository(*second_database);
  centurion::store::console_repository     first_consoles(*first_database);
  centurion::store::console_repository     second_consoles(*second_database);
  centurion::service::interaction_service  first(first_repository, first_consoles, [] { return at(100); });
  centurion::service::interaction_service  second(second_repository, second_consoles, [] { return at(101); });
  using outcome = std::expected<centurion::service::answer_interaction_response, centurion::service::error>;
  std::array<std::optional<outcome>, 2> outcomes;
  std::barrier                          start(3);
  std::jthread                          first_thread([&] {
    start.arrive_and_wait();
    outcomes[0] = first.answer(answer_request("019c0000-0000-7000-8000-000000000110", value, "approve"), principal);
  });
  std::jthread                          second_thread([&] {
    start.arrive_and_wait();
    outcomes[1] = second.answer(answer_request("019c0000-0000-7000-8000-000000000111", value, "approve"), principal);
  });
  start.arrive_and_wait();
  first_thread.join();
  second_thread.join();
  REQUIRE(outcomes[0].has_value());
  REQUIRE(outcomes[1].has_value());
  REQUIRE((*outcomes[0]).has_value());
  REQUIRE((*outcomes[1]).has_value());
  CHECK(((*outcomes[0])->result().run_released() ? 1 : 0) + ((*outcomes[1])->result().run_released() ? 1 : 0) == 1);
  CHECK(((*outcomes[0])->result().achieved_state() ? 1 : 0) + ((*outcomes[1])->result().achieved_state() ? 1 : 0) == 1);
}

TEST_CASE("interaction answer and expiry race commits exactly one terminal outcome", "[interaction][service][race][expiry]") {
  service_workspace workspace;
  auto              setup = open_database(workspace.database_path());
  prepare(workspace.database_path(), setup);
  const auto value =
      seed(setup, workspace.database_path(), "000000000160", centurion::store::interaction_type::approval, 40, true);
  auto answer_database = centurion::store::database::open({.path_ = workspace.database_path(), .create_ = false});
  auto expiry_database = centurion::store::database::open({.path_ = workspace.database_path(), .create_ = false});
  REQUIRE(answer_database.has_value());
  REQUIRE(expiry_database.has_value());
  centurion::store::interaction_repository answer_repository(*answer_database);
  centurion::store::interaction_repository expiry_repository(*expiry_database);
  centurion::store::console_repository     consoles(*answer_database);
  centurion::service::interaction_service  service(answer_repository, consoles, [] { return at(45); });
  using answer_outcome = std::expected<centurion::service::answer_interaction_response, centurion::service::error>;
  using expiry_outcome = std::expected<std::vector<centurion::store::interaction>, centurion::store::error>;
  std::optional<answer_outcome> answer;
  std::optional<expiry_outcome> expiry;
  std::barrier                  start(3);
  std::jthread                  answer_thread([&] {
    start.arrive_and_wait();
    answer = service.answer(answer_request("019c0000-0000-7000-8000-000000000161", value, "approve"), principal);
  });
  std::jthread                  expiry_thread([&] {
    start.arrive_and_wait();
    expiry = expiry_repository.expire_due(at(45), 10, [](const centurion::store::interaction&, std::string_view) {
      return std::expected<std::string, centurion::store::error>{"019c0000-0000-7000-8000-000000000162"};
    });
  });
  start.arrive_and_wait();
  answer_thread.join();
  expiry_thread.join();

  REQUIRE(answer.has_value());
  REQUIRE(expiry.has_value());
  REQUIRE(expiry->has_value());
  const auto answer_won = answer->has_value();
  const auto expiry_won = !expiry->value().empty();
  CHECK(answer_won != expiry_won);
  if (!answer_won) {
    CHECK(answer->error().code() == centurion::service::error_code::failed_precondition);
  }
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM interactions WHERE id = '019c0000-0000-7000-8004-000000000160' "
                                          "AND status IN ('answered', 'expired') AND terminal_event_sequence = 5") == 1);
  CHECK(scalar(workspace.database_path(),
               "SELECT count(*) FROM workflow_events WHERE run_id = '019c0000-0000-7000-8000-000000000160' "
               "AND event_type IN ('interaction.answered', 'interaction.expired')") == 1);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM workflow_runs WHERE id = '019c0000-0000-7000-8000-000000000160' "
                                          "AND status = 'runnable' AND last_event_sequence = 5") == 1);
}
