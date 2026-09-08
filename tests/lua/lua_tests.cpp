/**
 * @file
 * @brief Verifies sandboxed Lua workflow evaluation and durable host calls.
 *
 * The suite covers language/API versions, command decoding, replay, instruction and memory ceilings, forbidden libraries,
 * malformed workflows, deterministic results, and store-backed host behavior.
 */
#include <catch2/catch_test_macros.hpp>

import centurion.async;
import centurion.lua;
import centurion.runtime.policy;
import centurion.store;
import centurion.workflow;
import std;

namespace {

auto default_admission_snapshots() -> std::pair<std::string, std::string> {
  const auto configuration = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

auto context_with_source(std::string source, std::string input_json = "{}",
                         std::vector<centurion::store::activity>    activities   = {},
                         std::vector<centurion::store::interaction> interactions = {})
    -> centurion::workflow::evaluation_context {
  return centurion::workflow::evaluation_context{
      .definition_ =
          centurion::store::workflow_definition{
              .id_                    = "019e0000-0000-7000-8000-000000000001",
              .name_                  = "lua-sandbox-test",
              .version_               = 1,
              .source_                = std::move(source),
              .source_sha256_         = std::string(64, 'a'),
              .lua_version_           = "5.5",
              .engine_version_        = "lua-5.5",
              .capabilities_json_     = "{}",
              .default_policy_json_   = "{}",
              .origin_                = centurion::store::workflow_origin::builtin,
              .created_by_session_id_ = std::nullopt,
              .created_at_            = {},
          },
      .run_ =
          centurion::store::workflow_run{
              .id_                      = "019e0000-0000-7000-8000-000000000010",
              .definition_id_           = "019e0000-0000-7000-8000-000000000001",
              .parent_run_id_           = std::nullopt,
              .root_run_id_             = "019e0000-0000-7000-8000-000000000010",
              .continued_from_run_id_   = std::nullopt,
              .history_generation_      = 0,
              .parent_command_key_      = std::nullopt,
              .status_                  = centurion::store::run_status::running,
              .input_json_              = std::move(input_json),
              .result_json_             = std::nullopt,
              .error_json_              = std::nullopt,
              .policy_snapshot_json_    = default_admission_snapshots().first,
              .budget_snapshot_json_    = default_admission_snapshots().second,
              .auto_resume_             = true,
              .control_intent_          = std::nullopt,
              .control_generation_      = 0,
              .control_origin_run_id_   = std::nullopt,
              .control_requested_at_    = std::nullopt,
              .cancellation_generation_ = 0,
              .replay_count_            = 0,
              .resume_count_            = 0,
              .last_event_sequence_     = 1,
              .started_at_              = std::nullopt,
              .suspended_at_            = std::nullopt,
              .completed_at_            = std::nullopt,
              .created_at_              = {},
              .updated_at_              = {},
          },
      .history_      = {},
      .activities_   = std::move(activities),
      .interactions_ = std::move(interactions),
  };
}

auto completed_activity(std::string result_json = R"json({"echoed":true})json") -> centurion::store::activity {
  return centurion::store::activity{
      .id_                         = "019e0000-0000-7000-8000-000000000020",
      .run_id_                     = "019e0000-0000-7000-8000-000000000010",
      .command_key_                = "echo",
      .activity_type_              = "fake.echo",
      .effect_                     = centurion::store::activity_effect::pure,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .status_                     = centurion::store::activity_status::completed,
      .input_json_                 = R"json({"value":42})json",
      .input_sha256_               = "dc60e632a90329ccfd34fbe904d94704dbbb6669575185e26389854ff64139c3",
      .result_json_                = std::move(result_json),
      .error_json_                 = std::nullopt,
      .retry_policy_json_          = R"json({"max_attempts":1})json",
      .timeout_at_                 = std::nullopt,
      .next_attempt_at_            = std::nullopt,
      .lease_owner_                = std::nullopt,
      .lease_expires_at_           = std::nullopt,
      .heartbeat_at_               = std::nullopt,
      .lease_generation_           = 0,
      .cancellation_generation_    = 0,
      .attempt_count_              = 1,
      .created_at_                 = {},
      .started_at_                 = std::nullopt,
      .completed_at_               = std::nullopt,
      .contract_id_                = std::nullopt,
  };
}

auto recorded_interaction(centurion::store::interaction_status status = centurion::store::interaction_status::pending)
    -> centurion::store::interaction {
  const auto answered = status == centurion::store::interaction_status::answered;
  return {.id_                       = "019e0000-0000-7000-8000-000000000030",
          .run_id_                   = "019e0000-0000-7000-8000-000000000010",
          .command_key_              = "approve",
          .activity_id_              = std::nullopt,
          .session_id_               = std::nullopt,
          .interaction_version_      = 1,
          .type_                     = centurion::store::interaction_type::approval,
          .status_                   = status,
          .prompt_                   = "Deploy now?",
          .options_json_             = std::nullopt,
          .spec_json_                = R"json({"prompt":"Deploy now?","type":"approval","version":1})json",
          .spec_sha256_              = "f3dc2137bb351c5c937dcaf43e98cec2dce6875d984fbd965a434923e22315a0",
          .response_json_            = answered ? std::optional<std::string>{R"json("approve")json"} : std::nullopt,
          .response_sha256_          = answered ? std::optional<std::string>{std::string(64, 'b')} : std::nullopt,
          .requested_event_sequence_ = 3,
          .terminal_event_sequence_  = answered ? std::optional<std::uint64_t>{4} : std::nullopt,
          .requested_at_             = {},
          .resolved_at_ = answered ? std::optional<centurion::store::timestamp>{centurion::store::timestamp{}} : std::nullopt,
          .expires_at_  = std::nullopt};
}

auto consume(centurion::workflow::evaluator evaluator, centurion::workflow::evaluation_context context,
             std::optional<centurion::workflow::evaluation_result>& result) -> centurion::async::task<void> {
  result = co_await evaluator(std::move(context));
}

auto evaluate(std::string source, centurion::lua::sandbox_limits limits = {},
              centurion::lua::host_api api = centurion::lua::host_api::completion_v0, std::string input_json = "{}",
              std::vector<centurion::store::activity>    activities   = {},
              std::vector<centurion::store::interaction> interactions = {}) -> centurion::workflow::evaluation_result {
  auto evaluator = centurion::lua::make_evaluator(api, limits);
  REQUIRE(evaluator.has_value());
  centurion::async::manual_executor                     executor;
  centurion::async::task_scope                          scope(executor);
  std::optional<centurion::workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(
      *evaluator, context_with_source(std::move(source), std::move(input_json), std::move(activities), std::move(interactions)),
      result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

TEST_CASE("durable Lua exposes frozen run input", "[lua][host][input]") {
  auto result = evaluate("return workflow.complete(workflow.input())", {}, centurion::lua::host_api::durable_v1,
                         R"json({"request":"build"})json");
  REQUIRE(result.status_ == centurion::workflow::evaluation_status::completed);
  CHECK(result.result_json_ == R"json({"request":"build"})json");
  CHECK(centurion::lua::engine_version(centurion::lua::host_api::durable_v1) == "lua-5.5-v1");
}

TEST_CASE("interaction Lua emits a canonical frozen approval command", "[lua][host][interaction]") {
  auto result = evaluate(
      R"lua(local answer = workflow.interact("approve", [[{"version":1,"prompt":"Deploy now?","type":"approval"}]])
return workflow.complete(answer))lua",
      {}, centurion::lua::host_api::durable_v2);
  REQUIRE(result.status_ == centurion::workflow::evaluation_status::request_interaction);
  REQUIRE(result.interaction_.has_value());
  CHECK(result.interaction_->command_key_ == "approve");
  CHECK(result.interaction_->type_ == centurion::store::interaction_type::approval);
  CHECK(result.interaction_->spec_json_ == R"json({"prompt":"Deploy now?","type":"approval","version":1})json");
  CHECK(result.interaction_->spec_sha256_ == "f3dc2137bb351c5c937dcaf43e98cec2dce6875d984fbd965a434923e22315a0");
  CHECK(result.command_order_.empty());
  CHECK(centurion::lua::engine_version(centurion::lua::host_api::durable_v2) == "lua-5.5-v2");
}

TEST_CASE("interaction Lua reproduces pending wait and answered replay", "[lua][host][interaction][replay]") {
  constexpr std::string_view source =
      R"lua(local answer = workflow.interact("approve", [[{"prompt":"Deploy now?","type":"approval","version":1}]])
return workflow.complete(answer))lua";
  auto pending = evaluate(std::string(source), {}, centurion::lua::host_api::durable_v2, "{}", {}, {recorded_interaction()});
  REQUIRE(pending.status_ == centurion::workflow::evaluation_status::waiting_interaction);
  REQUIRE(pending.replayed_interactions_.size() == 1U);
  REQUIRE(pending.command_order_.size() == 1U);
  CHECK(pending.command_order_.front().kind_ == centurion::workflow::command_kind::interaction);

  auto answered = evaluate(std::string(source), {}, centurion::lua::host_api::durable_v2, "{}", {},
                           {recorded_interaction(centurion::store::interaction_status::answered)});
  REQUIRE(answered.status_ == centurion::workflow::evaluation_status::completed);
  CHECK(answered.result_json_ == R"json("approve")json");
  CHECK(answered.replayed_interactions_.size() == 1U);
}

TEST_CASE("interaction Lua rejects malformed and type-incompatible envelopes", "[lua][host][interaction][validation]") {
  for (const auto specification : {
           R"json({"prompt":"","type":"question","version":1})json",
           R"json({"options":["a"],"prompt":"Pick","type":"question","version":1})json",
           R"json({"prompt":"Pick","type":"choice","version":1})json",
           R"json({"options":["a","a"],"prompt":"Pick","type":"choice","version":1})json",
           R"json({"extra":true,"prompt":"Ask","type":"question","version":1})json",
       }) {
    auto result = evaluate(std::format("return workflow.interact(\"key\", [[{}]])", specification), {},
                           centurion::lua::host_api::durable_v2);
    CHECK(result.status_ == centurion::workflow::evaluation_status::failed);
    CHECK_FALSE(result.interaction_.has_value());
  }
}

TEST_CASE("interaction Lua returns stable expiry and cancellation failures", "[lua][host][interaction][terminal]") {
  constexpr std::string_view source =
      R"lua(return workflow.complete(workflow.interact("approve", [[{"prompt":"Deploy now?","type":"approval","version":1}]])))lua";
  for (const auto status : {centurion::store::interaction_status::expired, centurion::store::interaction_status::cancelled}) {
    auto result =
        evaluate(std::string(source), {}, centurion::lua::host_api::durable_v2, "{}", {}, {recorded_interaction(status)});
    REQUIRE(result.status_ == centurion::workflow::evaluation_status::failed);
    REQUIRE(result.error_json_.has_value());
    CHECK(result.error_json_->contains(status == centurion::store::interaction_status::expired ? "interaction_expired"
                                                                                               : "interaction_cancelled"));
    CHECK(result.replayed_interactions_.size() == 1U);
  }
}

TEST_CASE("completion-only Lua preserves its frozen host surface", "[lua][host][version]") {
  auto result = evaluate("return workflow.complete(workflow.input())");
  CHECK(result.status_ == centurion::workflow::evaluation_status::failed);
  REQUIRE(result.error_json_.has_value());
  CHECK(result.error_json_->find("lua_runtime_error") != std::string::npos);
}

TEST_CASE("durable Lua emits a pure activity command", "[lua][host][activity]") {
  auto result = evaluate(
      R"lua(local result = workflow.activity("echo", "fake.echo", [[{"value":42}]])
return workflow.complete(result))lua",
      {}, centurion::lua::host_api::durable_v1);
  REQUIRE(result.status_ == centurion::workflow::evaluation_status::schedule_activity);
  REQUIRE(result.activity_.has_value());
  CHECK(result.activity_->command_key_ == "echo");
  CHECK(result.activity_->activity_type_ == "fake.echo");
  CHECK(result.activity_->effect_ == centurion::store::activity_effect::pure);
  CHECK(result.activity_->input_sha256_ == "dc60e632a90329ccfd34fbe904d94704dbbb6669575185e26389854ff64139c3");
  CHECK(result.activity_->retry_policy_json_ == R"json({"max_attempts":1})json");
  CHECK(result.replayed_commands_.empty());
}

TEST_CASE("durable Lua replays a completed activity result", "[lua][host][activity][replay]") {
  auto result = evaluate(
      R"lua(local result = workflow.activity("echo", "fake.echo", [[{"value":42}]])
return workflow.complete(result))lua",
      {}, centurion::lua::host_api::durable_v1, "{}", {completed_activity()});
  REQUIRE(result.status_ == centurion::workflow::evaluation_status::completed);
  CHECK(result.result_json_ == R"json({"echoed":true})json");
  REQUIRE(result.replayed_commands_.size() == 1U);
  CHECK(result.replayed_commands_.front().command_key_ == "echo");
}

