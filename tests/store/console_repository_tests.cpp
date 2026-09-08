/**
 * @file
 * @brief Verifies durable console sessions, entries, commands, and links.
 *
 * The suite exercises ownership, sequence ordering, request replay, session lifecycle, run associations, snapshots, and
 * bounded pagination used by ConsoleService.
 */
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-console-repository-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto at(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'760'000'000'000 + offset));
}

auto open_and_migrate(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open({.path_ = path});
  INFO((database ? std::string_view{} : database.error().message()));
  REQUIRE(database.has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(*database);
  INFO((applied ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  return std::move(*database);
}

auto execute_raw_sql(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message = nullptr;
  const auto result  = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? std::string_view{} : std::string_view(message)));
  sqlite3_free(message);
  REQUIRE(result == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

auto table_rows(const std::filesystem::path& path, std::string_view table) -> std::int64_t {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement = nullptr;
  const auto    query     = std::format("SELECT count(*) FROM {}", table);
  REQUIRE(sqlite3_prepare_v2(connection, query.c_str(), -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto count = sqlite3_column_int64(statement, 0);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return count;
}

class sqlite_trigger_fault {
  std::filesystem::path _path;
  std::string           _name;
  bool                  _armed{true};

public:
  sqlite_trigger_fault(std::filesystem::path path, std::string name, std::string_view trigger_sql)
      : _path(std::move(path)), _name(std::move(name)) {
    execute_raw_sql(_path, trigger_sql);
  }

  ~sqlite_trigger_fault() {
    if (_armed) {
      execute_raw_sql(_path, std::format("DROP TRIGGER {}", _name));
    }
  }

  sqlite_trigger_fault(const sqlite_trigger_fault&)                    = delete;
  auto operator=(const sqlite_trigger_fault&) -> sqlite_trigger_fault& = delete;

  auto disarm() -> void {
    execute_raw_sql(_path, std::format("DROP TRIGGER {}", _name));
    _armed = false;
  }
};

auto definition(bool retained_v1 = false) -> centurion::store::workflow_definition {
  return centurion::store::workflow_definition{
      .id_                    = std::string(retained_v1 ? centurion::store::interactive_chat_workflow_v1_definition_id
                                                        : centurion::store::interactive_chat_workflow_definition_id),
      .name_                  = std::string(centurion::store::interactive_chat_workflow_name),
      .version_               = retained_v1 ? centurion::store::interactive_chat_workflow_v1_version
                                            : centurion::store::interactive_chat_workflow_version,
      .source_                = std::string(centurion::store::interactive_chat_workflow_source),
      .source_sha256_         = std::string(centurion::store::interactive_chat_workflow_source_sha256),
      .lua_version_           = "5.5",
      .engine_version_        = "lua-durable-v1",
      .capabilities_json_     = std::string(centurion::store::interactive_chat_workflow_capabilities),
      .default_policy_json_   = std::string(retained_v1 ? centurion::store::interactive_chat_workflow_v1_default_policy
                                                        : centurion::store::interactive_chat_workflow_default_policy),
      .origin_                = centurion::store::workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = at(),
  };
}

auto identity(std::string request_id, char hash = 'a') -> centurion::store::rpc_request_identity {
  return centurion::store::rpc_request_identity{
      .principal_      = "principal:alice",
      .request_id_     = std::move(request_id),
      .api_version_    = "centurion.v1",
      .service_        = "centurion.v1.ConsoleService",
      .method_         = "SubmitConsoleInput",
      .request_sha256_ = std::string(64, hash),
  };
}

auto run(std::string id, std::string event_id, std::string correlation_id, std::int64_t offset, bool retained_v1 = false)
    -> centurion::store::new_workflow_run {
  return centurion::store::new_workflow_run{
      .id_                    = std::move(id),
      .definition_id_         = std::string(retained_v1 ? centurion::store::interactive_chat_workflow_v1_definition_id
                                                        : centurion::store::interactive_chat_workflow_definition_id),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = R"json({"input":"hello"})json",
      .policy_snapshot_json_ =
          R"json({"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json",
      .budget_snapshot_json_ =
          R"json({"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000})json",
      .auto_resume_          = true,
      .event_id_             = std::move(event_id),
      .correlation_id_       = std::move(correlation_id),
      .started_payload_json_ = R"json({"schema_version":1})json",
      .created_at_           = at(offset),
  };
}

auto admission(std::string entry_id, std::string turn_id, std::string run_id, std::string event_id, std::string correlation_id,
               std::int64_t offset, bool retained_v1 = false) -> centurion::store::console_turn_admission {
  return centurion::store::console_turn_admission{
      .principal_ = "principal:alice",
      .input_entry_ =
          {
              .id_                 = std::move(entry_id),
              .console_session_id_ = "01990000-0000-7000-8000-000000000010",
              .kind_               = centurion::store::console_entry_kind::user_input,
              .commit_key_         = std::nullopt,
              .content_json_       = R"json({"text":"hello"})json",
              .created_at_         = at(offset),
          },
      .turn_id_                    = std::move(turn_id),
      .response_commit_key_        = std::format("response:{}", offset),
      .terminal_notice_commit_key_ = std::format("notice:{}", offset),
      .run_                        = run(std::move(run_id), std::move(event_id), std::move(correlation_id), offset, retained_v1),
  };
}

auto create_session(centurion::store::console_repository& repository) -> void {
  auto created = repository.create_session({
      .id_              = "01990000-0000-7000-8000-000000000010",
      .owner_principal_ = "principal:alice",
      .title_           = "Console",
      .created_at_      = at(1),
  });
  INFO((created ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
}

auto transition(std::string run_id, centurion::store::run_status from, std::uint64_t sequence, centurion::store::run_status to,
                std::string event_id, std::int64_t offset) -> centurion::store::run_transition {
  return centurion::store::run_transition{
      .run_id_            = std::move(run_id),
      .expected_status_   = from,
      .expected_sequence_ = sequence,
      .target_status_     = to,
      .result_json_       = std::nullopt,
      .error_json_ =
          to == centurion::store::run_status::failed ? std::optional<std::string>(R"json({"code":"failed"})json") : std::nullopt,
      .event_id_           = std::move(event_id),
      .event_type_         = "workflow.state_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = "01990000-0000-7000-8000-000000000103",
      .payload_json_       = "{}",
      .created_at_         = at(offset),
  };
}

auto schedule_agent_activity(centurion::store::workflow_repository& workflows, centurion::store::activity_repository& activities,
                             std::string_view run_id) -> void {
  auto runnable =
      workflows.transition_run(transition(std::string(run_id), centurion::store::run_status::pending, 1,
                                          centurion::store::run_status::runnable, "01990000-0000-7000-8000-000000000060", 20));
  REQUIRE(runnable.has_value());
  auto running =
      workflows.transition_run(transition(std::string(run_id), centurion::store::run_status::runnable, 2,
                                          centurion::store::run_status::running, "01990000-0000-7000-8000-000000000061", 21));
  REQUIRE(running.has_value());
  auto scheduled = activities.schedule({
      .id_                         = "01990000-0000-7000-8000-000000000070",
      .run_id_                     = std::string(run_id),
      .command_key_                = "interactive.chat.turn.agent",
      .activity_type_              = "agent.run",
      .effect_                     = centurion::store::activity_effect::reconcilable,
      .idempotency_key_            = "agent-context-test",
      .reconciliation_policy_json_ = R"json({"strategy":"provider"})json",
      .late_result_policy_json_    = R"json({"accept":false})json",
      .input_json_                 = R"json({"turn_id":"01990000-0000-7000-8000-000000000040"})json",
      .input_sha256_               = std::string(64, 'c'),
      .retry_policy_json_          = R"json({"max_attempts":1})json",
      .timeout_at_                 = std::nullopt,
      .expected_run_status_        = centurion::store::run_status::running,
      .expected_run_sequence_      = 3,
      .event_id_                   = "01990000-0000-7000-8000-000000000062",
      .correlation_id_             = "01990000-0000-7000-8000-000000000052",
      .event_payload_json_         = R"json({"schema_version":1})json",
      .created_at_                 = at(22),
  });
  INFO((scheduled ? std::string_view{} : scheduled.error().message()));
  REQUIRE(scheduled.has_value());
}

struct response_activity_fixture {
  centurion::store::activity_claim response_claim_;
  std::string                      agent_activity_id_;
  std::string                      model_effect_id_;
  std::string                      result_json_;
};

struct agent_checkpoint_fixture {
  centurion::store::activity_claim agent_claim_;
  std::string                      result_json_;
};

auto context_request(std::size_t maximum_entries = 8U) -> centurion::store::prepare_agent_context_request;

auto seed_agent_result_checkpoint(centurion::store::workflow_repository& workflows,
                                  centurion::store::activity_repository& activities,
                                  centurion::store::console_repository& repository, std::string_view run_id,
                                  std::string_view turn_id, std::string_view response_key) -> agent_checkpoint_fixture {
  schedule_agent_activity(workflows, activities, run_id);
  auto agent_claim = activities.claim_next({.worker_id_        = "agent-worker",
                                            .attempt_id_       = "01990000-0000-7000-8000-000000000071",
                                            .now_              = at(23),
                                            .lease_expires_at_ = at(123)});
  REQUIRE(agent_claim.has_value());
  REQUIRE(agent_claim->has_value());
  const auto result_json = std::format(
      R"json({{"agent_activity_id":"{}","agent_session_id":"01990000-0000-7000-8000-000000000082","console_session_id":"01990000-0000-7000-8000-000000000010","model_effect":{{"attempt_id":"01990000-0000-7000-8000-000000000087","content":{{"text":"final answer"}},"content_sha256":"9c78350670483f4a79b6215d781f8f7f96c3bd05dae8f7c1c25f4c905168d18c","final":true,"record_id":"01990000-0000-7000-8000-000000000072","status":"response_complete"}},"response_commit_key":"{}","run_id":"{}","schema_version":1,"turn_id":"{}"}})json",
      (**agent_claim).activity_.id_, response_key, run_id, turn_id);
  auto context = repository.prepare_agent_context(context_request());
  REQUIRE(context.has_value());
  auto session = repository.start_agent_session({
      .id_                     = "01990000-0000-7000-8000-000000000082",
      .activity_id_            = (**agent_claim).activity_.id_,
      .context_snapshot_id_    = context->snapshot_.id_,
      .model_profile_          = context->snapshot_.model_profile_,
      .maximum_model_attempts_ = 2,
      .maximum_model_tokens_   = 1024,
      .started_at_             = at(23),
  });
  REQUIRE(session.has_value());
  auto failed_attempt = repository.start_model_attempt({
      .attempt_id_          = "01990000-0000-7000-8000-000000000083",
      .dispatch_effect_id_  = "01990000-0000-7000-8000-000000000081",
      .session_id_          = session->id_,
      .provider_            = "fixture-provider",
      .model_               = "fixture-model",
      .endpoint_adapter_    = "fixture-v1",
      .routing_reason_      = centurion::store::model_routing_reason::initial,
      .provider_request_id_ = "fixture-request",
      .started_at_          = at(23),
  });
  REQUIRE(failed_attempt.has_value());
  REQUIRE(repository
              .finish_model_attempt({
                  .effect_ = {.id_                  = "01990000-0000-7000-8000-000000000085",
                              .attempt_id_          = failed_attempt->id_,
                              .ordinal_             = 2,
                              .kind_                = centurion::store::model_effect_kind::request_failed,
                              .provider_request_id_ = "fixture-request",
                              .content_sha256_      = std::nullopt,
                              .finish_reason_       = std::nullopt,
                              .failure_class_       = "unavailable",
                              .created_at_          = at(23)},
                  .usage_  = {.id_            = "01990000-0000-7000-8000-000000000086",
                              .attempt_id_    = failed_attempt->id_,
                              .effect_id_     = "01990000-0000-7000-8000-000000000085",
                              .input_tokens_  = 1,
                              .output_tokens_ = 0,
                              .cached_tokens_ = 0,
                              .latency_ms_    = 1,
                              .created_at_    = at(23)},
              })
              .has_value());
  auto model_attempt = repository.start_model_attempt({
      .attempt_id_          = "01990000-0000-7000-8000-000000000087",
      .dispatch_effect_id_  = "01990000-0000-7000-8000-000000000088",
      .session_id_          = session->id_,
      .provider_            = "fixture-provider",
      .model_               = "fixture-model",
      .endpoint_adapter_    = "fixture-v1",
      .routing_reason_      = centurion::store::model_routing_reason::retry,
      .provider_request_id_ = "fixture-request-2",
      .started_at_          = at(24),
  });
  REQUIRE(model_attempt.has_value());
  constexpr auto content_sha256 = "9c78350670483f4a79b6215d781f8f7f96c3bd05dae8f7c1c25f4c905168d18c";
  auto           finished_attempt =
      repository.finish_model_attempt({.effect_ = {.id_                  = "01990000-0000-7000-8000-000000000072",
                                                   .attempt_id_          = model_attempt->id_,
                                                   .ordinal_             = 2,
                                                   .kind_                = centurion::store::model_effect_kind::response_complete,
                                                   .provider_request_id_ = "fixture-request-2",
                                                   .content_sha256_      = std::string(content_sha256),
                                                   .finish_reason_       = "stop",
                                                   .failure_class_       = std::nullopt,
                                                   .created_at_          = at(24)},
                                       .usage_  = {.id_            = "01990000-0000-7000-8000-000000000084",
                                                   .attempt_id_    = model_attempt->id_,
                                                   .effect_id_     = "01990000-0000-7000-8000-000000000072",
                                                   .input_tokens_  = 10,
                                                   .output_tokens_ = 4,
                                                   .cached_tokens_ = 0,
                                                   .latency_ms_    = 1,
                                                   .created_at_    = at(24)}},
                                      result_json);
  REQUIRE(finished_attempt.has_value());
  REQUIRE(repository.finish_agent_session(session->id_, centurion::store::agent_session_status::completed, std::nullopt, at(24))
              .has_value());
  return {.agent_claim_ = std::move(**agent_claim), .result_json_ = result_json};
}

auto seed_completed_agent_and_claim_response(centurion::store::workflow_repository& workflows,
                                             centurion::store::activity_repository& activities,
                                             centurion::store::console_repository& repository, std::string_view run_id,
                                             std::string_view turn_id, std::string_view response_key)
    -> response_activity_fixture {
  auto checkpoint = seed_agent_result_checkpoint(workflows, activities, repository, run_id, turn_id, response_key);
  REQUIRE(activities
              .complete({.activity_id_        = checkpoint.agent_claim_.activity_.id_,
                         .attempt_id_         = checkpoint.agent_claim_.attempt_.id_,
                         .worker_id_          = checkpoint.agent_claim_.attempt_.worker_id_,
                         .lease_generation_   = checkpoint.agent_claim_.activity_.lease_generation_,
                         .result_json_        = checkpoint.result_json_,
                         .event_id_           = "01990000-0000-7000-8000-000000000073",
                         .correlation_id_     = std::string(run_id),
                         .event_payload_json_ = R"json({"schema_version":1})json",
                         .completed_at_       = at(24)})
              .has_value());
  auto current = workflows.run(run_id);
  REQUIRE(current.has_value());
  REQUIRE(current->has_value());
  auto running = workflows.transition_run(transition(std::string(run_id), centurion::store::run_status::runnable,
                                                     (**current).last_event_sequence_, centurion::store::run_status::running,
                                                     "01990000-0000-7000-8000-000000000074", 25));
  REQUIRE(running.has_value());
  auto scheduled = activities.schedule({
      .id_                         = "01990000-0000-7000-8000-000000000075",
      .run_id_                     = std::string(run_id),
      .command_key_                = "interactive.chat.turn.response",
      .activity_type_              = "console.response.commit",
      .effect_                     = centurion::store::activity_effect::pure,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = checkpoint.result_json_,
      .input_sha256_               = std::string(64, 'e'),
      .retry_policy_json_          = R"json({"max_attempts":1})json",
      .timeout_at_                 = std::nullopt,
      .expected_run_status_        = centurion::store::run_status::running,
      .expected_run_sequence_      = running->last_event_sequence_,
      .event_id_                   = "01990000-0000-7000-8000-000000000076",
      .correlation_id_             = std::string(run_id),
      .event_payload_json_         = R"json({"schema_version":1})json",
      .created_at_                 = at(26),
  });
  REQUIRE(scheduled.has_value());
  auto response_claim = activities.claim_next({.worker_id_        = "response-worker",
                                               .attempt_id_       = "01990000-0000-7000-8000-000000000077",
                                               .now_              = at(27),
                                               .lease_expires_at_ = at(127)});
  REQUIRE(response_claim.has_value());
  REQUIRE(response_claim->has_value());
  return {.response_claim_    = std::move(**response_claim),
          .agent_activity_id_ = checkpoint.agent_claim_.activity_.id_,
          .model_effect_id_   = "01990000-0000-7000-8000-000000000072",
          .result_json_       = std::move(checkpoint.result_json_)};
}

auto context_request(std::size_t maximum_entries) -> centurion::store::prepare_agent_context_request {
  return centurion::store::prepare_agent_context_request{
      .snapshot_id_        = "01990000-0000-7000-8000-000000000080",
      .context_kind_       = centurion::store::agent_context_kind::interactive_turn,
      .principal_          = "principal:alice",
      .console_session_id_ = "01990000-0000-7000-8000-000000000010",
      .turn_id_            = "01990000-0000-7000-8000-000000000040",
      .activity_id_        = "01990000-0000-7000-8000-000000000070",
      .model_profile_      = "interactive.chat.default",
      .compiler_name_      = "console-history",
      .compiler_version_   = "1",
      .tokenizer_version_  = "utf8-bytes-ceil-div-4-v1",
      .limits_             = {.maximum_entries_ = maximum_entries, .maximum_bytes_ = 65536U, .maximum_tokens_ = 16384U},
      .created_at_         = at(23),
  };
}

auto seed_context_snapshot(const std::filesystem::path& path, bool retained_v1 = false) -> void {
  auto                                  database = open_and_migrate(path);
  centurion::store::workflow_repository workflows(database);
  centurion::store::activity_repository activities(database);
  centurion::store::console_repository  repository(database);
  REQUIRE(workflows.insert_definition(definition(retained_v1)).has_value());
  create_session(repository);
  auto admitted = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                            "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                            "01990000-0000-7000-8000-000000000052", 10, retained_v1);
  REQUIRE(repository.admit_turn(admitted, identity("01990000-0000-7000-8000-000000000090")).has_value());
  schedule_agent_activity(workflows, activities, admitted.run_.id_);
  REQUIRE(repository.prepare_agent_context(context_request()).has_value());
}

auto workspace_registration() -> centurion::store::workspace_registration {
  return centurion::store::workspace_registration{
      .id_                    = "01990000-0000-7000-8000-000000000200",
      .grant_id_              = "01990000-0000-7000-8000-000000000201",
      .workspace_key_         = "registered:agent-admission",
      .display_name_          = "Agent admission workspace",
      .canonical_host_path_   = "/tmp/centurion-agent-admission",
      .canonical_daemon_path_ = "/workspaces/01990000-0000-7000-8000-000000000200",
      .mount_mode_            = centurion::store::workspace_mount_mode::read_write,
      .registration_mode_     = centurion::store::workspace_registration_mode::host_native,
      .owner_principal_       = "principal:alice",
      .created_at_            = at(20),
  };
}

auto agent_admission_request(bool generalized = true) -> centurion::store::new_agent_admission {
  constexpr std::string_view budget =
      R"json({"maximum_attempts":3,"maximum_fallbacks":0,"maximum_tokens":1000,"maximum_tool_calls":8,"maximum_wall_time_ms":120000})json";
  return centurion::store::new_agent_admission{
      .session_          = {.id_                     = "01990000-0000-7000-8000-000000000081",
                            .activity_id_            = "01990000-0000-7000-8000-000000000070",
                            .context_snapshot_id_    = "01990000-0000-7000-8000-000000000080",
                            .model_profile_          = "interactive.chat.default",
                            .maximum_model_attempts_ = 3,
                            .maximum_model_tokens_   = 1000,
                            .started_at_             = at(24)},
      .principal_        = "principal:alice",
      .tool_snapshot_id_ = "01990000-0000-7000-8000-000000000082",
      .tool_limits_      = {},
      .generalized_turn_ = generalized ? std::optional<centurion::store::new_generalized_agent_turn_admission>{{
                                             .turn_id_                = "01990000-0000-7000-8000-000000000083",
                                             .initial_checkpoint_id_  = "01990000-0000-7000-8000-000000000084",
                                             .console_turn_id_        = "01990000-0000-7000-8000-000000000040",
                                             .routing_authority_json_ = R"json({"candidates":[],"mode":"automatic"})json",
                                             .budget_json_            = std::string(budget),
                                             .budget_sha256_ = "3f9fa36ca0463a28eeb615a78a34ec13c7ba4ae1e98909f6c9138860b33024fb",
                                             .deadline_at_   = at(120024),
                                         }}
                                       : std::nullopt,
  };
}

auto select_agent_workspace(const std::filesystem::path& path) -> void {
  execute_raw_sql(path, R"sql(
INSERT INTO console_session_workspaces
  (console_session_id, workspace_id, workspace_revision, workspace_grant_id, grant_revision,
   selected_at, updated_at)
VALUES
  ('01990000-0000-7000-8000-000000000010', '01990000-0000-7000-8000-000000000200', 1,
   '01990000-0000-7000-8000-000000000201', 1, 1760000000022, 1760000000022)
)sql");
}

auto execute_raw(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open(path.c_str(), &connection) == SQLITE_OK);
  char*      message = nullptr;
  const auto result  = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO(std::string(message == nullptr ? "" : message));
  REQUIRE(result == SQLITE_OK);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

} // namespace

TEST_CASE("workflow-owned interactive agent admission freezes the selected exact read tool and lowered limits",
          "[store][console][agent][tool-admission]") {
  workspace test;
  seed_context_snapshot(test.database_path());
  auto                                       database = open_and_migrate(test.database_path());
  centurion::store::tool_registry_repository tools(database);
  centurion::store::workspace_repository     workspaces(database);
  centurion::store::console_repository       repository(database);
  REQUIRE(tools.reconcile(centurion::store::compiled_workspace_read_file_definition(at(24))).has_value());
  REQUIRE(workspaces.register_root(workspace_registration()).has_value());
  select_agent_workspace(test.database_path());

  auto request                                            = agent_admission_request();
  request.tool_limits_.maximum_read_bytes_                = 128U * 1024U;
  request.tool_limits_.maximum_sequential_calls_per_turn_ = 4U;
  auto admitted                                           = repository.admit_agent_session(request);
  INFO((admitted ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  CHECK(admitted->session_.run_id_ == "01990000-0000-7000-8000-000000000050");
  REQUIRE(admitted->generalized_turn_.has_value());
  CHECK(admitted->generalized_turn_->console_turn_id_ == "01990000-0000-7000-8000-000000000040");
  CHECK(admitted->generalized_turn_->budget_json_ == request.generalized_turn_->budget_json_);
  REQUIRE(admitted->tool_snapshot_.authority_.has_value());
  CHECK(admitted->tool_snapshot_.authority_->workspace_id_ == workspace_registration().id_);
  CHECK(admitted->tool_snapshot_.authority_->workspace_revision_ == 1U);
  CHECK(admitted->tool_snapshot_.authority_->workspace_grant_id_ == workspace_registration().grant_id_);
  CHECK(admitted->tool_snapshot_.authority_->grant_revision_ == 1U);
  CHECK(admitted->tool_snapshot_.limits_ == request.tool_limits_);
  REQUIRE(admitted->tool_snapshot_.entries_.size() == 1U);
  CHECK(admitted->tool_snapshot_.entries_[0].ordinal_ == 1U);
  CHECK(admitted->tool_snapshot_.entries_[0].tool_definition_id_ == centurion::store::workspace_read_file_definition_id);
  CHECK(admitted->tool_snapshot_.entries_[0].definition_sha256_ == centurion::store::workspace_read_file_definition_sha256);

  auto unavailable = workspaces.transition("principal:alice", workspace_registration().id_, 1U,
                                           centurion::store::workspace_status::unavailable, at(25));
  REQUIRE(unavailable.has_value());
  auto replayed = repository.admit_agent_session(request);
  REQUIRE(replayed.has_value());
  CHECK(replayed->tool_snapshot_.snapshot_sha256_ == admitted->tool_snapshot_.snapshot_sha256_);
  CHECK(replayed->tool_snapshot_.authority_ == admitted->tool_snapshot_.authority_);
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(test.database_path().c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  CHECK(sqlite3_exec(connection, "UPDATE agent_tool_snapshots SET limits_json = '{}'", nullptr, nullptr, nullptr) ==
        SQLITE_CONSTRAINT);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  CHECK(table_rows(test.database_path(), "agent_sessions") == 1);
  CHECK(table_rows(test.database_path(), "agent_tool_snapshots") == 1);
  CHECK(table_rows(test.database_path(), "agent_turns") == 1);
  CHECK(table_rows(test.database_path(), "agent_turn_checkpoints") == 1);

  auto                                    reopened = open_and_migrate(test.database_path());
  centurion::store::agent_turn_repository turns(reopened);
  auto                                    aggregate = turns.inspect("principal:alice", request.generalized_turn_->turn_id_);
  REQUIRE(aggregate.has_value());
  REQUIRE(aggregate->has_value());
  REQUIRE((**aggregate).checkpoints_.size() == 1U);
  CHECK((**aggregate).checkpoints_.front().context_references_ ==
        std::vector<std::string>{request.session_.context_snapshot_id_});
  CHECK((**aggregate).checkpoints_.front().remaining_budget_json_ == request.generalized_turn_->budget_json_);
  CHECK((**aggregate).checkpoints_.front().checkpoint_json_.contains(request.tool_snapshot_id_));
  CHECK((**aggregate).checkpoints_.front().checkpoint_json_.contains(request.generalized_turn_->routing_authority_json_));
}

TEST_CASE("retained chat version 1 freezes no tools despite selected workspace authority",
          "[store][console][agent][tool-admission][compatibility]") {
  workspace test;
  seed_context_snapshot(test.database_path(), true);
  auto                                       database = open_and_migrate(test.database_path());
  centurion::store::tool_registry_repository tools(database);
  centurion::store::workspace_repository     workspaces(database);
  centurion::store::console_repository       repository(database);
  REQUIRE(tools.reconcile(centurion::store::compiled_workspace_read_file_definition(at(24))).has_value());
  REQUIRE(workspaces.register_root(workspace_registration()).has_value());
  select_agent_workspace(test.database_path());

  auto admitted = repository.admit_agent_session(agent_admission_request(false));
  INFO((admitted ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  CHECK_FALSE(admitted->tool_snapshot_.authority_.has_value());
  CHECK(admitted->tool_snapshot_.entries_.empty());
  CHECK_FALSE(admitted->generalized_turn_.has_value());
  CHECK(table_rows(test.database_path(), "agent_turns") == 0);
}

TEST_CASE("agent admission freezes no tools without selection and fails closed on stale authority or limits",
          "[store][console][agent][tool-admission]") {
  workspace test;
  seed_context_snapshot(test.database_path());
  auto                                       database = open_and_migrate(test.database_path());
  centurion::store::tool_registry_repository tools(database);
  centurion::store::workspace_repository     workspaces(database);
  centurion::store::console_repository       repository(database);
  REQUIRE(tools.reconcile(centurion::store::compiled_workspace_read_file_definition(at(24))).has_value());

  SECTION("absent selection is an immutable zero-tool workflow admission") {
    const auto request  = agent_admission_request();
    auto       admitted = repository.admit_agent_session(request);
    REQUIRE(admitted.has_value());
    CHECK_FALSE(admitted->tool_snapshot_.authority_.has_value());
    CHECK(admitted->tool_snapshot_.entries_.empty());
    const auto empty_digest = admitted->tool_snapshot_.snapshot_sha256_;
    sqlite3*   connection   = nullptr;
    REQUIRE(sqlite3_open_v2(test.database_path().c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    char*      message = nullptr;
    const auto result  = sqlite3_exec(connection, R"sql(
INSERT INTO agent_tool_snapshot_entries (
  snapshot_id, ordinal, tool_definition_id, definition_sha256
) VALUES (
  '01990000-0000-7000-8000-000000000082', 1,
  '019e0000-0000-7000-8000-000000000001',
  '0f8c2b74f6bf751b40a81c8e1251b30004fe17d0c06f0fadcb671cbc28099874'
)
)sql",
                                      nullptr, nullptr, &message);
    CHECK(result == SQLITE_CONSTRAINT);
    REQUIRE(message != nullptr);
    CHECK(std::string_view(message) == "agent tool snapshot entry lacks exact authorized lineage");
    sqlite3_free(message);
    REQUIRE(sqlite3_close(connection) == SQLITE_OK);
    auto preserved = tools.snapshot_for_session(request.session_.id_);
    REQUIRE(preserved.has_value());
    REQUIRE(preserved->has_value());
    CHECK((**preserved).entries_.empty());
    CHECK((**preserved).snapshot_sha256_ == empty_digest);
    REQUIRE(repository.admit_agent_session(request).has_value());
  }

  SECTION("advanced workspace revision makes selected authority stale and rolls back the session") {
    REQUIRE(workspaces.register_root(workspace_registration()).has_value());
    select_agent_workspace(test.database_path());
    REQUIRE(workspaces
                .transition("principal:alice", workspace_registration().id_, 1U, centurion::store::workspace_status::unavailable,
                            at(23))
                .has_value());
    auto rejected = repository.admit_agent_session(agent_admission_request());
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == centurion::store::error_code::conflict);
    CHECK(table_rows(test.database_path(), "agent_sessions") == 0);
    CHECK(table_rows(test.database_path(), "agent_tool_snapshots") == 0);
  }

  SECTION("advanced revoked grant revision makes selected authority stale and rolls back the session") {
    REQUIRE(workspaces.register_root(workspace_registration()).has_value());
    select_agent_workspace(test.database_path());
    execute_raw_sql(test.database_path(), R"sql(
UPDATE workspace_grants
SET revision = 2, status = 'revoked', revoked_at = 1760000000023
WHERE id = '01990000-0000-7000-8000-000000000201'
)sql");
    auto rejected = repository.admit_agent_session(agent_admission_request());
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == centurion::store::error_code::conflict);
    CHECK(table_rows(test.database_path(), "agent_sessions") == 0);
  }

  SECTION("mismatched owner rolls back the session") {
    REQUIRE(workspaces.register_root(workspace_registration()).has_value());
    select_agent_workspace(test.database_path());
    execute_raw_sql(test.database_path(), R"sql(
UPDATE console_sessions SET owner_principal = 'principal:bob'
WHERE id = '01990000-0000-7000-8000-000000000010'
)sql");
    auto request       = agent_admission_request();
    request.principal_ = "principal:bob";
    auto rejected      = repository.admit_agent_session(request);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == centurion::store::error_code::conflict);
    CHECK(table_rows(test.database_path(), "agent_sessions") == 0);
    execute_raw_sql(test.database_path(), R"sql(
INSERT INTO agent_sessions (
  id, run_id, activity_id, context_snapshot_id, model_profile, status,
  maximum_model_attempts, maximum_model_tokens, started_at
) VALUES (
  '01990000-0000-7000-8000-000000000081', '01990000-0000-7000-8000-000000000050',
  '01990000-0000-7000-8000-000000000070', '01990000-0000-7000-8000-000000000080',
  'interactive.chat.default', 'running', 3, 1000, 1760000000024
)
)sql");
    sqlite3* connection = nullptr;
    REQUIRE(sqlite3_open_v2(test.database_path().c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    char*      message = nullptr;
    const auto result  = sqlite3_exec(connection, R"sql(
INSERT INTO agent_tool_snapshots (
  id, session_id, workspace_id, workspace_revision, workspace_grant_id,
  grant_revision, limits_json, snapshot_sha256, created_at
) VALUES (
  '01990000-0000-7000-8000-000000000082', '01990000-0000-7000-8000-000000000081',
  '01990000-0000-7000-8000-000000000200', 1, '01990000-0000-7000-8000-000000000201', 1,
  '{}', 'dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd', 1760000000024
)
)sql",
                                      nullptr, nullptr, &message);
    CHECK(result == SQLITE_CONSTRAINT);
    REQUIRE(message != nullptr);
    CHECK(std::string_view(message) == "agent tool snapshot context principal is not authorized");
    sqlite3_free(message);
    REQUIRE(sqlite3_close(connection) == SQLITE_OK);
    CHECK(table_rows(test.database_path(), "agent_tool_snapshots") == 0);
  }

  SECTION("limits above the compiled ceiling roll back the session") {
    auto request                             = agent_admission_request();
    request.tool_limits_.maximum_read_bytes_ = 256U * 1024U + 1U;
    auto rejected                            = repository.admit_agent_session(request);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == centurion::store::error_code::invalid_data);
    CHECK(table_rows(test.database_path(), "agent_sessions") == 0);
  }
}

TEST_CASE("generalized agent admission rolls back session and authorities when the checkpoint cannot commit",
          "[store][console][agent][generalized][atomic][SCN-1938]") {
  workspace test;
  seed_context_snapshot(test.database_path());
  auto                                       database = open_and_migrate(test.database_path());
  centurion::store::tool_registry_repository tools(database);
  centurion::store::console_repository       repository(database);
  REQUIRE(tools.reconcile(centurion::store::compiled_workspace_read_file_definition(at(24))).has_value());
  sqlite_trigger_fault fault(test.database_path(), "reject_generalized_checkpoint", R"sql(
CREATE TRIGGER reject_generalized_checkpoint
BEFORE INSERT ON agent_turn_checkpoints
BEGIN SELECT raise(abort, 'injected generalized checkpoint failure'); END
)sql");

  auto rejected = repository.admit_agent_session(agent_admission_request());
  REQUIRE_FALSE(rejected.has_value());
  CHECK(table_rows(test.database_path(), "agent_sessions") == 0);
  CHECK(table_rows(test.database_path(), "agent_tool_snapshots") == 0);
  CHECK(table_rows(test.database_path(), "agent_turns") == 0);
  CHECK(table_rows(test.database_path(), "agent_turn_checkpoints") == 0);
}

TEST_CASE("console lifecycle is principal scoped, gap free, and restart safe", "[store][console]") {
  workspace test;
  {
    auto                                 database = open_and_migrate(test.database_path());
    centurion::store::console_repository repository(database);
    create_session(repository);

    auto hidden = repository.session("principal:bob", "01990000-0000-7000-8000-000000000010");
    REQUIRE(hidden.has_value());
    CHECK_FALSE(hidden->has_value());

    for (const auto& [id, kind, offset] : std::array{
             std::tuple{std::string{"01990000-0000-7000-8000-000000000020"},
                        centurion::store::console_entry_kind::command_request, 2},
             std::tuple{std::string{"01990000-0000-7000-8000-000000000021"}, centurion::store::console_entry_kind::command_result,
                        3},
         }) {
      auto appended =
          repository.append_entry("principal:alice", {
                                                         .id_                 = id,
                                                         .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                                                         .kind_               = kind,
                                                         .commit_key_         = std::nullopt,
                                                         .content_json_       = "{}",
                                                         .created_at_         = at(offset),
                                                     });
      REQUIRE(appended.has_value());
      CHECK(appended->sequence_ == static_cast<std::uint64_t>(offset - 1));
    }
    auto page = repository.watch_page("principal:alice", "01990000-0000-7000-8000-000000000010", 0, 1);
    REQUIRE(page.has_value());
    CHECK(page->entries_.size() == 1);
    CHECK(page->has_more_);
    CHECK(page->entries_.front().sequence_ == 1);
  }
  {
    auto                                 database = open_and_migrate(test.database_path());
    centurion::store::console_repository repository(database);
    auto page = repository.watch_page("principal:alice", "01990000-0000-7000-8000-000000000010", 1, 10);
    REQUIRE(page.has_value());
    REQUIRE(page->entries_.size() == 1);
    CHECK(page->entries_.front().sequence_ == 2);
    CHECK(page->session_.last_entry_sequence_ == 2);
    auto invalid = repository.watch_page("principal:alice", "01990000-0000-7000-8000-000000000010", 3, 10);
    REQUIRE_FALSE(invalid.has_value());
    CHECK(invalid.error().code() == centurion::store::error_code::invalid_data);
  }
}

TEST_CASE("console-linked run queries are bounded ordered and lineage authorized", "[store][console][run-query]") {
  workspace                             test;
  auto                                  database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository workflows(database);
  centurion::store::console_repository  repository(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  create_session(repository);

  const auto first_run  = std::string{"01990000-0000-7000-8000-000000000050"};
  const auto second_run = std::string{"01990000-0000-7000-8000-000000000055"};
  REQUIRE(repository
              .admit_turn(admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040", first_run,
                                    "01990000-0000-7000-8000-000000000051", "01990000-0000-7000-8000-000000000052", 10),
                          identity("01990000-0000-7000-8000-000000000090"))
              .has_value());
  REQUIRE(repository
              .admit_workflow(
                  {.principal_     = "principal:alice",
                   .request_entry_ = {.id_                 = "01990000-0000-7000-8000-000000000031",
                                      .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                                      .kind_               = centurion::store::console_entry_kind::command_request,
                                      .commit_key_         = std::nullopt,
                                      .content_json_       = R"json({"text":"/workflow run"})json",
                                      .created_at_         = at(11)},
                   .result_entry_  = {.id_                 = "01990000-0000-7000-8000-000000000032",
                                      .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                                      .kind_               = centurion::store::console_entry_kind::command_result,
                                      .commit_key_         = std::nullopt,
                                      .content_json_       = R"json({"status":"ok"})json",
                                      .created_at_         = at(11)},
                   .run_ = run(second_run, "01990000-0000-7000-8000-000000000056", "01990000-0000-7000-8000-000000000057", 11)},
                  identity("01990000-0000-7000-8000-000000000091", 'b'))
              .has_value());

  auto first_page = repository.linked_runs_page("principal:alice", "01990000-0000-7000-8000-000000000010", std::nullopt, 1U);
  REQUIRE(first_page.has_value());
  REQUIRE(first_page->size() == 1U);
  CHECK(first_page->front().id_ == first_run);
  CHECK(first_page->front().definition_id_ == definition().id_);
  CHECK(first_page->front().status_ == centurion::store::run_status::pending);

  auto second_page =
      repository.linked_runs_page("principal:alice", "01990000-0000-7000-8000-000000000010", first_page->front().id_, 2U);
  REQUIRE(second_page.has_value());
  REQUIRE(second_page->size() == 1U);
  CHECK(second_page->front().id_ == second_run);
  auto exhausted = repository.linked_runs_page("principal:alice", "01990000-0000-7000-8000-000000000010", second_run, 1U);
  REQUIRE(exhausted.has_value());
  CHECK(exhausted->empty());

  auto shown = repository.linked_run("principal:alice", "01990000-0000-7000-8000-000000000010", first_run);
  REQUIRE(shown.has_value());
  REQUIRE(shown->has_value());
  for (const auto& [principal, console, run_id] : std::array{
           std::tuple{std::string_view{"principal:bob"}, std::string_view{"01990000-0000-7000-8000-000000000010"},
                      std::string_view{first_run}},
           std::tuple{std::string_view{"principal:alice"}, std::string_view{"01990000-0000-7000-8000-000000000099"},
                      std::string_view{first_run}},
           std::tuple{std::string_view{"principal:alice"}, std::string_view{"01990000-0000-7000-8000-000000000010"},
                      std::string_view{"01990000-0000-7000-8000-000000000099"}},
       }) {
    auto hidden = repository.linked_run(principal, console, run_id);
    REQUIRE(hidden.has_value());
    CHECK_FALSE(hidden->has_value());
  }

  // Run-scoped lineage: the same facts without the caller naming a console.
  auto owned_lineage = repository.run_lineage("principal:alice", first_run);
  REQUIRE(owned_lineage.has_value());
  CHECK(owned_lineage->linked_);
  CHECK(owned_lineage->owned_);
  auto foreign_lineage = repository.run_lineage("principal:bob", first_run);
  REQUIRE(foreign_lineage.has_value());
  CHECK(foreign_lineage->linked_);
  CHECK_FALSE(foreign_lineage->owned_);
  auto absent_lineage = repository.run_lineage("principal:alice", "01990000-0000-7000-8000-000000000099");
  REQUIRE(absent_lineage.has_value());
  CHECK_FALSE(absent_lineage->linked_);
  CHECK_FALSE(absent_lineage->owned_);

  auto foreign_cursor = repository.linked_runs_page("principal:bob", "01990000-0000-7000-8000-000000000010", first_run, 1U);
  REQUIRE_FALSE(foreign_cursor.has_value());
  CHECK(foreign_cursor.error().code() == centurion::store::error_code::invalid_data);
  CHECK_FALSE(repository.linked_runs_page("principal:alice", "01990000-0000-7000-8000-000000000010", std::nullopt, 0U));
  CHECK_FALSE(repository.linked_runs_page("principal:alice", "01990000-0000-7000-8000-000000000010", std::nullopt, 102U));
}

TEST_CASE("console entry persistence rejects oversized structured content before append", "[store][console][limits]") {
  workspace                            test;
  auto                                 database = open_and_migrate(test.database_path());
  centurion::store::console_repository repository(database);
  create_session(repository);
  const auto content  = std::format("{{\"text\":\"{}\"}}", std::string(128U * 1024U, 'x'));
  auto       appended = repository.append_entry("principal:alice", {.id_                 = "01990000-0000-7000-8000-000000000029",
                                                                    .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                                                                    .kind_ = centurion::store::console_entry_kind::daemon_notice,
                                                                    .commit_key_   = "oversized-content",
                                                                    .content_json_ = content,
                                                                    .created_at_   = at(3)});
  REQUIRE_FALSE(appended.has_value());
  CHECK(appended.error().code() == centurion::store::error_code::invalid_data);
  auto page = repository.watch_page("principal:alice", "01990000-0000-7000-8000-000000000010", 0, 10);
  REQUIRE(page.has_value());
  CHECK(page->entries_.empty());
  CHECK(page->session_.last_entry_sequence_ == 0);
}

TEST_CASE("agent context is authorized ordered bounded and restart replayable", "[store][console][agent-context]") {
  workspace   test;
  std::string snapshot_hash;
  {
    auto                                  database = open_and_migrate(test.database_path());
    centurion::store::workflow_repository workflows(database);
    centurion::store::activity_repository activities(database);
    centurion::store::console_repository  repository(database);
    REQUIRE(workflows.insert_definition(definition()).has_value());
    create_session(repository);
    REQUIRE(repository.agent_context_ready().has_value());
    REQUIRE(repository
                .append_entry("principal:alice",
                              {
                                  .id_                 = "01990000-0000-7000-8000-000000000020",
                                  .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                                  .kind_               = centurion::store::console_entry_kind::user_input,
                                  .commit_key_         = std::nullopt,
                                  .content_json_       = R"json({"text":"older user"})json",
                                  .created_at_         = at(2),
                              })
                .has_value());
    REQUIRE(repository
                .append_entry("principal:alice",
                              {
                                  .id_                 = "01990000-0000-7000-8000-000000000021",
                                  .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                                  .kind_               = centurion::store::console_entry_kind::assistant_output,
                                  .commit_key_         = "history-response",
                                  .content_json_       = R"json({"text":"older assistant"})json",
                                  .created_at_         = at(3),
                              })
                .has_value());
    auto admitted = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                              "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                              "01990000-0000-7000-8000-000000000052", 10);
    REQUIRE(repository.admit_turn(admitted, identity("01990000-0000-7000-8000-000000000090")).has_value());
    schedule_agent_activity(workflows, activities, admitted.run_.id_);

    auto unauthorized_request       = context_request();
    unauthorized_request.principal_ = "principal:bob";
    auto unauthorized               = repository.prepare_agent_context(unauthorized_request);
    REQUIRE_FALSE(unauthorized.has_value());
    CHECK(unauthorized.error().code() == centurion::store::error_code::not_found);

    auto prepared = repository.prepare_agent_context(context_request());
    INFO((prepared ? std::string_view{} : prepared.error().message()));
    REQUIRE(prepared.has_value());
    REQUIRE(prepared->entries_.size() == 3);
    CHECK(prepared->entries_[0].sequence_ == 1);
    CHECK(prepared->entries_[1].sequence_ == 2);
    CHECK(prepared->entries_[2].sequence_ == 3);
    CHECK_FALSE(prepared->snapshot_.truncated_);
    CHECK(prepared->rendered_context_json_.find("older user") != std::string::npos);
    snapshot_hash = prepared->snapshot_.snapshot_sha256_;

    auto changed_profile           = context_request();
    changed_profile.model_profile_ = "different.profile";
    auto rejected                  = repository.prepare_agent_context(changed_profile);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == centurion::store::error_code::conflict);
  }
  {
    auto                                 database = open_and_migrate(test.database_path());
    centurion::store::console_repository repository(database);
    auto                                 replay_request = context_request();
    replay_request.snapshot_id_                         = "01990000-0000-7000-8000-000000000081";
    replay_request.created_at_                          = at(99);
    auto replayed                                       = repository.prepare_agent_context(replay_request);
    INFO((replayed ? std::string_view{} : replayed.error().message()));
    REQUIRE(replayed.has_value());
    CHECK(replayed->snapshot_.id_ == "01990000-0000-7000-8000-000000000080");
    CHECK(replayed->snapshot_.snapshot_sha256_ == snapshot_hash);
    CHECK(replayed->entries_.size() == 3);
  }
}

TEST_CASE("agent context truncates a deterministic newest suffix", "[store][console][agent-context][limits]") {
  workspace                             test;
  auto                                  database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository workflows(database);
  centurion::store::activity_repository activities(database);
  centurion::store::console_repository  repository(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  create_session(repository);
  REQUIRE(repository
              .append_entry("principal:alice",
                            {
                                .id_                 = "01990000-0000-7000-8000-000000000020",
                                .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                                .kind_               = centurion::store::console_entry_kind::user_input,
                                .commit_key_         = std::nullopt,
                                .content_json_       = R"json({"text":"oldest"})json",
                                .created_at_         = at(2),
                            })
              .has_value());
  REQUIRE(repository
              .append_entry("principal:alice",
                            {
                                .id_                 = "01990000-0000-7000-8000-000000000021",
                                .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                                .kind_               = centurion::store::console_entry_kind::assistant_output,
                                .commit_key_         = "history-response",
                                .content_json_       = R"json({"text":"newer"})json",
                                .created_at_         = at(3),
                            })
              .has_value());
  auto admitted = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                            "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                            "01990000-0000-7000-8000-000000000052", 10);
  REQUIRE(repository.admit_turn(admitted, identity("01990000-0000-7000-8000-000000000090")).has_value());
  schedule_agent_activity(workflows, activities, admitted.run_.id_);

  auto byte_limited                   = context_request(2);
  byte_limited.limits_.maximum_bytes_ = 2;
  auto rejected_bytes                 = repository.prepare_agent_context(byte_limited);
  REQUIRE_FALSE(rejected_bytes.has_value());
  CHECK(rejected_bytes.error().code() == centurion::store::error_code::invalid_data);

  auto token_limited                    = context_request(2);
  token_limited.limits_.maximum_tokens_ = 1;
  auto rejected_tokens                  = repository.prepare_agent_context(token_limited);
  REQUIRE_FALSE(rejected_tokens.has_value());
  CHECK(rejected_tokens.error().code() == centurion::store::error_code::invalid_data);

  auto prepared = repository.prepare_agent_context(context_request(2));
  REQUIRE(prepared.has_value());
  REQUIRE(prepared->entries_.size() == 2);
  CHECK(prepared->entries_[0].sequence_ == 2);
  CHECK(prepared->entries_[1].sequence_ == 3);
  CHECK(prepared->snapshot_.truncated_);
  CHECK(prepared->rendered_context_json_.find("oldest") == std::string::npos);
}

TEST_CASE("agent context replay fails closed on authoritative hash drift or loss", "[store][console][agent-context][integrity]") {
  SECTION("changed content") {
    workspace test;
    seed_context_snapshot(test.database_path());
    execute_raw(test.database_path(), R"sql(
DROP TRIGGER console_entries_are_not_updated;
UPDATE console_entries
SET content_json = '{"text":"tampered"}'
WHERE id = '01990000-0000-7000-8000-000000000030';
)sql");
    auto                                 database = open_and_migrate(test.database_path());
    centurion::store::console_repository repository(database);
    auto                                 replayed = repository.prepare_agent_context(context_request());
    REQUIRE_FALSE(replayed.has_value());
    CHECK(replayed.error().code() == centurion::store::error_code::conflict);
  }

  SECTION("missing entry") {
    workspace test;
    seed_context_snapshot(test.database_path());
    execute_raw(test.database_path(), R"sql(
PRAGMA foreign_keys = OFF;
DROP TRIGGER console_entries_are_not_deleted;
DELETE FROM console_entries
WHERE id = '01990000-0000-7000-8000-000000000030';
)sql");
    auto                                 database = open_and_migrate(test.database_path());
    centurion::store::console_repository repository(database);
    auto                                 replayed = repository.prepare_agent_context(context_request());
    REQUIRE_FALSE(replayed.has_value());
    CHECK(replayed.error().code() == centurion::store::error_code::conflict);
  }
}

TEST_CASE("turn admission rolls back the loser and ledger replay is semantic", "[store][console][transaction][ledger]") {
  workspace                             test;
  auto                                  database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  centurion::store::console_repository repository(database);
  create_session(repository);

  auto first_request = identity("01990000-0000-7000-8000-000000000090");
  auto first         = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                                 "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                                 "01990000-0000-7000-8000-000000000052", 10);
  auto admitted      = repository.admit_turn(first, first_request);
  REQUIRE(admitted.has_value());

  auto replayed = repository.admit_turn(first, first_request);
  REQUIRE(replayed.has_value());
  CHECK(replayed->id_ == admitted->id_);

  auto conflicting_identity            = first_request;
  conflicting_identity.request_sha256_ = std::string(64, 'b');
  auto semantic_conflict               = repository.admit_turn(first, conflicting_identity);
  REQUIRE_FALSE(semantic_conflict.has_value());
  CHECK(semantic_conflict.error().code() == centurion::store::error_code::conflict);

  auto loser    = admission("01990000-0000-7000-8000-000000000031", "01990000-0000-7000-8000-000000000041",
                            "01990000-0000-7000-8000-000000000060", "01990000-0000-7000-8000-000000000061",
                            "01990000-0000-7000-8000-000000000062", 20);
  auto rejected = repository.admit_turn(loser, identity("01990000-0000-7000-8000-000000000091"));
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == centurion::store::error_code::conflict);
  auto missing_run = workflows.run(loser.run_.id_);
  REQUIRE(missing_run.has_value());
  CHECK_FALSE(missing_run->has_value());
  auto page = repository.watch_page("principal:alice", first.input_entry_.console_session_id_, 0, 10);
  REQUIRE(page.has_value());
  REQUIRE(page->entries_.size() == 1);
  CHECK(page->entries_.front().id_ == first.input_entry_.id_);
}

TEST_CASE("chat admission recovers atomically from every durable transaction boundary fault",
          "[store][console][transaction][fault-matrix][recovery]") {
  struct fault_case {
    std::string_view name_;
    std::string_view trigger_name_;
    std::string_view trigger_;
  };
  constexpr auto cases = std::array{
      fault_case{"submission entry", "fault_submission_entry",
                 R"sql(CREATE TRIGGER fault_submission_entry BEFORE INSERT ON console_entries
                       WHEN NEW.kind = 'user_input'
                       BEGIN SELECT RAISE(ABORT, 'injected submission entry fault'); END)sql"},
      fault_case{"workflow run creation", "fault_workflow_run",
                 R"sql(CREATE TRIGGER fault_workflow_run BEFORE INSERT ON workflow_runs
                       BEGIN SELECT RAISE(ABORT, 'injected workflow run fault'); END)sql"},
      fault_case{"workflow event creation", "fault_workflow_event",
                 R"sql(CREATE TRIGGER fault_workflow_event BEFORE INSERT ON workflow_events
                       BEGIN SELECT RAISE(ABORT, 'injected workflow event fault'); END)sql"},
      fault_case{"console run link creation", "fault_console_run_link",
                 R"sql(CREATE TRIGGER fault_console_run_link BEFORE INSERT ON console_run_links
                       BEGIN SELECT RAISE(ABORT, 'injected console run link fault'); END)sql"},
      fault_case{"console turn creation", "fault_console_turn",
                 R"sql(CREATE TRIGGER fault_console_turn BEFORE INSERT ON console_turns
                       BEGIN SELECT RAISE(ABORT, 'injected console turn fault'); END)sql"},
      fault_case{"request ledger completion", "fault_request_completion",
                 R"sql(CREATE TRIGGER fault_request_completion BEFORE UPDATE ON rpc_requests
                       WHEN NEW.status = 'completed'
                       BEGIN SELECT RAISE(ABORT, 'injected request completion fault'); END)sql"},
  };

  for (const auto& fault : cases) {
    DYNAMIC_SECTION(fault.name_) {
      workspace                             test;
      auto                                  database = open_and_migrate(test.database_path());
      centurion::store::workflow_repository workflows(database);
      REQUIRE(workflows.insert_definition(definition()).has_value());
      centurion::store::console_repository repository(database);
      create_session(repository);
      const auto           request = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                                               "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                                               "01990000-0000-7000-8000-000000000052", 10);
      const auto           rpc     = identity("01990000-0000-7000-8000-000000000090");
      sqlite_trigger_fault injected(test.database_path(), std::string(fault.trigger_name_), fault.trigger_);

      const auto failed = repository.admit_turn(request, rpc);
      REQUIRE_FALSE(failed.has_value());
      CHECK(failed.error().code() == centurion::store::error_code::conflict);
      CHECK(table_rows(test.database_path(), "rpc_requests") == 0);
      CHECK(table_rows(test.database_path(), "console_entries") == 0);
      CHECK(table_rows(test.database_path(), "workflow_runs") == 0);
      CHECK(table_rows(test.database_path(), "workflow_events") == 0);
      CHECK(table_rows(test.database_path(), "console_run_links") == 0);
      CHECK(table_rows(test.database_path(), "console_turns") == 0);

      injected.disarm();
      REQUIRE(database.close().has_value());
      auto                                 restarted_database = open_and_migrate(test.database_path());
      centurion::store::console_repository restarted(restarted_database);
      const auto                           retried = restarted.admit_turn(request, rpc);
      REQUIRE(retried.has_value());
      const auto replayed = restarted.admit_turn(request, rpc);
      REQUIRE(replayed.has_value());
      CHECK(replayed->id_ == retried->id_);
      CHECK(table_rows(test.database_path(), "rpc_requests") == 1);
      CHECK(table_rows(test.database_path(), "console_entries") == 1);
      CHECK(table_rows(test.database_path(), "workflow_runs") == 1);
      CHECK(table_rows(test.database_path(), "workflow_events") == 1);
      CHECK(table_rows(test.database_path(), "console_run_links") == 1);
      CHECK(table_rows(test.database_path(), "console_turns") == 1);
    }
  }
}

TEST_CASE("workflow command admission rolls back every row when run creation fails",
          "[store][console][transaction][fault-boundary]") {
  workspace                            test;
  auto                                 database = open_and_migrate(test.database_path());
  centurion::store::console_repository repository(database);
  create_session(repository);
  const auto request = centurion::store::console_workflow_admission{
      .principal_     = "principal:alice",
      .request_entry_ = {.id_                 = "01990000-0000-7000-8000-000000000080",
                         .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                         .kind_               = centurion::store::console_entry_kind::command_request,
                         .commit_key_         = std::nullopt,
                         .content_json_       = R"json({"text":"/workflow run"})json",
                         .created_at_         = at(20)},
      .result_entry_  = {.id_                 = "01990000-0000-7000-8000-000000000081",
                         .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                         .kind_               = centurion::store::console_entry_kind::command_result,
                         .commit_key_         = std::nullopt,
                         .content_json_       = R"json({"status":"pending"})json",
                         .created_at_         = at(20)},
      .run_           = run("01990000-0000-7000-8000-000000000082", "01990000-0000-7000-8000-000000000083",
                            "01990000-0000-7000-8000-000000000084", 20),
  };
  const auto rpc    = identity("01990000-0000-7000-8000-000000000085");
  auto       failed = repository.admit_workflow(request, rpc);
  REQUIRE_FALSE(failed.has_value());

  auto before = repository.watch_page("principal:alice", request.request_entry_.console_session_id_, 0, 10);
  REQUIRE(before.has_value());
  CHECK(before->entries_.empty());
  CHECK(before->session_.last_entry_sequence_ == 0);

  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  auto retried = repository.admit_workflow(request, rpc);
  REQUIRE(retried.has_value());
  CHECK(retried->request_entry_.sequence_ == 1);
  CHECK(retried->result_entry_.sequence_ == 2);
  CHECK(retried->run_.last_event_sequence_ == 1);
  CHECK(retried->link_.run_id_ == request.run_.id_);
}

TEST_CASE("closed sessions reject input but accept one idempotent terminal output", "[store][console][response]") {
  workspace                             test;
  auto                                  database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  centurion::store::console_repository repository(database);
  create_session(repository);
  auto turn_request = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                                "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                                "01990000-0000-7000-8000-000000000052", 10);
  REQUIRE(repository.admit_turn(turn_request, identity("01990000-0000-7000-8000-000000000090")).has_value());
  auto closed = repository.close_session("principal:alice", turn_request.input_entry_.console_session_id_, at(11));
  REQUIRE(closed.has_value());
  REQUIRE(closed->has_value());

  auto rejected_input =
      repository.append_entry("principal:alice", {
                                                     .id_                 = "01990000-0000-7000-8000-000000000032",
                                                     .console_session_id_ = turn_request.input_entry_.console_session_id_,
                                                     .kind_               = centurion::store::console_entry_kind::user_input,
                                                     .commit_key_         = std::nullopt,
                                                     .content_json_       = "{}",
                                                     .created_at_         = at(12),
                                                 });
  REQUIRE_FALSE(rejected_input.has_value());
  CHECK(rejected_input.error().code() == centurion::store::error_code::invalid_state);

  const auto response = centurion::store::console_response_commit{
      .turn_id_ = turn_request.turn_id_,
      .run_id_  = turn_request.run_.id_,
      .response_ =
          {
              .id_                 = "01990000-0000-7000-8000-000000000033",
              .console_session_id_ = turn_request.input_entry_.console_session_id_,
              .kind_               = centurion::store::console_entry_kind::assistant_output,
              .commit_key_         = turn_request.response_commit_key_,
              .content_json_       = R"json({"text":"answer"})json",
              .created_at_         = at(13),
          },
      .completed_at_ = at(13),
  };
  auto completed = repository.commit_response(response);
  REQUIRE(completed.has_value());
  CHECK(completed->status_ == centurion::store::console_turn_status::completed);
  auto replayed = repository.commit_response(response);
  REQUIRE(replayed.has_value());
  auto changed                    = response;
  changed.response_.content_json_ = R"json({"text":"different"})json";
  auto conflict                   = repository.commit_response(changed);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::store::error_code::conflict);
  auto page = repository.watch_page("principal:alice", turn_request.input_entry_.console_session_id_, 0, 10);
  REQUIRE(page.has_value());
  REQUIRE(page->entries_.size() == 2);
  CHECK(page->entries_[1].sequence_ == 2);
  for (const auto& entry : page->entries_) {
    auto hydrated_turn = repository.turn_for_entry(entry.id_);
    REQUIRE(hydrated_turn.has_value());
    REQUIRE(hydrated_turn->has_value());
    CHECK((**hydrated_turn).id_ == turn_request.turn_id_);
    CHECK((**hydrated_turn).run_id_ == turn_request.run_.id_);
    CHECK((**hydrated_turn).input_entry_id_ == turn_request.input_entry_.id_);
    CHECK((**hydrated_turn).response_entry_id_ == response.response_.id_);
    auto links = repository.run_links_for_entry(entry.id_);
    REQUIRE(links.has_value());
    REQUIRE(links->size() == 1U);
    CHECK(links->front().run_id_ == turn_request.run_.id_);
    CHECK(links->front().source_entry_id_ == turn_request.input_entry_.id_);
    CHECK(links->front().relationship_ == centurion::store::console_run_relationship::chat_turn);
  }
}

TEST_CASE("response commitment fault rolls back its entry and recovers idempotently",
          "[store][console][response][transaction][fault-matrix][recovery]") {
  workspace                             test;
  auto                                  database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  centurion::store::console_repository repository(database);
  create_session(repository);
  const auto turn_request = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                                      "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                                      "01990000-0000-7000-8000-000000000052", 10);
  REQUIRE(repository.admit_turn(turn_request, identity("01990000-0000-7000-8000-000000000090")).has_value());
  const auto response = centurion::store::console_response_commit{
      .turn_id_ = turn_request.turn_id_,
      .run_id_  = turn_request.run_.id_,
      .response_ =
          {
              .id_                 = "01990000-0000-7000-8000-000000000033",
              .console_session_id_ = turn_request.input_entry_.console_session_id_,
              .kind_               = centurion::store::console_entry_kind::assistant_output,
              .commit_key_         = turn_request.response_commit_key_,
              .content_json_       = R"json({"text":"answer"})json",
              .created_at_         = at(13),
          },
      .completed_at_ = at(13),
  };
  sqlite_trigger_fault injected(test.database_path(), "fault_response_projection",
                                R"sql(CREATE TRIGGER fault_response_projection BEFORE UPDATE ON console_turns
            WHEN NEW.status = 'completed'
            BEGIN SELECT RAISE(ABORT, 'injected response projection fault'); END)sql");

  const auto failed = repository.commit_response(response);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == centurion::store::error_code::conflict);
  CHECK(table_rows(test.database_path(), "console_entries") == 1);
  auto still_active = repository.turn_for_entry(turn_request.input_entry_.id_);
  REQUIRE(still_active.has_value());
  REQUIRE(still_active->has_value());
  CHECK((**still_active).status_ == centurion::store::console_turn_status::accepted);
  CHECK_FALSE((**still_active).response_entry_id_.has_value());

  injected.disarm();
  const auto completed = repository.commit_response(response);
  REQUIRE(completed.has_value());
  const auto replayed = repository.commit_response(response);
  REQUIRE(replayed.has_value());
  CHECK(replayed->response_entry_id_ == completed->response_entry_id_);
  CHECK(table_rows(test.database_path(), "console_entries") == 2);
}

TEST_CASE("activity completion preserves a verified model checkpoint across restart",
          "[store][console][response][checkpoint][recovery]") {
  workspace                             test;
  auto                                  database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  centurion::store::console_repository repository(database);
  create_session(repository);
  auto turn_request = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                                "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                                "01990000-0000-7000-8000-000000000052", 10);
  REQUIRE(repository.admit_turn(turn_request, identity("01990000-0000-7000-8000-000000000090")).has_value());
  centurion::store::activity_repository activities(database);
  auto checkpoint = seed_agent_result_checkpoint(workflows, activities, repository, turn_request.run_.id_, turn_request.turn_id_,
                                                 turn_request.response_commit_key_);
  REQUIRE(database.close().has_value());

  database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository restarted_workflows(database);
  centurion::store::console_repository  restarted_console(database);
  centurion::store::activity_repository restarted_activities(database);
  auto                                  replayed_model = restarted_console.finish_model_attempt(
      {.effect_ = {.id_                  = "01990000-0000-7000-8000-000000000072",
                   .attempt_id_          = "01990000-0000-7000-8000-000000000087",
                   .ordinal_             = 2,
                   .kind_                = centurion::store::model_effect_kind::response_complete,
                   .provider_request_id_ = "fixture-request-2",
                   .content_sha256_      = "9c78350670483f4a79b6215d781f8f7f96c3bd05dae8f7c1c25f4c905168d18c",
                   .finish_reason_       = "stop",
                   .failure_class_       = std::nullopt,
                   .created_at_          = at(24)},
       .usage_  = {.id_            = "01990000-0000-7000-8000-000000000084",
                   .attempt_id_    = "01990000-0000-7000-8000-000000000087",
                   .effect_id_     = "01990000-0000-7000-8000-000000000072",
                   .input_tokens_  = 10,
                   .output_tokens_ = 4,
                   .cached_tokens_ = 0,
                   .latency_ms_    = 1,
                   .created_at_    = at(24)}},
      checkpoint.result_json_);
  REQUIRE(replayed_model.has_value());

  auto completion = centurion::store::complete_activity_request{
      .activity_id_        = checkpoint.agent_claim_.activity_.id_,
      .attempt_id_         = checkpoint.agent_claim_.attempt_.id_,
      .worker_id_          = checkpoint.agent_claim_.attempt_.worker_id_,
      .lease_generation_   = checkpoint.agent_claim_.activity_.lease_generation_,
      .result_json_        = R"json({"different":true})json",
      .event_id_           = "01990000-0000-7000-8000-000000000073",
      .correlation_id_     = turn_request.run_.id_,
      .event_payload_json_ = R"json({"schema_version":1})json",
      .completed_at_       = at(25),
  };
  auto rejected = restarted_activities.complete(completion);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == centurion::store::error_code::conflict);
  auto preserved = restarted_activities.find(completion.activity_id_);
  REQUIRE(preserved.has_value());
  REQUIRE(preserved->has_value());
  CHECK((**preserved).status_ == centurion::store::activity_status::running);
  CHECK((**preserved).result_json_ == checkpoint.result_json_);
  auto preserved_attempts = restarted_activities.attempts(completion.activity_id_);
  REQUIRE(preserved_attempts.has_value());
  REQUIRE(preserved_attempts->size() == 1U);
  CHECK(preserved_attempts->front().status_ == centurion::store::attempt_status::running);
  auto waiting = restarted_workflows.run(turn_request.run_.id_);
  REQUIRE(waiting.has_value());
  REQUIRE(waiting->has_value());
  CHECK((**waiting).status_ == centurion::store::run_status::waiting_activity);

  completion.result_json_  = checkpoint.result_json_;
  completion.completed_at_ = at(26);
  auto completed           = restarted_activities.complete(completion);
  REQUIRE(completed.has_value());
  CHECK(completed->status_ == centurion::store::activity_status::completed);
  CHECK(completed->result_json_ == checkpoint.result_json_);
  auto resumed = restarted_workflows.run(turn_request.run_.id_);
  REQUIRE(resumed.has_value());
  REQUIRE(resumed->has_value());
  CHECK((**resumed).status_ == centurion::store::run_status::runnable);
}

TEST_CASE("response activity commits once and replays across worker loss and restart", "[store][console][response][activity]") {
  workspace                             test;
  auto                                  database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  centurion::store::console_repository repository(database);
  create_session(repository);
  auto turn_request = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                                "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                                "01990000-0000-7000-8000-000000000052", 10);
  REQUIRE(repository.admit_turn(turn_request, identity("01990000-0000-7000-8000-000000000090")).has_value());
  centurion::store::activity_repository activities(database);
  auto fixture = seed_completed_agent_and_claim_response(workflows, activities, repository, turn_request.run_.id_,
                                                         turn_request.turn_id_, turn_request.response_commit_key_);
  REQUIRE(repository.close_session("principal:alice", turn_request.input_entry_.console_session_id_, at(28)).has_value());
  auto request = centurion::store::console_response_activity_commit{
      .response_activity_id_ = fixture.response_claim_.activity_.id_,
      .agent_activity_id_    = fixture.agent_activity_id_,
      .model_effect_id_      = fixture.model_effect_id_,
      .agent_result_json_    = fixture.result_json_,
      .response_             = {.turn_id_      = turn_request.turn_id_,
                                .run_id_       = turn_request.run_.id_,
                                .response_     = {.id_                 = "01990000-0000-7000-8000-000000000078",
                                                  .console_session_id_ = turn_request.input_entry_.console_session_id_,
                                                  .kind_               = centurion::store::console_entry_kind::assistant_output,
                                                  .commit_key_         = turn_request.response_commit_key_,
                                                  .content_json_       = R"json({"text":"final answer"})json",
                                                  .created_at_         = at(29)},
                                .completed_at_ = at(29)}};
  auto committed = repository.commit_activity_response(request);
  INFO((committed ? std::string_view{} : committed.error().message()));
  REQUIRE(committed.has_value());
  CHECK(committed->entry_.sequence_ == 2U);
  CHECK(committed->turn_.status_ == centurion::store::console_turn_status::completed);

  // Simulates worker death after the domain commit but before activity completion.
  request.response_.response_.id_ = "01990000-0000-7000-8000-000000000079";
  auto duplicate                  = repository.commit_activity_response(request);
  REQUIRE(duplicate.has_value());
  CHECK(duplicate->entry_.id_ == committed->entry_.id_);
  CHECK(duplicate->entry_.sequence_ == committed->entry_.sequence_);

  auto conflict                              = request;
  conflict.response_.response_.content_json_ = R"json({"text":"conflicting answer"})json";
  auto rejected                              = repository.commit_activity_response(conflict);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == centurion::store::error_code::conflict);
  auto conflicting_payload               = request;
  conflicting_payload.agent_result_json_ = R"json({"different":true})json";
  auto payload_rejected                  = repository.commit_activity_response(conflicting_payload);
  REQUIRE_FALSE(payload_rejected.has_value());
  CHECK(payload_rejected.error().code() == centurion::store::error_code::conflict);
  auto wrong_attempt             = request;
  wrong_attempt.model_effect_id_ = "01990000-0000-7000-8000-000000000085";
  auto attempt_rejected          = repository.commit_activity_response(wrong_attempt);
  REQUIRE_FALSE(attempt_rejected.has_value());
  CHECK(attempt_rejected.error().code() == centurion::store::error_code::conflict);
  auto nonterminal_effect             = request;
  nonterminal_effect.model_effect_id_ = "01990000-0000-7000-8000-000000000088";
  auto nonterminal_rejected           = repository.commit_activity_response(nonterminal_effect);
  REQUIRE_FALSE(nonterminal_rejected.has_value());
  CHECK(nonterminal_rejected.error().code() == centurion::store::error_code::conflict);
  auto missing_effect             = request;
  missing_effect.model_effect_id_ = "01990000-0000-7000-8000-000000000089";
  auto missing_rejected           = repository.commit_activity_response(missing_effect);
  REQUIRE_FALSE(missing_rejected.has_value());
  CHECK(missing_rejected.error().code() == centurion::store::error_code::not_found);
  auto       forged_record  = request;
  const auto cited_position = forged_record.agent_result_json_.find("01990000-0000-7000-8000-000000000072");
  REQUIRE(cited_position != std::string::npos);
  forged_record.agent_result_json_.replace(cited_position, 36, "01990000-0000-7000-8000-000000000085");
  auto forged_rejected = repository.commit_activity_response(forged_record);
  REQUIRE_FALSE(forged_rejected.has_value());
  CHECK(forged_rejected.error().code() == centurion::store::error_code::conflict);
  auto wrong_digest                              = request;
  wrong_digest.response_.response_.content_json_ = R"json({"text":"digest mismatch"})json";
  auto digest_rejected                           = repository.commit_activity_response(wrong_digest);
  REQUIRE_FALSE(digest_rejected.has_value());
  CHECK(digest_rejected.error().code() == centurion::store::error_code::conflict);

  REQUIRE(database.close().has_value());
  database = open_and_migrate(test.database_path());
  centurion::store::console_repository restarted(database);
  auto                                 replayed = restarted.commit_activity_response(request);
  REQUIRE(replayed.has_value());
  CHECK(replayed->entry_.id_ == committed->entry_.id_);
  auto page = restarted.watch_page("principal:alice", turn_request.input_entry_.console_session_id_, 0, 10);
  REQUIRE(page.has_value());
  REQUIRE(page->entries_.size() == 2U);
  CHECK(page->entries_.back().kind_ == centurion::store::console_entry_kind::assistant_output);
}

TEST_CASE("model checkpoint rejects a result from another attempt in the same session across restart",
          "[store][console][response][checkpoint][recovery]") {
  workspace test;
  seed_context_snapshot(test.database_path());
  {
    auto                                  database = open_and_migrate(test.database_path());
    centurion::store::activity_repository activities(database);
    centurion::store::console_repository  repository(database);
    auto                                  claim = activities.claim_next({.worker_id_  = "agent-worker",
                                                                         .attempt_id_ = "01990000-0000-7000-8000-000000000071",
                                                                         .now_        = at(24),
                                                                         .lease_expires_at_ = at(124)});
    REQUIRE(claim.has_value());
    REQUIRE(claim->has_value());
    auto session = repository.start_agent_session({
        .id_                     = "01990000-0000-7000-8000-000000000082",
        .activity_id_            = (**claim).activity_.id_,
        .context_snapshot_id_    = "01990000-0000-7000-8000-000000000080",
        .model_profile_          = "interactive.chat.default",
        .maximum_model_attempts_ = 2,
        .maximum_model_tokens_   = 1024,
        .started_at_             = at(24),
    });
    REQUIRE(session.has_value());
    auto attempt_a = repository.start_model_attempt({
        .attempt_id_          = "01990000-0000-7000-8000-000000000083",
        .dispatch_effect_id_  = "01990000-0000-7000-8000-000000000084",
        .session_id_          = session->id_,
        .provider_            = "provider-a",
        .model_               = "model-a",
        .endpoint_adapter_    = "fixture-v1",
        .routing_reason_      = centurion::store::model_routing_reason::initial,
        .provider_request_id_ = "request-a",
        .started_at_          = at(25),
    });
    REQUIRE(attempt_a.has_value());
    REQUIRE(repository
                .finish_model_attempt({
                    .effect_ = {.id_                  = "01990000-0000-7000-8000-000000000085",
                                .attempt_id_          = attempt_a->id_,
                                .ordinal_             = 2,
                                .kind_                = centurion::store::model_effect_kind::response_complete,
                                .provider_request_id_ = "request-a",
                                .content_sha256_      = "9c78350670483f4a79b6215d781f8f7f96c3bd05dae8f7c1c25f4c905168d18c",
                                .finish_reason_       = "stop",
                                .failure_class_       = std::nullopt,
                                .created_at_          = at(26)},
                    .usage_  = {.id_            = "01990000-0000-7000-8000-000000000086",
                                .attempt_id_    = attempt_a->id_,
                                .effect_id_     = "01990000-0000-7000-8000-000000000085",
                                .input_tokens_  = 1,
                                .output_tokens_ = 1,
                                .cached_tokens_ = 0,
                                .latency_ms_    = 1,
                                .created_at_    = at(26)},
                })
                .has_value());
    auto attempt_b = repository.start_model_attempt({
        .attempt_id_          = "01990000-0000-7000-8000-000000000087",
        .dispatch_effect_id_  = "01990000-0000-7000-8000-000000000088",
        .session_id_          = session->id_,
        .provider_            = "provider-b",
        .model_               = "model-b",
        .endpoint_adapter_    = "fixture-v1",
        .routing_reason_      = centurion::store::model_routing_reason::retry,
        .provider_request_id_ = "request-b",
        .started_at_          = at(27),
    });
    REQUIRE(attempt_b.has_value());
    const auto forged = std::format(
        R"json({{"agent_activity_id":"{}","agent_session_id":"{}","model_effect":{{"attempt_id":"{}","content":{{"text":"final answer"}},"content_sha256":"9c78350670483f4a79b6215d781f8f7f96c3bd05dae8f7c1c25f4c905168d18c","final":true,"record_id":"01990000-0000-7000-8000-000000000085","status":"response_complete"}}}})json",
        (**claim).activity_.id_, session->id_, attempt_a->id_);
    auto substituted = repository.finish_model_attempt(
        {.effect_ = {.id_                  = "01990000-0000-7000-8000-000000000089",
                     .attempt_id_          = attempt_b->id_,
                     .ordinal_             = 2,
                     .kind_                = centurion::store::model_effect_kind::response_complete,
                     .provider_request_id_ = "request-b",
                     .content_sha256_      = "9c78350670483f4a79b6215d781f8f7f96c3bd05dae8f7c1c25f4c905168d18c",
                     .finish_reason_       = "stop",
                     .failure_class_       = std::nullopt,
                     .created_at_          = at(28)},
         .usage_  = {.id_            = "01990000-0000-7000-8000-000000000090",
                     .attempt_id_    = attempt_b->id_,
                     .effect_id_     = "01990000-0000-7000-8000-000000000089",
                     .input_tokens_  = 1,
                     .output_tokens_ = 1,
                     .cached_tokens_ = 0,
                     .latency_ms_    = 1,
                     .created_at_    = at(28)}},
        forged);
    REQUIRE_FALSE(substituted.has_value());
    CHECK(substituted.error().code() == centurion::store::error_code::conflict);
  }
  auto                                 database = open_and_migrate(test.database_path());
  centurion::store::console_repository restarted(database);
  auto lineage = restarted.inspect_chat_lineage("principal:alice", "01990000-0000-7000-8000-000000000040");
  REQUIRE(lineage.has_value());
  REQUIRE(lineage->has_value());
  CHECK_FALSE((**lineage).agent_activity_.result_json_.has_value());
  REQUIRE((**lineage).model_attempts_.size() == 2U);
  CHECK((**lineage).model_attempts_.back().attempt_.status_ == centurion::store::model_attempt_status::running);
  CHECK((**lineage).model_attempts_.back().effects_.size() == 1U);
}

TEST_CASE("response activity rejects terminal authoritative run before projection across restart",
          "[store][console][response][race][recovery]") {
  workspace test;
  auto      terminal = GENERATE(centurion::store::run_status::failed, centurion::store::run_status::cancelled);
  auto      database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  centurion::store::console_repository repository(database);
  create_session(repository);
  auto turn_request = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                                "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                                "01990000-0000-7000-8000-000000000052", 10);
  REQUIRE(repository.admit_turn(turn_request, identity("01990000-0000-7000-8000-000000000090")).has_value());
  centurion::store::activity_repository activities(database);
  auto fixture = seed_completed_agent_and_claim_response(workflows, activities, repository, turn_request.run_.id_,
                                                         turn_request.turn_id_, turn_request.response_commit_key_);
  auto current = workflows.run(turn_request.run_.id_);
  REQUIRE(current.has_value());
  REQUIRE(current->has_value());
  REQUIRE(workflows
              .transition_run(transition(turn_request.run_.id_, (**current).status_, (**current).last_event_sequence_, terminal,
                                         "01990000-0000-7000-8000-000000000099", 29))
              .has_value());
  auto request = centurion::store::console_response_activity_commit{
      .response_activity_id_ = fixture.response_claim_.activity_.id_,
      .agent_activity_id_    = fixture.agent_activity_id_,
      .model_effect_id_      = fixture.model_effect_id_,
      .agent_result_json_    = fixture.result_json_,
      .response_             = {.turn_id_      = turn_request.turn_id_,
                                .run_id_       = turn_request.run_.id_,
                                .response_     = {.id_                 = "01990000-0000-7000-8000-000000000078",
                                                  .console_session_id_ = turn_request.input_entry_.console_session_id_,
                                                  .kind_               = centurion::store::console_entry_kind::assistant_output,
                                                  .commit_key_         = turn_request.response_commit_key_,
                                                  .content_json_       = R"json({"text":"final answer"})json",
                                                  .created_at_         = at(30)},
                                .completed_at_ = at(30)}};
  auto rejected = repository.commit_activity_response(request);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == centurion::store::error_code::conflict);
  REQUIRE(database.close().has_value());
  database = open_and_migrate(test.database_path());
  centurion::store::console_repository restarted(database);
  auto                                 replay_rejected = restarted.commit_activity_response(request);
  REQUIRE_FALSE(replay_rejected.has_value());
  CHECK(replay_rejected.error().code() == centurion::store::error_code::conflict);
  auto page = restarted.watch_page("principal:alice", turn_request.input_entry_.console_session_id_, 0, 10);
  REQUIRE(page.has_value());
  REQUIRE(page->entries_.size() == 1U);
  CHECK(page->entries_.front().kind_ == centurion::store::console_entry_kind::user_input);
}

TEST_CASE("startup reconciliation follows authoritative run state and appends one notice", "[store][console][recovery]") {
  workspace                             test;
  auto                                  database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  centurion::store::console_repository repository(database);
  create_session(repository);
  auto request = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                           "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                           "01990000-0000-7000-8000-000000000052", 10);
  REQUIRE(repository.admit_turn(request, identity("01990000-0000-7000-8000-000000000090")).has_value());
  REQUIRE(workflows
              .transition_run(transition(request.run_.id_, centurion::store::run_status::pending, 1,
                                         centurion::store::run_status::runnable, "01990000-0000-7000-8000-000000000101", 11))
              .has_value());
  REQUIRE(workflows
              .transition_run(transition(request.run_.id_, centurion::store::run_status::runnable, 2,
                                         centurion::store::run_status::running, "01990000-0000-7000-8000-000000000102", 12))
              .has_value());
  auto notice_factory = [&](const centurion::store::console_turn& turn, centurion::store::console_turn_status,
                            centurion::store::timestamp           now) {
    return centurion::store::new_console_entry{
        .id_                 = "01990000-0000-7000-8000-000000000070",
        .console_session_id_ = turn.console_session_id_,
        .kind_               = centurion::store::console_entry_kind::daemon_notice,
        .commit_key_         = turn.terminal_notice_commit_key_,
        .content_json_       = R"json({"code":"run_failed"})json",
        .created_at_         = now,
    };
  };
  auto active = repository.reconcile(at(13), notice_factory);
  INFO((active ? std::string_view{} : active.error().message()));
  REQUIRE(active.has_value());
  CHECK(active->updated_ == 1);
  auto premature = repository.commit_terminal({
      .turn_id_      = request.turn_id_,
      .run_id_       = request.run_.id_,
      .status_       = centurion::store::console_turn_status::failed,
      .notice_       = std::nullopt,
      .completed_at_ = at(13),
  });
  REQUIRE_FALSE(premature.has_value());
  CHECK(premature.error().code() == centurion::store::error_code::conflict);
  REQUIRE(workflows
              .transition_run(transition(request.run_.id_, centurion::store::run_status::running, 3,
                                         centurion::store::run_status::failed, "01990000-0000-7000-8000-000000000104", 14))
              .has_value());
  auto forged_cancellation = repository.commit_terminal({
      .turn_id_      = request.turn_id_,
      .run_id_       = request.run_.id_,
      .status_       = centurion::store::console_turn_status::cancelled,
      .notice_       = std::nullopt,
      .completed_at_ = at(14),
  });
  REQUIRE_FALSE(forged_cancellation.has_value());
  CHECK(forged_cancellation.error().code() == centurion::store::error_code::conflict);
  REQUIRE(database.close().has_value());
  database      = open_and_migrate(test.database_path());
  auto terminal = repository.reconcile(at(15), notice_factory);
  INFO((terminal ? std::string_view{} : terminal.error().message()));
  REQUIRE(terminal.has_value());
  CHECK(terminal->updated_ == 1);
  CHECK(terminal->noticed_ == 1);
  auto repeated = repository.reconcile(at(16), notice_factory);
  REQUIRE(repeated.has_value());
  CHECK(repeated->inspected_ == 0);
  auto page = repository.watch_page("principal:alice", request.input_entry_.console_session_id_, 0, 10);
  REQUIRE(page.has_value());
  REQUIRE(page->entries_.size() == 2);
  CHECK(page->entries_.back().kind_ == centurion::store::console_entry_kind::daemon_notice);
  for (const auto& entry : page->entries_) {
    auto hydrated_turn = repository.turn_for_entry(entry.id_);
    REQUIRE(hydrated_turn.has_value());
    REQUIRE(hydrated_turn->has_value());
    CHECK((**hydrated_turn).id_ == request.turn_id_);
    CHECK((**hydrated_turn).run_id_ == request.run_.id_);
    CHECK((**hydrated_turn).input_entry_id_ == request.input_entry_.id_);
    CHECK((**hydrated_turn).terminal_notice_entry_id_ == page->entries_.back().id_);
    auto links = repository.run_links_for_entry(entry.id_);
    REQUIRE(links.has_value());
    REQUIRE(links->size() == 1U);
    CHECK(links->front().run_id_ == request.run_.id_);
    CHECK(links->front().source_entry_id_ == request.input_entry_.id_);
    CHECK(links->front().relationship_ == centurion::store::console_run_relationship::chat_turn);
  }
}

TEST_CASE("chat lineage preserves failover order usage redaction and restart inspection", "[store][console][lineage][model]") {
  workspace test;
  seed_context_snapshot(test.database_path());
  {
    auto                                 database = open_and_migrate(test.database_path());
    centurion::store::console_repository repository(database);

    auto incomplete = repository.inspect_chat_lineage("principal:alice", "01990000-0000-7000-8000-000000000040");
    REQUIRE(incomplete.has_value());
    REQUIRE(incomplete->has_value());
    CHECK((**incomplete).context_snapshot_.has_value());
    CHECK_FALSE((**incomplete).agent_session_.has_value());
    CHECK((**incomplete).incomplete_links_ == std::vector<std::string>{"agent_session"});
    auto hidden = repository.inspect_chat_lineage("principal:bob", "01990000-0000-7000-8000-000000000040");
    REQUIRE(hidden.has_value());
    CHECK_FALSE(hidden->has_value());

    auto session = repository.start_agent_session({
        .id_                     = "01990000-0000-7000-8000-000000000081",
        .activity_id_            = "01990000-0000-7000-8000-000000000070",
        .context_snapshot_id_    = "01990000-0000-7000-8000-000000000080",
        .model_profile_          = "interactive.chat.default",
        .maximum_model_attempts_ = 3,
        .maximum_model_tokens_   = 1000,
        .started_at_             = at(24),
    });
    REQUIRE(session.has_value());

    auto first = repository.start_model_attempt({
        .attempt_id_          = "01990000-0000-7000-8000-000000000082",
        .dispatch_effect_id_  = "01990000-0000-7000-8000-000000000083",
        .session_id_          = session->id_,
        .provider_            = "provider-a",
        .model_               = "model-a",
        .endpoint_adapter_    = "openai-chat-v1",
        .routing_reason_      = centurion::store::model_routing_reason::initial,
        .provider_request_id_ = "request-a",
        .started_at_          = at(25),
    });
    REQUIRE(first.has_value());
    REQUIRE(repository
                .finish_model_attempt({
                    .effect_ = {.id_                  = "01990000-0000-7000-8000-000000000084",
                                .attempt_id_          = first->id_,
                                .ordinal_             = 2,
                                .kind_                = centurion::store::model_effect_kind::request_failed,
                                .provider_request_id_ = "request-a",
                                .content_sha256_      = std::nullopt,
                                .finish_reason_       = std::nullopt,
                                .failure_class_       = "unavailable",
                                .created_at_          = at(26)},
                    .usage_  = {.id_            = "01990000-0000-7000-8000-000000000085",
                                .attempt_id_    = first->id_,
                                .effect_id_     = "01990000-0000-7000-8000-000000000084",
                                .input_tokens_  = 100,
                                .output_tokens_ = 0,
                                .cached_tokens_ = 20,
                                .latency_ms_    = 50,
                                .created_at_    = at(26)},
                })
                .has_value());

    auto second = repository.start_model_attempt({
        .attempt_id_          = "01990000-0000-7000-8000-000000000086",
        .dispatch_effect_id_  = "01990000-0000-7000-8000-000000000087",
        .session_id_          = session->id_,
        .provider_            = "provider-b",
        .model_               = "model-b",
        .endpoint_adapter_    = "openai-chat-v1",
        .routing_reason_      = centurion::store::model_routing_reason::failover,
        .provider_request_id_ = "request-b",
        .started_at_          = at(27),
    });
    REQUIRE(second.has_value());
    REQUIRE(repository
                .finish_model_attempt({
                    .effect_ = {.id_                  = "01990000-0000-7000-8000-000000000088",
                                .attempt_id_          = second->id_,
                                .ordinal_             = 2,
                                .kind_                = centurion::store::model_effect_kind::response_complete,
                                .provider_request_id_ = "request-b",
                                .content_sha256_      = std::string(64, 'd'),
                                .finish_reason_       = "stop",
                                .failure_class_       = std::nullopt,
                                .created_at_          = at(28)},
                    .usage_  = {.id_            = "01990000-0000-7000-8000-000000000089",
                                .attempt_id_    = second->id_,
                                .effect_id_     = "01990000-0000-7000-8000-000000000088",
                                .input_tokens_  = 200,
                                .output_tokens_ = 300,
                                .cached_tokens_ = 40,
                                .latency_ms_    = 75,
                                .created_at_    = at(28)},
                })
                .has_value());
    auto completed =
        repository.finish_agent_session(session->id_, centurion::store::agent_session_status::completed, std::nullopt, at(29));
    REQUIRE(completed.has_value());
    CHECK(completed->status_ == centurion::store::agent_session_status::completed);
    REQUIRE(repository
                .commit_response({
                    .turn_id_      = "01990000-0000-7000-8000-000000000040",
                    .run_id_       = "01990000-0000-7000-8000-000000000050",
                    .response_     = {.id_                 = "01990000-0000-7000-8000-000000000090",
                                      .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                                      .kind_               = centurion::store::console_entry_kind::assistant_output,
                                      .commit_key_         = "response:10",
                                      .content_json_       = R"json({"text":"final answer"})json",
                                      .created_at_         = at(30)},
                    .completed_at_ = at(30),
                })
                .has_value());
  }

  {
    auto                                 database = open_and_migrate(test.database_path());
    centurion::store::console_repository repository(database);
    auto inspected = repository.inspect_chat_lineage("principal:alice", "01990000-0000-7000-8000-000000000040");
    INFO((inspected && *inspected ? std::string_view{} : inspected ? "missing" : inspected.error().message()));
    REQUIRE(inspected.has_value());
    REQUIRE(inspected->has_value());
    const auto& lineage = **inspected;
    REQUIRE(lineage.agent_session_.has_value());
    CHECK(lineage.agent_session_->status_ == centurion::store::agent_session_status::completed);
    REQUIRE(lineage.model_attempts_.size() == 2U);
    CHECK(lineage.model_attempts_[0].attempt_.ordinal_ == 1U);
    CHECK(lineage.model_attempts_[0].attempt_.status_ == centurion::store::model_attempt_status::failed);
    CHECK(lineage.model_attempts_[1].attempt_.ordinal_ == 2U);
    CHECK(lineage.model_attempts_[1].attempt_.routing_reason_ == centurion::store::model_routing_reason::failover);
    REQUIRE(lineage.model_attempts_[1].effects_.size() == 2U);
    CHECK(lineage.model_attempts_[1].effects_[1].kind_ == centurion::store::model_effect_kind::response_complete);
    CHECK(lineage.model_attempts_[1].effects_[1].content_sha256_ == std::string(64, 'd'));
    CHECK(lineage.consumed_model_tokens_ == 600U);
    CHECK(lineage.incomplete_links_.empty());
    REQUIRE(lineage.outcome_.response_entry_.has_value());
    CHECK(lineage.outcome_.response_entry_->content_json_ == R"json({"text":"final answer"})json");
    CHECK(lineage.outcome_.status_ == centurion::store::console_turn_status::completed);
    CHECK(lineage.input_entry_.content_json_ == R"json({"text":"hello"})json");
  }
}

TEST_CASE("chat lineage rejects broken session context and frozen budget overflow", "[store][console][lineage][integrity]") {
  workspace test;
  seed_context_snapshot(test.database_path());
  auto                                 database = open_and_migrate(test.database_path());
  centurion::store::console_repository repository(database);
  auto                                 broken = repository.start_agent_session({
      .id_                     = "01990000-0000-7000-8000-000000000091",
      .activity_id_            = "01990000-0000-7000-8000-000000000070",
      .context_snapshot_id_    = "01990000-0000-7000-8000-000000000099",
      .model_profile_          = "interactive.chat.default",
      .maximum_model_attempts_ = 1,
      .maximum_model_tokens_   = 10,
      .started_at_             = at(30),
  });
  REQUIRE_FALSE(broken.has_value());
  CHECK(broken.error().code() == centurion::store::error_code::not_found);

  auto session = repository.start_agent_session({
      .id_                     = "01990000-0000-7000-8000-000000000092",
      .activity_id_            = "01990000-0000-7000-8000-000000000070",
      .context_snapshot_id_    = "01990000-0000-7000-8000-000000000080",
      .model_profile_          = "interactive.chat.default",
      .maximum_model_attempts_ = 1,
      .maximum_model_tokens_   = 10,
      .started_at_             = at(31),
  });
  REQUIRE(session.has_value());
  auto attempt = repository.start_model_attempt({
      .attempt_id_          = "01990000-0000-7000-8000-000000000093",
      .dispatch_effect_id_  = "01990000-0000-7000-8000-000000000094",
      .session_id_          = session->id_,
      .provider_            = "provider",
      .model_               = "model",
      .endpoint_adapter_    = "openai-chat-v1",
      .routing_reason_      = centurion::store::model_routing_reason::initial,
      .provider_request_id_ = std::nullopt,
      .started_at_          = at(32),
  });
  REQUIRE(attempt.has_value());
  auto raw_failure = repository.finish_model_attempt({
      .effect_ = {.id_                  = "01990000-0000-7000-8000-000000000097",
                  .attempt_id_          = attempt->id_,
                  .ordinal_             = 2,
                  .kind_                = centurion::store::model_effect_kind::request_failed,
                  .provider_request_id_ = std::nullopt,
                  .content_sha256_      = std::nullopt,
                  .finish_reason_       = std::nullopt,
                  .failure_class_       = "transport\nAuthorization: secret",
                  .created_at_          = at(33)},
      .usage_  = {.id_            = "01990000-0000-7000-8000-000000000098",
                  .attempt_id_    = attempt->id_,
                  .effect_id_     = "01990000-0000-7000-8000-000000000097",
                  .input_tokens_  = 1,
                  .output_tokens_ = 0,
                  .cached_tokens_ = 0,
                  .latency_ms_    = 1,
                  .created_at_    = at(33)},
  });
  REQUIRE_FALSE(raw_failure.has_value());
  CHECK(raw_failure.error().code() == centurion::store::error_code::invalid_data);
  auto over_budget = repository.finish_model_attempt({
      .effect_ = {.id_                  = "01990000-0000-7000-8000-000000000095",
                  .attempt_id_          = attempt->id_,
                  .ordinal_             = 2,
                  .kind_                = centurion::store::model_effect_kind::response_complete,
                  .provider_request_id_ = std::nullopt,
                  .content_sha256_      = std::string(64, 'e'),
                  .finish_reason_       = "stop",
                  .failure_class_       = std::nullopt,
                  .created_at_          = at(33)},
      .usage_  = {.id_            = "01990000-0000-7000-8000-000000000096",
                  .attempt_id_    = attempt->id_,
                  .effect_id_     = "01990000-0000-7000-8000-000000000095",
                  .input_tokens_  = 8,
                  .output_tokens_ = 8,
                  .cached_tokens_ = 0,
                  .latency_ms_    = 1,
                  .created_at_    = at(33)},
  });
  REQUIRE_FALSE(over_budget.has_value());
  CHECK(over_budget.error().code() == centurion::store::error_code::conflict);
  auto inspected = repository.inspect_chat_lineage("principal:alice", "01990000-0000-7000-8000-000000000040");
  REQUIRE(inspected.has_value());
  REQUIRE(inspected->has_value());
  CHECK((**inspected).consumed_model_tokens_ == 0U);
  REQUIRE((**inspected).model_attempts_.size() == 1U);
  CHECK((**inspected).model_attempts_.front().attempt_.status_ == centurion::store::model_attempt_status::running);
}
