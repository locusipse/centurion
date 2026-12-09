#include <catch2/catch_test_macros.hpp>

import std;
import centurion.host.session_stdout;
#ifdef CENTURION_IMPULSOR_SESSION
import centurion.host.session_codex_rollout;
#endif

namespace {

using centurion::host::session_stdout::classify;
using centurion::host::session_stdout::outcome;

constexpr auto codex_prefix = R"({"type":"thread.started","thread_id":"thread-fixture"}
{"type":"turn.started"}
)";
constexpr auto codex_completed =
    R"({"type":"turn.completed","usage":{"input_tokens":2,"cached_input_tokens":1,"output_tokens":3}})";
constexpr auto claude_completed =
    R"({"type":"result","subtype":"success","session_id":"session-fixture","is_error":false,"result":"done","permission_denials":[]})";

} // namespace

TEST_CASE("Codex stdout establishes completion only for an ordered JSONL turn", "[host][session_stdout]") {
  auto const prefix = std::string{codex_prefix};

  CHECK(classify("codex", prefix + codex_completed + "\n") == outcome::completed);
  CHECK(classify("codex", prefix + codex_completed) == outcome::completed);
  CHECK(
      classify("codex",
               prefix +
                   R"({"type":"item.completed","item":{"id":"item_0","type":"agent_message","text":"quoted \"key\": {data}"}})" +
                   "\r\n" + codex_completed + "\r\n") == outcome::completed);
  CHECK(classify("codex", prefix + R"({"type":"item.completed","item":{"id":"item_0","type":"error","message":"warning"}})" +
                              "\n" + codex_completed) == outcome::completed);

  CHECK(classify("codex", codex_completed) == outcome::invalid);
  CHECK(classify("codex", prefix) == outcome::invalid);
  CHECK(classify("codex", prefix + "{\"type\":\"turn.completed\"") == outcome::invalid);
  CHECK(
      classify("codex",
               prefix + R"({"type":"turn.completed","usage":{"input_tokens":"2","cached_input_tokens":0,"output_tokens":1}})") ==
      outcome::invalid);
  CHECK(classify("codex",
                 prefix + R"({"type":"turn.completed","usage":{"input_tokens":-1,"cached_input_tokens":0,"output_tokens":1}})") ==
        outcome::invalid);
  CHECK(classify("codex", prefix + R"({"type":"turn.started"})" + "\n" + codex_completed) == outcome::invalid);
  CHECK(classify("codex", prefix + "\n" + codex_completed) == outcome::invalid);
  CHECK(classify("codex", prefix + R"({"type":"unknown"})" + "\n" + codex_completed) == outcome::invalid);
  CHECK(classify("codex", prefix + R"({"type":"item.completed","item":"done"})" + "\n" + codex_completed) == outcome::invalid);
  CHECK(classify("codex", prefix + codex_completed + "\n" + codex_completed) == outcome::invalid);
  CHECK(classify("codex", prefix + codex_completed + "\ntrailing terminal noise") == outcome::invalid);
  CHECK(
      classify(
          "codex",
          prefix +
              R"({"type":"error","message":"fatal","\u0074ype":"turn.completed","usage":{"input_tokens":2,"cached_input_tokens":1,"output_tokens":3}})") ==
      outcome::invalid);
}

TEST_CASE("Codex distinguishes stream errors and failed turns from completion", "[host][session_stdout]") {
  auto const prefix = std::string{codex_prefix};
  auto const error  = R"({"type":"error","message":"fatal"})";
  auto const failed = R"({"type":"turn.failed","error":{"message":"failed"}})";

  CHECK(classify("codex", prefix + failed) == outcome::failed);
  CHECK(classify("codex", prefix + error) == outcome::failed);
  CHECK(classify("codex", prefix + error + "\n" + failed) == outcome::failed);
  CHECK(classify("codex", error) == outcome::failed);
  CHECK(classify("codex", prefix + error + "\n" + codex_completed) == outcome::invalid);
  CHECK(classify("codex", prefix + codex_completed + "\n" + error) == outcome::invalid);
  CHECK(classify("codex", prefix + R"({"type":"turn.failed","error":{}})") == outcome::invalid);
}

TEST_CASE("Claude stdout establishes completion only for one successful result object", "[host][session_stdout]") {
  CHECK(classify("claude", claude_completed) == outcome::completed);
  CHECK(classify("claude", std::string{" \r\n"} + claude_completed + "\r\n") == outcome::completed);
  CHECK(classify("claude", std::string{claude_completed} + "\n" + claude_completed) == outcome::invalid);
  CHECK(classify("claude", std::string{"["} + claude_completed + "]") == outcome::invalid);
  CHECK(classify("claude", std::string{claude_completed} + "\nstdout noise") == outcome::invalid);
  CHECK(classify("claude", R"({"type":"assistant","message":"done"})") == outcome::invalid);
  CHECK(
      classify(
          "claude",
          R"({"type":"result","subtype":"success","session_id":"session","is_error":"false","result":"done","permission_denials":[]})") ==
      outcome::invalid);
  CHECK(
      classify(
          "claude",
          R"({"type":"result","subtype":"success","session_id":"session","is_error":true,"is_error":false,"result":"done","permission_denials":[]})") ==
      outcome::invalid);
  CHECK(
      classify(
          "claude",
          R"({"type":"result","subtype":"success","session_id":"session","is_error":false,"result":"done","permission_denials":{}})") ==
      outcome::invalid);
  CHECK(classify("claude", R"({"type":"result","subtype":"success","session_id":"session","is_error":false,"result":"done"})") ==
        outcome::invalid);
  CHECK(classify("claude", R"({"type":"result","subtype":"success","is_error":false,"result":"done","permission_denials":[]})") ==
        outcome::invalid);
  CHECK(
      classify(
          "claude",
          R"({"type":"result","subtype":"success","session_id":"session","is_error":false,"result":{},"permission_denials":[]})") ==
      outcome::invalid);
}