TEST_CASE("durable Lua converts a failed recorded activity into workflow failure", "[lua][host][activity][failure]") {
  auto activity         = completed_activity();
  activity.status_      = centurion::store::activity_status::failed;
  activity.result_json_ = std::nullopt;
  activity.error_json_  = R"json({"code":"echo_failed","retryable":false})json";
  auto result           = evaluate(
      R"lua(local result = workflow.activity("echo", "fake.echo", [[{"value":42}]])
return workflow.complete(result))lua",
      {}, centurion::lua::host_api::durable_v1, "{}", {std::move(activity)});
  CHECK(result.status_ == centurion::workflow::evaluation_status::failed);
  CHECK(result.error_json_ == R"json({"code":"echo_failed","retryable":false})json");
  CHECK(result.replayed_commands_.size() == 1U);
}

TEST_CASE("builtin interactive chat workflow replays its two explicit durable commands", "[lua][chat][replay]") {
  constexpr std::string_view turn_input   = R"json({"turn_id":"turn-1"})json";
  constexpr std::string_view agent_result = R"json({"response":"hello"})json";
  constexpr std::string_view response     = R"json({"entry_id":"entry-1"})json";

  auto first = evaluate(std::string(centurion::store::interactive_chat_workflow_source), {}, centurion::lua::host_api::durable_v1,
                        std::string(turn_input));
  REQUIRE(first.status_ == centurion::workflow::evaluation_status::schedule_activity);
  REQUIRE(first.activity_.has_value());
  CHECK(first.activity_->command_key_ == centurion::store::interactive_chat_agent_command_key);
  CHECK(first.activity_->activity_type_ == centurion::store::interactive_chat_agent_activity_type);
  CHECK(first.activity_->input_json_ == turn_input);
  CHECK(first.activity_->input_sha256_ == "7132fe7ee4f1e076badb12b76414043c4f7c00eb72bbcdbdeec9c17229b6f731");

  auto agent           = completed_activity(std::string(agent_result));
  agent.command_key_   = std::string(centurion::store::interactive_chat_agent_command_key);
  agent.activity_type_ = std::string(centurion::store::interactive_chat_agent_activity_type);
  agent.input_json_    = turn_input;
  agent.input_sha256_  = "7132fe7ee4f1e076badb12b76414043c4f7c00eb72bbcdbdeec9c17229b6f731";
  auto second          = evaluate(std::string(centurion::store::interactive_chat_workflow_source), {},
                                  centurion::lua::host_api::durable_v1, std::string(turn_input), {agent});
  REQUIRE(second.status_ == centurion::workflow::evaluation_status::schedule_activity);
  REQUIRE(second.replayed_commands_.size() == 1U);
  REQUIRE(second.activity_.has_value());
  CHECK(second.activity_->command_key_ == centurion::store::interactive_chat_response_command_key);
  CHECK(second.activity_->activity_type_ == centurion::store::interactive_chat_response_activity_type);
  CHECK(second.activity_->input_json_ == agent_result);
  CHECK(second.activity_->input_sha256_ == "59eb1fd6360a9b1b7a8a1077962e244b5886d37b8974993624b6c55eb5fa4c58");

  auto response_activity           = completed_activity(std::string(response));
  response_activity.id_            = "019e0000-0000-7000-8000-000000000021";
  response_activity.command_key_   = std::string(centurion::store::interactive_chat_response_command_key);
  response_activity.activity_type_ = std::string(centurion::store::interactive_chat_response_activity_type);
  response_activity.input_json_    = agent_result;
  response_activity.input_sha256_  = "59eb1fd6360a9b1b7a8a1077962e244b5886d37b8974993624b6c55eb5fa4c58";
  auto completed =
      evaluate(std::string(centurion::store::interactive_chat_workflow_source), {}, centurion::lua::host_api::durable_v1,
               std::string(turn_input), {std::move(agent), std::move(response_activity)});
  REQUIRE(completed.status_ == centurion::workflow::evaluation_status::completed);
  CHECK(completed.result_json_ == response);
  REQUIRE(completed.replayed_commands_.size() == 2U);
  CHECK(completed.replayed_commands_[0].command_key_ == centurion::store::interactive_chat_agent_command_key);
  CHECK(completed.replayed_commands_[1].command_key_ == centurion::store::interactive_chat_response_command_key);
}

} // namespace

