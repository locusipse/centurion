#include <catch2/catch_test_macros.hpp>

import std;
import centurion.capabilities.session_stdout;
#ifdef CENTURION_IMPULSOR_SESSION
import centurion.capabilities.session_codex_rollout;
#endif

namespace {

using centurion::capabilities::session_stdout::classify;
using centurion::capabilities::session_stdout::outcome;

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
  centurion::capabilities::session_stdout::measurements values;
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
  using namespace centurion::capabilities::session_codex_rollout;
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

namespace {

namespace ss = centurion::capabilities::session_stdout;

// A Claude stream with text, thinking, a Read that ran, a Bash that failed, usage on each message, and its result.
constexpr auto claude_live =
    R"({"type":"system","subtype":"init","session_id":"s"}
{"type":"assistant","message":{"id":"m1","content":[{"type":"thinking","thinking":"PRIVATE-THOUGHT"}],"usage":{"input_tokens":10,"output_tokens":2}}}
{"type":"assistant","message":{"id":"m1","content":[{"type":"text","text":"Looking at the file. "}],"usage":{"input_tokens":10,"output_tokens":5}}}
{"type":"assistant","message":{"id":"m1","content":[{"type":"tool_use","id":"t1","name":"Read","input":{"file_path":"a.txt"}}],"usage":{"input_tokens":10,"output_tokens":9}}}
{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t1","content":"FILE-CONTENT"}]}}
{"type":"assistant","message":{"id":"m2","content":[{"type":"tool_use","id":"t2","name":"Bash","input":{"command":"make test SECRET-ARG"}}],"usage":{"input_tokens":20,"output_tokens":4,"cache_read_input_tokens":7}}}
{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"t2","is_error":true,"content":"Exit code 2"}]}}
{"type":"assistant","message":{"id":"m3","content":[{"type":"text","text":"Done."}],"usage":{"input_tokens":30,"output_tokens":1}}}
{"type":"result","subtype":"success","session_id":"s","is_error":false,"result":"Done.","permission_denials":[],"usage":{"input_tokens":60,"output_tokens":14}}
)";

constexpr auto codex_live = R"({"type":"thread.started","thread_id":"thread-fixture"}
{"type":"turn.started"}
{"type":"item.started","item":{"id":"c1","type":"command_execution","command":"ls -la SECRET-ARG","status":"in_progress"}}
{"type":"item.completed","item":{"id":"c1","type":"command_execution","command":"ls -la SECRET-ARG","exit_code":0,"status":"completed"}}
{"type":"item.completed","item":{"id":"r1","type":"reasoning","text":"PRIVATE-THOUGHT"}}
{"type":"item.completed","item":{"id":"a1","type":"agent_message","text":"First."}}
{"type":"item.completed","item":{"id":"a2","type":"agent_message","text":"Second."}}
{"type":"turn.completed","usage":{"input_tokens":2,"cached_input_tokens":1,"output_tokens":3}}
)";

// Feeds @p bytes in pieces of @p size through a line splitter.
template <typename Reader> auto read_in_pieces(std::string_view bytes, std::size_t size, Reader& reader) -> void {
  auto split = ss::line_splitter{};
  auto each  = [&](std::string_view line) { (void)reader.line(line); };
  for (std::size_t at = 0; at < bytes.size(); at += size) {
    split.feed(bytes.substr(at, size), each);
  }
  split.finish(each);
}

} // namespace

TEST_CASE("the incremental readers end where the whole-buffer readers do, however the stream is cut", "[host][session_stdout]") {
  auto const whole = ss::read_claude_stream(claude_live, 1U << 20U);
  REQUIRE(whole.valid_);
  auto const codex_whole = ss::read_codex(codex_live, 1U << 20U);
  REQUIRE(codex_whole.outcome_ == outcome::completed);
  for (auto const size : {std::size_t{1}, std::size_t{7}, std::size_t{64}, std::size_t{4096}}) {
    INFO(size);
    auto claude = ss::claude_reader{};
    read_in_pieces(claude_live, size, claude);
    auto const read = claude.finish();
    CHECK(read.valid_);
    CHECK(read.result_ == whole.result_);
    CHECK(read.tools_.size() == whole.tools_.size());
    CHECK(read.commands_.size() == whole.commands_.size());
    auto codex = ss::codex_reader{};
    read_in_pieces(codex_live, size, codex);
    auto const turn = codex.finish();
    CHECK(turn.outcome_ == codex_whole.outcome_);
    CHECK(turn.message_ == codex_whole.message_);
    CHECK(turn.commands_.size() == codex_whole.commands_.size());
    CHECK(turn.usage_.output_tokens_ == codex_whole.usage_.output_tokens_);
  }
  // A stream that breaks the grammar is as broken read in pieces.
  auto broken = ss::claude_reader{};
  read_in_pieces(std::string{claude_live} + "{\"type\":\"assistant\"}\n", 5, broken);
  CHECK_FALSE(broken.finish().valid_);
}

