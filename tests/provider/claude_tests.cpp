// The Claude adapter (plan 1045 task 6596), tested against streams recorded
// from Claude Code 2.1.282 in tests/provider/captures.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

import centurion.provider;
import std;

namespace {

using centurion::provider::blocked_by_text;
using centurion::provider::blocked_reason;
using centurion::provider::claude_argv;
using centurion::provider::claude_parser;
using centurion::provider::consume_transcript;
using centurion::provider::parse_request;
using centurion::provider::stream_verdict;

auto capture(std::string_view name) -> std::string {
  std::ifstream input(std::filesystem::path(CENTURION_PROVIDER_CAPTURES) / std::format("{}.jsonl", name), std::ios::binary);
  INFO(name);
  REQUIRE(input);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

auto parsed(std::string_view transcript) -> stream_verdict {
  auto parser = claude_parser();
  consume_transcript(*parser, transcript);
  return parser->verdict();
}

auto request_with(std::string_view brief, std::string_view access) -> centurion::provider::request {
  auto request = parse_request(
      "claude",
      std::format(R"json({{"vendor": "claude", "brief": "{}", "workspace": "w", "tool_access": "{}"}})json", brief, access));
  REQUIRE(request.has_value());
  return *request;
}

} // namespace

TEST_CASE("claude argv carries the documented flags, one tools token, and the brief last", "[provider][claude][6596]") {
  CHECK(claude_argv(request_with("summarise", "edit"), std::optional<std::string>{"opus"}) ==
        std::vector<std::string>{"--model", "opus", "-p", "--output-format", "stream-json", "--verbose", "--permission-mode",
                                 "dontAsk", "--allowedTools=Read,Grep,Glob,Edit,Write", "--", "summarise"});
  CHECK(claude_argv(request_with("summarise", "read-only"), std::nullopt) ==
        std::vector<std::string>{"-p", "--output-format", "stream-json", "--verbose", "--permission-mode", "dontAsk",
                                 "--allowedTools=Read,Grep,Glob", "--", "summarise"});
}

TEST_CASE("a brief that looks like a flag stays the final positional", "[provider][claude][6596]") {
  // Tech spec D10: option-like briefs cannot become flags. The `--` ends the
  // options, and the tools list is one token, so neither can absorb it.
  const auto argv = claude_argv(request_with("--dangerously-skip-permissions", "read-only"), std::nullopt);
  REQUIRE(argv.size() >= 2U);
  CHECK(argv[argv.size() - 2] == "--");
  CHECK(argv.back() == "--dangerously-skip-permissions");
  CHECK(std::ranges::count(argv, std::string{"--dangerously-skip-permissions"}) == 1);
}

TEST_CASE("a recorded success yields the result, session and usage", "[provider][claude][6596]") {
  const auto verdict = parsed(capture("claude-2.1.282-succeed"));
  CHECK(verdict.terminal_);
  CHECK_FALSE(verdict.terminal_error_);
  CHECK(verdict.final_text_ == std::optional<std::string>{"ok"});
  CHECK(verdict.session_id_ == std::optional<std::string>{"0380a604-7eb8-4093-83ae-05e315012b06"});
  REQUIRE(verdict.usage_.has_value());
  CHECK(verdict.usage_->input_tokens_ == std::optional<std::uint64_t>{2U});
  CHECK(verdict.usage_->output_tokens_ == std::optional<std::uint64_t>{4U});
  CHECK(verdict.usage_->cache_read_tokens_ == std::optional<std::uint64_t>{11'796U});
  CHECK(verdict.usage_->cache_creation_tokens_ == std::optional<std::uint64_t>{13'511U});
  REQUIRE(verdict.usage_->cost_usd_.has_value());
  CHECK_THAT(*verdict.usage_->cost_usd_, Catch::Matchers::WithinRel(0.1105352, 1e-9));
  // The routine rate-limit event with status "allowed" is in this stream.
  CHECK_FALSE(verdict.blocked_.has_value());
}

TEST_CASE("a recorded authentication failure is blocked from its first retry", "[provider][claude][6596]") {
  const auto transcript = capture("claude-2.1.282-blocked-auth");

  // The whole stream: terminal, an error, blocked on authentication with 401.
  const auto full = parsed(transcript);
  CHECK(full.terminal_);
  CHECK(full.terminal_error_);
  CHECK_FALSE(full.final_text_.has_value());
  CHECK(full.blocked_ == std::optional{blocked_reason::authentication});
  CHECK(full.error_status_ == std::optional{401});

  // Only the first two lines, init and the first api_retry: blocked ALREADY,
  // with no terminal object. This is what spares a caller the ~3 minutes of
  // backoff the real CLI spends before its terminal result.
  auto       parser = claude_parser();
  const auto first  = transcript.find('\n');
  const auto second = transcript.find('\n', first + 1);
  consume_transcript(*parser, std::string_view(transcript).substr(0, second));
  CHECK(parser->verdict().blocked_ == std::optional{blocked_reason::authentication});
  CHECK(parser->verdict().error_status_ == std::optional{401});
  CHECK_FALSE(parser->verdict().terminal_);
}

TEST_CASE("a rejected rate-limit status or a 429 retry blocks on rate limit", "[provider][claude][6596]") {
  CHECK(parsed(R"({"type":"rate_limit_event","rate_limit_info":{"status":"rejected"}})").blocked_ ==
        std::optional{blocked_reason::rate_limit});
  CHECK(parsed(R"({"type":"system","subtype":"api_retry","attempt":1,"error_status":429,"error":"rate_limit"})").blocked_ ==
        std::optional{blocked_reason::rate_limit});
  // Routine telemetry is not a refusal, whichever "allowed" it reports.
  CHECK_FALSE(parsed(R"({"type":"rate_limit_event","rate_limit_info":{"status":"allowed_warning"}})").blocked_.has_value());
  // A retry for a server error is not a refusal either.
  CHECK_FALSE(parsed(R"({"type":"system","subtype":"api_retry","attempt":1,"error_status":529,"error":"overloaded"})")
                  .blocked_.has_value());
}

TEST_CASE("an error result with no status falls back to its text", "[provider][claude][6596]") {
  const auto verdict =
      parsed(R"({"type":"result","subtype":"success","is_error":true,"result":"Claude AI usage limit reached: session limit"})");
  CHECK(verdict.terminal_error_);
  CHECK(verdict.blocked_ == std::optional{blocked_reason::rate_limit});
  CHECK_FALSE(verdict.error_status_.has_value());
  // An error that names no refusal is an error, not a block.
  CHECK_FALSE(parsed(R"({"type":"result","subtype":"error_during_execution","is_error":true,"result":"tool crashed"})")
                  .blocked_.has_value());
}

TEST_CASE("textual blocked detection never matches the bare rate_limit token", "[provider][claude][6596]") {
  CHECK(blocked_by_text("Session limit reached") == std::optional{blocked_reason::rate_limit});
  CHECK(blocked_by_text("API Error: Rate limit exceeded") == std::optional{blocked_reason::rate_limit});
  CHECK(blocked_by_text("rate limit reached for this org") == std::optional{blocked_reason::rate_limit});
  CHECK(blocked_by_text(R"({"api_error_status": 429})") == std::optional{blocked_reason::rate_limit});
  CHECK_FALSE(blocked_by_text(R"({"type":"rate_limit_event","rate_limit_info":{"status":"allowed"}})").has_value());
  CHECK_FALSE(blocked_by_text("rate_limit").has_value());
  CHECK_FALSE(blocked_by_text(R"({"api_error_status": 500})").has_value());
}

TEST_CASE("the last result wins, and a stream without one is not terminal", "[provider][claude][6596]") {
  const auto twice = parsed("{\"type\":\"result\",\"is_error\":false,\"result\":\"first\"}\n{\"type\":\"result\",\"is_error\":"
                            "false,\"result\":\"second\"}\n");
  CHECK(twice.final_text_ == std::optional<std::string>{"second"});

  // Exit zero proves nothing without a terminal object (tech spec D9).
  const auto no_result = parsed(R"({"type":"system","subtype":"init","session_id":"s"})");
  CHECK_FALSE(no_result.terminal_);
  CHECK(no_result.session_id_ == std::optional<std::string>{"s"});
}

TEST_CASE("a line that is not JSON is ignored rather than fatal", "[provider][claude][6596]") {
  const auto verdict = parsed("not json\n{\"type\":\"result\",\"is_error\":false,\"result\":\"ok\"}\n{truncated");
  CHECK(verdict.terminal_);
  CHECK(verdict.final_text_ == std::optional<std::string>{"ok"});
}