TEST_CASE("Claude errors and permission denials do not establish completion", "[host][session_stdout]") {
  CHECK(
      classify(
          "claude",
          R"({"type":"result","subtype":"success","session_id":"session","is_error":true,"result":"error text","permission_denials":[]})") ==
      outcome::failed);
  CHECK(
      classify(
          "claude",
          R"({"type":"result","subtype":"success","session_id":"session","is_error":false,"result":"done","permission_denials":[{"tool_name":"Write","tool_use_id":"tool-fixture","tool_input":{}}]})") ==
      outcome::blocked);
  CHECK(
      classify(
          "claude",
          R"({"type":"result","subtype":"error_max_turns","session_id":"session","is_error":false,"errors":["lost"],"permission_denials":[]})") ==
      outcome::failed);
  CHECK(
      classify(
          "claude",
          R"({"type":"result","subtype":"unrecognized","session_id":"session","is_error":false,"result":"done","permission_denials":[]})") ==
      outcome::invalid);
}

TEST_CASE("stdout classification rejects cross-vendor, empty and overlong inputs", "[host][session_stdout]") {
  CHECK(classify("unknown", claude_completed) == outcome::invalid);
  CHECK(classify("codex", claude_completed) == outcome::invalid);
  CHECK(classify("claude", "") == outcome::invalid);
  auto const overlong = std::string{claude_completed} + std::string(4 * 1024 * 1024, ' ');
  CHECK(classify("claude", overlong) == outcome::invalid);
}

TEST_CASE("Only validated completion publishes numeric vendor measurements", "[host][session_stdout]") {
  centurion::host::session_stdout::measurements values;
  CHECK(classify("codex", std::string{codex_prefix} + codex_completed, &values) == outcome::completed);
  CHECK(values.input_tokens_ == 2);
  CHECK(values.cache_read_tokens_ == 1);
  CHECK(values.output_tokens_ == 3);
  CHECK_FALSE(values.cost_usd_);
  CHECK(classify("codex", std::string{codex_prefix} + codex_completed + "\nmalformed", &values) == outcome::invalid);
  CHECK_FALSE(values.input_tokens_);
  auto const measured =
      R"({"type":"result","subtype":"success","session_id":"fixture","is_error":false,"result":"done","permission_denials":[],"usage":{"input_tokens":0,"output_tokens":3,"cache_creation_input_tokens":4,"cache_read_input_tokens":5},"total_cost_usd":0})";
  CHECK(classify("claude", measured, &values) == outcome::completed);
  CHECK(values.input_tokens_ == 0);
  CHECK(values.output_tokens_ == 3);
  CHECK(values.cache_write_tokens_ == 4);
  CHECK(values.cache_read_tokens_ == 5);
  CHECK(values.cost_usd_ == 0);
  CHECK(classify("claude", claude_completed, &values) == outcome::completed);
  CHECK_FALSE(values.cost_usd_);
  CHECK_FALSE(values.input_tokens_);
}

#ifdef CENTURION_IMPULSOR_SESSION
TEST_CASE("reviewed exec corroborates the completed stdout thread and its time interval", "[host][session_stdout]") {
  using namespace centurion::host::session_codex_rollout;
  auto const prefix = std::string{R"({"type":"thread.started","thread_id":"01a25626-45b0-7275-b205-3080af797985"}
{"type":"turn.started"}
)"};
  auto       thread = std::string{};
  REQUIRE(classify("codex", prefix + codex_completed, nullptr, &thread) == outcome::completed);
  CHECK(thread == "01a25626-45b0-7275-b205-3080af797985");
  auto observed = evidence{.session_       = thread,
                           .turn_          = "01a25626-45b1-7cfe-8abc-b9d8e14442f5",
                           .prompt_sha256_ = std::string(64, 'a'),
                           .completed_     = true,
                           .present_       = true,
                           .timing_        = turn_interval{1796733000000, 1796733000100}};
  CHECK(corroborates_exec(observed, thread, std::string(64, 'a')));
  CHECK_FALSE(corroborates_exec(observed, "01a25626-45b0-7275-b205-3080af797986", std::string(64, 'a')));
  CHECK_FALSE(corroborates_exec(observed, thread, std::string(64, 'b')));
  observed.timing_ = turn_interval{1796733000100, 1796733000100};
  CHECK_FALSE(corroborates_exec(observed, thread, std::string(64, 'a')));
  observed.timing_.reset();
  CHECK_FALSE(corroborates_exec(observed, thread, std::string(64, 'a')));
  CHECK(classify("codex", prefix, nullptr, &thread) == outcome::invalid);
  CHECK(thread.empty());
}
#endif
