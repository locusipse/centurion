// The replay backend (ADR-0124): the substitute `turn.call` answers from recordings, a miss fails `not_recorded`, and the
// substitutes for `agent.run` and `session.run` fail `not_replayable`. No model is called and no process is started: the
// recordings are in memory, and the capability holds no settings for a CLI.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.store;
import centurion.host.recording;
import centurion.host.replay;

namespace {

namespace cap    = centurion::engine::capability;
namespace json   = centurion::engine::json;
namespace rec    = centurion::host::recording;
namespace replay = centurion::host::replay;

constexpr auto grant =
    R"({"vendors":["claude"],"models":{"claude":["sonnet"]},"efforts":{"claude":["low"]},"max_budget_usd":0.5,"max_deadline_ms":600000})";

auto request(std::string_view text, std::string_view extra = R"(,"max_budget_usd":0.2,"deadline_ms":60000)") -> std::string {
  return std::format(
      R"({{"vendor":"claude","model":"sonnet","effort":"low","messages":[{{"role":"user","content":[{{"type":"text","text":"{}"}}]}}]{}}})",
      text, extra);
}

constexpr auto reply =
    R"({"outcome":"completed","stop_reason":"end_turn","content":[{"type":"text","text":"teal"}],"model_calls":[{"vendor":"claude","model":"claude-sonnet-5","usage":{"input_tokens":12,"output_tokens":3},"cost_usd":0.01,"billing":"cli_reported","latency_ms":900}]})";

auto recordings_of(std::vector<std::pair<std::string, std::string>> turns) -> std::shared_ptr<rec::file const> {
  auto entries = std::vector<rec::entry>{};
  for (auto const& [input, result] : turns) {
    auto const digest = rec::input_digest(input);
    REQUIRE(digest.has_value());
    entries.push_back({.input_sha256_ = *digest, .input_ = input, .result_ = result});
  }
  auto made = rec::make(std::move(entries));
  REQUIRE(made.has_value());
  return std::make_shared<rec::file const>(std::move(*made));
}

auto installed_context() -> cap::capability_context {
  auto context                = cap::capability_context{};
  context.run_id_             = "run-1";
  context.root_run_id_        = "run-1";
  context.activity_id_        = "activity-7";
  context.caller_.origin_     = centurion::engine::store::workflow_origin::file;
  context.granted_by_.origin_ = centurion::engine::store::workflow_origin::file;
  return context;
}

auto invoke(cap::capability& implementation, cap::capability_context context, std::string_view source, std::string_view limits)
    -> cap::call_outcome {
  auto data   = json::document::parse(source);
  auto bounds = json::document::parse(limits);
  REQUIRE(data.has_value());
  REQUIRE(bounds.has_value());
  auto executor = centurion::engine::async::manual_executor{};
  auto scope    = centurion::engine::async::task_scope{executor};
  auto result   = std::optional<cap::call_outcome>{};
  auto consume  = [&]() -> centurion::engine::async::task<void> {
    result = co_await implementation.call(std::move(context), data->root(), bounds->root());
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

} // namespace

TEST_CASE("the replay turn.call stands in for turn.call under its own label", "[replay_capability]") {
  auto const turn = replay::make_turn(recordings_of({}));
  CHECK(turn->descriptor().name_ == "turn.call");
  CHECK(turn->descriptor().implementation_ == "replay");
  CHECK(turn->descriptor().default_ == cap::call_default::once);
}

TEST_CASE("a turn whose key is recorded gets the recorded result, byte for byte", "[replay_capability]") {
  auto const turn  = replay::make_turn(recordings_of({{request("one"), reply}}));
  auto const asked = invoke(*turn, installed_context(), request("one"), grant);
  REQUIRE(asked.has_value());
  CHECK(json::minify(asked->value_.root()).value() == reply);
  CHECK(json::minify(asked->recorded_.root()).value() == reply);
}

TEST_CASE("the bounds of a call do not change its key", "[replay_capability]") {
  auto const turn  = replay::make_turn(recordings_of({{request("one"), reply}}));
  auto const other = invoke(*turn, installed_context(), request("one", R"(,"max_budget_usd":0.4,"deadline_ms":1000)"), grant);
  CHECK(other.has_value());
}

TEST_CASE("a turn that is not recorded fails not_recorded, naming the activity and the key", "[replay_capability]") {
  auto const turn   = replay::make_turn(recordings_of({{request("one"), reply}}));
  auto const missed = invoke(*turn, installed_context(), request("two"), grant);
  REQUIRE_FALSE(missed.has_value());
  CHECK(missed.error().code_ == "not_recorded");
  CHECK_FALSE(missed.error().retryable_);
  CHECK(missed.error().message_.contains("activity-7"));
  CHECK(missed.error().message_.contains(rec::input_digest(request("two")).value()));
  // The message names ids and a key, never the prompt.
  CHECK_FALSE(missed.error().message_.contains("two\""));
  // An empty file records nothing.
  auto const empty = invoke(*replay::make_turn(recordings_of({})), installed_context(), request("one"), grant);
  REQUIRE_FALSE(empty.has_value());
  CHECK(empty.error().code_ == "not_recorded");
}

TEST_CASE("replay admits and checks a turn as the real capability does", "[replay_capability]") {
  auto const turn = replay::make_turn(recordings_of({{request("one"), reply}}));
  // A run whose code was not installed from a bundle.
  auto script            = installed_context();
  script.caller_.origin_ = centurion::engine::store::workflow_origin::generated;
  auto const refused     = invoke(*turn, script, request("one"), grant);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == "turn_admission_refused");
  // A model the grant does not name.
  auto const model = invoke(
      *turn, installed_context(), request("one"),
      R"({"vendors":["claude"],"models":{"claude":["opus"]},"efforts":{"claude":["low"]},"max_budget_usd":0.5,"max_deadline_ms":600000})");
  REQUIRE_FALSE(model.has_value());
  CHECK(model.error().code_ == "turn_input_refused");
  // A stop before the call.
  auto source = std::stop_source{};
  source.request_stop();
  auto stopped          = installed_context();
  stopped.cancellation_ = source.get_token();
  CHECK_FALSE(invoke(*turn, stopped, request("one"), grant).has_value());
}

TEST_CASE("agent.run and session.run fail not_replayable in a replay runtime", "[replay_capability]") {
  auto const refusals = replay::make_refusals();
  REQUIRE(refusals.size() == 2);
  auto names = std::vector<std::string>{};
  for (auto const& each : refusals) {
    names.push_back(each->descriptor().name_);
    CHECK(each->descriptor().implementation_ == "replay");
    auto const called = invoke(*each, installed_context(), "{}", "{}");
    REQUIRE_FALSE(called.has_value());
    CHECK(called.error().code_ == "not_replayable");
    CHECK_FALSE(called.error().retryable_);
    CHECK(called.error().message_.contains(each->descriptor().name_));
  }
  std::ranges::sort(names);
  CHECK(names == std::vector<std::string>{"agent.run", "session.run"});
}
