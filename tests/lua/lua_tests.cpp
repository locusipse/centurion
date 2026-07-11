#include <catch2/catch_test_macros.hpp>

import centurion.async;
import centurion.lua;
import centurion.store;
import centurion.workflow;
import std;

namespace {

auto context_with_source(std::string source, std::string input_json = "{}",
                         std::vector<centurion::store::activity> activities = {}) -> centurion::workflow::evaluation_context {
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
              .id_                    = "019e0000-0000-7000-8000-000000000010",
              .definition_id_         = "019e0000-0000-7000-8000-000000000001",
              .parent_run_id_         = std::nullopt,
              .root_run_id_           = "019e0000-0000-7000-8000-000000000010",
              .continued_from_run_id_ = std::nullopt,
              .history_generation_    = 0,
              .parent_command_key_    = std::nullopt,
              .status_                = centurion::store::run_status::running,
              .input_json_            = std::move(input_json),
              .result_json_           = std::nullopt,
              .error_json_            = std::nullopt,
              .policy_snapshot_json_  = "{}",
              .budget_snapshot_json_  = "{}",
              .auto_resume_           = true,
              .replay_count_          = 0,
              .resume_count_          = 0,
              .last_event_sequence_   = 1,
              .started_at_            = std::nullopt,
              .suspended_at_          = std::nullopt,
              .completed_at_          = std::nullopt,
              .created_at_            = {},
              .updated_at_            = {},
          },
      .history_    = {},
      .activities_ = std::move(activities),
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
      .attempt_count_              = 1,
      .created_at_                 = {},
      .started_at_                 = std::nullopt,
      .completed_at_               = std::nullopt,
  };
}

auto consume(centurion::workflow::evaluator evaluator, centurion::workflow::evaluation_context context,
             std::optional<centurion::workflow::evaluation_result>& result) -> centurion::async::task<void> {
  result = co_await evaluator(std::move(context));
}

auto evaluate(std::string source, centurion::lua::sandbox_limits limits = {},
              centurion::lua::host_api api = centurion::lua::host_api::completion_v0, std::string input_json = "{}",
              std::vector<centurion::store::activity> activities = {}) -> centurion::workflow::evaluation_result {
  auto evaluator = centurion::lua::make_evaluator(api, limits);
  REQUIRE(evaluator.has_value());
  centurion::async::manual_executor                     executor;
  centurion::async::task_scope                          scope(executor);
  std::optional<centurion::workflow::evaluation_result> result;
  REQUIRE(scope.spawn(
      consume(*evaluator, context_with_source(std::move(source), std::move(input_json), std::move(activities)), result)));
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
