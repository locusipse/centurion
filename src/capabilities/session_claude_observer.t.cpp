#include <catch2/catch_test_macros.hpp>

import centurion.engine.crypto;
import centurion.capabilities.session_claude_observer;
import centurion.capabilities.session_turn;
import std;

namespace {

namespace observer = centurion::capabilities::session_claude_observer;
namespace turn     = centurion::capabilities::session_turn;

constexpr auto session    = "8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123";
constexpr auto local_turn = "colours-T-001";
constexpr auto prompt     = "Append one red line to NOTES.md.";
constexpr auto start =
    R"({"hook_event_name":"SessionStart","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","source":"startup"})";
constexpr auto stop =
    R"({"hook_event_name":"Stop","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","stop_hook_active":false})";
constexpr auto permission = R"({"hook_event_name":"PermissionRequest","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123"})";

auto submit_record(std::string_view digest) -> std::string {
  return std::format(R"({{"hook_event_name":"UserPromptSubmit","session_id":"{}","prompt_sha256":"{}"}})", session, digest);
}

auto observe(turn::gate& gate, std::string_view record, std::string_view turn_id = local_turn) -> void {
  auto event = observer::decode(record, session);
  REQUIRE(event.has_value());
  gate.observe(event->observation(turn_id));
}

auto ready(turn::gate& gate) -> void {
  observe(gate, start);
  gate.observe({.kind_ = turn::kind::composer_ready, .session_ = session});
  REQUIRE(gate.status() == turn::state::ready);
}

} // namespace

TEST_CASE("the sanitized Claude events bind one local turn to the launched session", "[host][session_claude_observer]") {
  auto const digest = centurion::engine::crypto::sha256_hex(prompt);
  auto       gate   = turn::gate{session, local_turn, digest};
  ready(gate);

  std::size_t sends = 0;
  auto const  send  = [&](std::string_view sent) {
    ++sends;
    CHECK(sent == prompt);
    return true;
  };
  REQUIRE(gate.submit(prompt, send));
  observe(gate, submit_record(digest));
  CHECK(gate.status() == turn::state::waiting_for_stop);
  observe(gate, stop);
  CHECK(gate.status() == turn::state::waiting_for_return);
  gate.observe({.kind_ = turn::kind::composer_ready, .session_ = session});
  CHECK(gate.status() == turn::state::completed);
  CHECK_FALSE(gate.submit(prompt, send));
  CHECK(sends == 1);
}

TEST_CASE("Claude lifecycle observations cannot complete a repeated or unbound submission", "[host][session_claude_observer]") {
  auto const digest = centurion::engine::crypto::sha256_hex(prompt);
  auto       gate   = turn::gate{session, local_turn, digest};
  ready(gate);
  REQUIRE(gate.submit(prompt, [](std::string_view) { return true; }));

  SECTION("a duplicate Submit cannot establish completion") {
    observe(gate, submit_record(digest));
    observe(gate, submit_record(digest));
    CHECK(gate.status() == turn::state::unexpected_event);
  }
  SECTION("a Stop may not establish an unobserved submission") {
    observe(gate, stop);
    CHECK(gate.status() == turn::state::unexpected_event);
  }
  SECTION("a repeated Stop refuses before the composer returns") {
    observe(gate, submit_record(digest));
    observe(gate, stop);
    observe(gate, stop);
    CHECK(gate.status() == turn::state::unexpected_event);
  }
  SECTION("a Stop for another local turn is refused") {
    observe(gate, submit_record(digest));
    observe(gate, stop, "another-turn");
    CHECK(gate.status() == turn::state::turn_mismatch);
  }
  SECTION("a digest for another prompt is refused") {
    observe(gate, submit_record(centurion::engine::crypto::sha256_hex("another prompt")));
    CHECK(gate.status() == turn::state::prompt_mismatch);
  }
}

TEST_CASE("a Claude permission request blocks sending the task", "[host][session_claude_observer]") {
  auto gate = turn::gate{session, local_turn, centurion::engine::crypto::sha256_hex(prompt)};
  ready(gate);
  observe(gate, permission);
  auto sent = false;
  CHECK_FALSE(gate.submit(prompt, [&](std::string_view) {
    sent = true;
    return true;
  }));
  CHECK_FALSE(sent);
  CHECK(gate.status() == turn::state::permission_blocked);
}

