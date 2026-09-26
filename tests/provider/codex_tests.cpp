// The Codex adapter (plan 1045 task 6597), tested against streams recorded
// from codex-cli 0.157.0 in tests/provider/captures.

#include <catch2/catch_test_macros.hpp>

import centurion.provider;
import std;

namespace {

using centurion::provider::blocked_reason;
using centurion::provider::codex_argv;
using centurion::provider::codex_parser;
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
  auto parser = codex_parser();
  consume_transcript(*parser, transcript);
  return parser->verdict();
}

auto request_with(std::string_view brief, std::string_view access) -> centurion::provider::request {
  auto request =
      parse_request("codex", std::format(R"json({{"vendor": "codex", "brief": "{}", "workspace": "w", "tool_access": "{}"}})json",
                                         brief, access));
  REQUIRE(request.has_value());
  return *request;
}

} // namespace

TEST_CASE("codex argv selects the sandbox from tool access and puts the brief last", "[provider][codex][6597]") {
  CHECK(codex_argv(request_with("summarise", "read-only"), std::nullopt) ==
        std::vector<std::string>{"exec", "--json", "--sandbox", "read-only", "--", "summarise"});
  CHECK(codex_argv(request_with("fix it", "edit"), std::optional<std::string>{"gpt-5"}) ==
        std::vector<std::string>{"exec", "--model", "gpt-5", "--json", "--sandbox", "workspace-write", "--", "fix it"});
  // Verified against codex-cli 0.157.0: after `--`, "--help" was taken as the
  // prompt and sent to the API rather than printing help.
  CHECK(codex_argv(request_with("--help", "read-only"), std::nullopt).back() == "--help");
}

TEST_CASE("a recorded Codex success yields the message, thread and usage", "[provider][codex][6597]") {
  const auto verdict = parsed(capture("codex-0.157.0-succeed"));
  CHECK(verdict.terminal_);
  CHECK_FALSE(verdict.terminal_error_);
  CHECK(verdict.final_text_ == std::optional<std::string>{"ok"});
  CHECK(verdict.session_id_ == std::optional<std::string>{"01a0da75-022d-7f13-a7b5-a21392dd67b0"});
  REQUIRE(verdict.usage_.has_value());
  CHECK(verdict.usage_->input_tokens_ == std::optional<std::uint64_t>{19'016U});
  CHECK(verdict.usage_->output_tokens_ == std::optional<std::uint64_t>{5U});
  CHECK(verdict.usage_->cache_read_tokens_ == std::optional<std::uint64_t>{0U});
  // Codex reports no cost; absent means unknown, never zero.
  CHECK_FALSE(verdict.usage_->cost_usd_.has_value());
  CHECK_FALSE(verdict.blocked_.has_value());
}

TEST_CASE("a recorded Codex authentication failure is blocked from its first reconnect", "[provider][codex][6597]") {
  const auto transcript = capture("codex-0.157.0-blocked-auth");
  const auto full       = parsed(transcript);
  CHECK(full.terminal_);
  CHECK(full.terminal_error_);
  CHECK_FALSE(full.final_text_.has_value());
  CHECK(full.blocked_ == std::optional{blocked_reason::authentication});
  CHECK(full.error_status_ == std::optional{401});

  // thread.started, turn.started, and the first "Reconnecting..." error:
  // blocked already, long before turn.failed.
  auto        parser = codex_parser();
  std::size_t end    = 0;
  for (int line = 0; line < 3; ++line) {
    end = transcript.find('\n', end) + 1;
  }
  consume_transcript(*parser, std::string_view(transcript).substr(0, end));
  CHECK(parser->verdict().blocked_ == std::optional{blocked_reason::authentication});
  CHECK_FALSE(parser->verdict().terminal_);
}

TEST_CASE("Codex refusals are read from the status in the message", "[provider][codex][6597]") {
  CHECK(parsed(R"j({"type":"error","message":"Reconnecting... 1/5 (unexpected status 429 Too Many Requests)"})j").blocked_ ==
        std::optional{blocked_reason::rate_limit});
  CHECK(parsed(R"j({"type":"error","message":"unexpected status 403 Forbidden"})j").blocked_ ==
        std::optional{blocked_reason::authentication});
  // A server error or a dropped stream is a failure, not a refusal.
  CHECK_FALSE(parsed(R"j({"type":"error","message":"unexpected status 503 Service Unavailable"})j").blocked_.has_value());
  CHECK_FALSE(parsed(R"j({"type":"error","message":"stream disconnected before completion"})j").blocked_.has_value());
  // A turn.failed carrying the status blocks even with no prior error event.
  const auto failed = parsed(R"j({"type":"turn.failed","error":{"message":"unexpected status 401 Unauthorized"}})j");
  CHECK(failed.terminal_error_);
  CHECK(failed.blocked_ == std::optional{blocked_reason::authentication});
}

TEST_CASE("the last agent message is the answer, and only turn.completed is success", "[provider][codex][6597]") {
  const auto two = parsed("{\"type\":\"item.completed\",\"item\":{\"type\":\"agent_message\",\"text\":\"draft\"}}\n"
                          "{\"type\":\"item.completed\",\"item\":{\"type\":\"reasoning\",\"text\":\"thinking\"}}\n"
                          "{\"type\":\"item.completed\",\"item\":{\"type\":\"agent_message\",\"text\":\"final\"}}\n"
                          "{\"type\":\"turn.completed\",\"usage\":{\"input_tokens\":1,\"output_tokens\":2}}\n");
  CHECK(two.final_text_ == std::optional<std::string>{"final"});

  // A message with no turn.completed proves nothing (tech spec D9).
  const auto unfinished = parsed(R"j({"type":"item.completed","item":{"type":"agent_message","text":"ok"}})j");
  CHECK_FALSE(unfinished.terminal_);
  CHECK_FALSE(unfinished.final_text_.has_value());
}