TEST_CASE("sandboxed Lua completes with validated JSON", "[lua][sandbox][complete]") {
  auto result = evaluate(R"lua(return workflow.complete([[{"ok":true}]]))lua");
  REQUIRE(result.status_ == centurion::workflow::evaluation_status::completed);
  CHECK(result.result_json_ == R"json({"ok":true})json");
  CHECK(centurion::lua::language_version() == "5.5");
}

TEST_CASE("sandboxed Lua exposes no operating-system library", "[lua][sandbox][capability]") {
  auto result = evaluate(R"lua(return workflow.complete(os.execute("echo forbidden")))lua");
  CHECK(result.status_ == centurion::workflow::evaluation_status::failed);
  REQUIRE(result.error_json_.has_value());
  CHECK(result.error_json_->find("lua_runtime_error") != std::string::npos);
}

TEST_CASE("sandboxed Lua terminates instruction runaway", "[lua][sandbox][limit]") {
  auto result = evaluate("while true do end", centurion::lua::sandbox_limits{
                                                  .memory_bytes_ = 256U * 1024U,
                                                  .instructions_ = 2000,
                                              });
  CHECK(result.status_ == centurion::workflow::evaluation_status::failed);
  REQUIRE(result.error_json_.has_value());
  CHECK(result.error_json_->find("lua_runtime_error") != std::string::npos);
}

TEST_CASE("sandboxed Lua enforces its allocator ceiling", "[lua][sandbox][memory]") {
  std::string source = "local value = {";
  for (auto index = 0; index < 50'000; ++index) {
    source += "1,";
  }
  source += R"lua(} return workflow.complete("{}"))lua";
  auto result = evaluate(std::move(source), centurion::lua::sandbox_limits{
                                                .memory_bytes_ = 64U * 1024U,
                                                .instructions_ = 1'000'000,
                                            });
  CHECK(result.status_ == centurion::workflow::evaluation_status::failed);
  REQUIRE(result.error_json_.has_value());
  CHECK(result.error_json_->find("lua_memory_limit") != std::string::npos);
}

TEST_CASE("sandboxed Lua rejects invalid result JSON", "[lua][sandbox][result]") {
  auto result = evaluate(R"lua(return workflow.complete("not-json"))lua");
  CHECK(result.status_ == centurion::workflow::evaluation_status::failed);
  REQUIRE(result.error_json_.has_value());
  CHECK(result.error_json_->find("invalid_workflow_result") != std::string::npos);
}