TEST_CASE("the Claude observer rejects unsanitized or ambiguous wire records", "[host][session_claude_observer]") {
  CHECK_FALSE(observer::decode(start, "").has_value());
  CHECK_FALSE(observer::decode(start, "another-session").has_value());
  CHECK_FALSE(observer::decode(start, "session/path").has_value());
  CHECK_FALSE(observer::decode("", session).has_value());
  CHECK_FALSE(observer::decode(std::string{start} + std::string(512, ' '), session).has_value());
  CHECK_FALSE(observer::decode(std::string{start} + '\0', session).has_value());
  CHECK_FALSE(observer::decode(std::string{start} + stop, session).has_value());
  CHECK_FALSE(observer::decode(submit_record("not-a-sha256"), session).has_value());
  CHECK_FALSE(observer::decode(submit_record(std::string(64, 'A')), session).has_value());

  auto const invalid = std::array{
      R"({"hook_event_name":"SessionStart","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123"})",
      R"({"hook_event_name":"SessionStart","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","source":"resume"})",
      R"({"hook_event_name":"SessionStart","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","source":"compact"})",
      R"({"hook_event_name":"SessionStart","session_id":"other","\u0073ession_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","source":"startup"})",
      R"({"hook_event_name":"Stop","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","stop_hook_active":true})",
      R"({"hook_event_name":"Stop","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","stop_hook_active":"false"})",
      R"({"hook_event_name":"Stop","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","stop_hook_active":false,"last_assistant_message":"raw"})",
      R"({"hook_event_name":"StopFailure","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","stop_hook_active":false})",
      R"({"hook_event_name":"SubagentStop","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","stop_hook_active":false})",
      R"({"hook_event_name":"UserPromptSubmit","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","prompt":"raw"})",
      R"({"hook_event_name":"PermissionRequest","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","tool_input":{"path":"raw"}})",
  };
  for (auto record : invalid) {
    CHECK_FALSE(observer::decode(record, session).has_value());
  }
}

TEST_CASE("Claude readiness requires an empty composer between matching terminal rules",
          "[host][session_claude_observer][screen]") {
  using enum observer::screen_state;

  // The idle Claude screen from Impulsor's screen fixture, and the driver fixture without a footer.
  auto const idle = "❯ Reply with the word ready.\n\n⏺ ready\n\n────────────\n❯ \n────────────\n  ? for shortcuts\n";
  CHECK(observer::classify_screen(idle) == composer_ready);
  CHECK(observer::classify_screen("──────\n❯ \n──────\n") == composer_ready);
  CHECK(observer::classify_screen("──────  \r\n\r\n❯   \r\n────── \r\n  ? for shortcuts \r\n  \r\n") == composer_ready);

  CHECK(observer::classify_screen("") == unverified);
  CHECK(observer::classify_screen("❯ Reply with the word ready.\n\n⏺ ready\n") == unverified);
  CHECK(observer::classify_screen("❯ \n") == unverified);
  CHECK(observer::classify_screen("──────\n❯ \n") == unverified);
  CHECK(observer::classify_screen("❯ \n──────\n") == unverified);
  CHECK(observer::classify_screen("──────\n❯ drafted text\n──────\n") == unverified);
  CHECK(observer::classify_screen("──────\n  ❯ \n──────\n") == unverified);
  CHECK(observer::classify_screen("──────\n❯ \n───────\n") == unverified);
  CHECK(observer::classify_screen("─\n❯ \n─\n") == unverified);
  CHECK(observer::classify_screen("──────\n❯ \n──────\nUnknown footer\n") == unverified);
  CHECK(observer::classify_screen(std::string(32 * 1024, 'x') + idle) == unverified);
  CHECK(observer::classify_screen(std::string{idle} + '\0') == unverified);
  CHECK(observer::classify_screen("\x1b[2J──────\n❯ \n──────\n") == unverified);
}

TEST_CASE("known Claude decisions refuse input even when composer rows remain visible",
          "[host][session_claude_observer][screen]") {
  using enum observer::screen_state;

  constexpr auto composer = "──────\n❯ \n──────\n  ? for shortcuts\n";
  // Permission and trust snapshots from Impulsor's launch and capture tests.
  constexpr auto trust_dialog      = "Accessing workspace:\n/FIXTURE\n\n❯ 1. Yes, I trust this folder\n  2. No, exit\n";
  constexpr auto permission_dialog = "Bash command\n  rm -rf build\nDo you want to proceed?\n❯ 1. Yes\n  2. No\n";
  constexpr auto selection_dialog  = "▔▔▔▔▔▔▔▔▔▔▔▔\n"
                                     "  Teach auto mode about your environment?\n\n"
                                     "    How you use Claude here     Mixed\n"
                                     "  ❯ Also scan shell history     on\n"
                                     "    Continue\n\n"
                                     "  ↑/↓ to navigate · Space to toggle · Esc to cancel\n";
  CHECK(observer::classify_screen(trust_dialog) == trust);
  CHECK(observer::classify_screen(permission_dialog) == permission);
  CHECK(observer::classify_screen(selection_dialog) == permission);
  CHECK(observer::classify_screen(std::string{composer} + trust_dialog) == trust);
  CHECK(observer::classify_screen(std::string{permission_dialog} + composer) == permission);
  CHECK(observer::classify_screen(std::string{selection_dialog} + composer) == permission);
  CHECK(observer::classify_screen(std::string{"  ❯ 10. Select this option\n"} + composer) == permission);
  CHECK(observer::classify_screen(std::string{"Would you like to grant these permissions?\n"} + composer) == permission);
  CHECK(observer::classify_screen("──────\n❯ 1. Continue\n──────\n") == permission);
}