TEST_CASE("a running Claude stream shows its text, tool uses and usage, never thinking text, a result or a command's "
          "arguments",
          "[host][session_stdout]") {
  auto       reader = ss::claude_reader{};
  auto       split  = ss::line_splitter{};
  auto const lines  = std::string_view{claude_live};
  auto       seen   = std::vector<ss::live_progress>{};
  split.feed(lines, [&](std::string_view line) {
    REQUIRE(reader.line(line));
    seen.push_back(reader.progress());
  });
  REQUIRE(seen.size() == 9);
  // After the Read was asked for and before it was answered.
  CHECK(seen[3].text_ == "Looking at the file. ");
  REQUIRE(seen[3].tools_.size() == 1);
  CHECK(seen[3].tools_[0].tool_ == "Read");
  CHECK(seen[3].tools_[0].fields_.file_path_ == "a.txt");
  CHECK(seen[3].tools_[0].status_ == "asked");
  CHECK(seen[3].usage_.output_tokens_ == 9); // one message reported three times counts once
  CHECK(seen[4].tools_[0].status_ == "ran");
  // The Bash call names its program only, and failed.
  REQUIRE(seen[6].tools_.size() == 2);
  CHECK(seen[6].tools_[1].tool_ == "Bash");
  CHECK(seen[6].tools_[1].program_ == "make");
  CHECK(seen[6].tools_[1].status_ == "failed");
  CHECK(seen[6].usage_.output_tokens_ == 13);
  CHECK(seen[6].usage_.cache_read_tokens_ == 7);
  CHECK(seen[7].text_ == "Looking at the file. Done.");
  // The result's usage is the final one.
  CHECK(seen[8].usage_.output_tokens_ == 14);
  for (auto const& each : seen) {
    CHECK_FALSE(each.text_.contains("PRIVATE-THOUGHT"));
    CHECK_FALSE(each.text_.contains("FILE-CONTENT"));
    for (auto const& use : each.tools_) {
      CHECK_FALSE(use.program_.value_or("").contains("SECRET-ARG"));
    }
  }
}

TEST_CASE("a running Codex stream shows its messages and commands, never its reasoning or arguments", "[host][session_stdout]") {
  auto reader = ss::codex_reader{};
  auto split  = ss::line_splitter{};
  auto seen   = std::vector<ss::live_progress>{};
  split.feed(codex_live, [&](std::string_view line) {
    REQUIRE(reader.line(line));
    seen.push_back(reader.progress());
  });
  REQUIRE(seen.size() == 8);
  REQUIRE(seen[2].tools_.size() == 1);
  CHECK(seen[2].tools_[0].tool_ == "command");
  CHECK(seen[2].tools_[0].program_ == "ls");
  CHECK(seen[2].tools_[0].status_ == "asked");
  CHECK(seen[3].tools_[0].status_ == "ran");
  CHECK(seen[4].text_.empty());
  // The last agent message is the reply; the one before it is text.
  CHECK(seen[5].text_.empty());
  CHECK(seen[5].reply_ == "First.");
  CHECK(seen[6].text_ == "First.");
  CHECK(seen[6].reply_ == "Second.");
  CHECK_FALSE(seen[6].usage_.output_tokens_.has_value());
  CHECK(seen[7].usage_.output_tokens_ == 3);
}

TEST_CASE("the text tail keeps the last 4 KiB and never starts inside a character", "[host][session_stdout]") {
  auto tail = std::string{};
  ss::keep_tail(tail, std::string(4000, 'a'));
  ss::keep_tail(tail, "é"); // two bytes
  ss::keep_tail(tail, std::string(200, 'b'));
  CHECK(tail.size() <= ss::max_live_text_bytes);
  CHECK(tail.ends_with(std::string(200, 'b')));
  auto mid = std::string{};
  ss::keep_tail(mid, "é" + std::string(4095, 'c')); // the cut falls inside é
  CHECK(mid == std::string(4095, 'c'));
}

TEST_CASE("with partial messages Claude's text and reply arrive as written, once, and StructuredOutput is no tool use",
          "[host][session_stdout]") {
  constexpr auto partial = std::string_view{
      R"({"type":"system","subtype":"init","session_id":"s","tools":[],"model":"m"})"
      "\n"
      R"({"type":"stream_event","event":{"type":"message_start","message":{"id":"msg_1","content":[]}}})"
      "\n"
      R"({"type":"stream_event","event":{"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}}})"
      "\n"
      R"({"type":"stream_event","event":{"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"PRIVATE"}}})"
      "\n"
      R"({"type":"stream_event","event":{"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}}})"
      "\n"
      R"({"type":"stream_event","event":{"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"Look"}}})"
      "\n"
      R"({"type":"stream_event","event":{"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"ing."}}})"
      "\n"
      R"({"type":"assistant","message":{"id":"msg_1","content":[{"type":"text","text":"Looking."}]}})"
      "\n"
      R"({"type":"stream_event","event":{"type":"content_block_start","index":2,"content_block":{"type":"tool_use","id":"t9","name":"StructuredOutput","input":{}}}})"
      "\n"
      R"({"type":"stream_event","event":{"type":"content_block_delta","index":2,"delta":{"type":"input_json_delta","partial_json":"{\"answer\":"}}})"
      "\n"
      R"({"type":"assistant","message":{"id":"msg_1","content":[{"type":"tool_use","id":"t9","name":"StructuredOutput","input":{"answer":"teal","tool_calls":null}}]}})"
      "\n"};
  auto reader = ss::claude_reader{};
  auto seen   = std::vector<ss::live_progress>{};
  auto split  = ss::line_splitter{};
  split.feed(partial, [&](std::string_view line) {
    REQUIRE(reader.line(line));
    seen.push_back(reader.progress());
  });
  REQUIRE(seen.size() == 11);
  CHECK(seen[5].text_ == "Look");
  CHECK(seen[6].text_ == "Looking.");
  CHECK(seen[7].text_ == "Looking."); // the assistant line adds nothing the deltas gave
  CHECK(seen[9].reply_partial_ == R"({"answer":)");
  CHECK(seen[9].reply_.empty());
  CHECK(seen[10].reply_ == R"({"answer":"teal","tool_calls":null})");
  CHECK(seen[10].reply_partial_.empty());
  CHECK(seen[10].tools_.empty());
  for (auto const& each : seen) {
    CHECK_FALSE(each.text_.contains("PRIVATE"));
  }
}
