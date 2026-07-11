#include <catch2/catch_test_macros.hpp>

import centurion.async;
import centurion.lua;
import centurion.store;
import centurion.workflow;
import std;

namespace {

auto context_with_source(std::string source) -> centurion::workflow::evaluation_context {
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
              .input_json_            = "{}",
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
      .history_ = {},
  };
}

auto consume(centurion::workflow::evaluator evaluator, centurion::workflow::evaluation_context context,
             std::optional<centurion::workflow::evaluation_result>& result) -> centurion::async::task<void> {
  result = co_await evaluator(std::move(context));
}

auto evaluate(std::string source, centurion::lua::sandbox_limits limits = {}) -> centurion::workflow::evaluation_result {
  auto evaluator = centurion::lua::make_evaluator(limits);
  REQUIRE(evaluator.has_value());
  centurion::async::manual_executor                     executor;
  centurion::async::task_scope                          scope(executor);
  std::optional<centurion::workflow::evaluation_result> result;
  REQUIRE(scope.spawn(consume(*evaluator, context_with_source(std::move(source)), result)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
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
