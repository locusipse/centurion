#ifdef CENTURION_IMPULSOR_SESSION
#include <catch2/catch_test_macros.hpp>

import centurion.engine.json;
import centurion.capabilities.session_claude_hooks;
import centurion.capabilities.session_turn;
import std;

namespace {

namespace hooks        = centurion::capabilities::session_claude_hooks;
namespace turn         = centurion::capabilities::session_turn;
constexpr auto session = "8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123";
constexpr auto other   = "911ba35b-07ef-46df-a52f-1087d32a13d8";
constexpr auto path    = "/tmp/centurion-turn-8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123/hook.cjs";
constexpr auto start =
    R"({"hook_event_name":"SessionStart","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","source":"startup"})";
constexpr auto stop =
    R"({"hook_event_name":"Stop","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","stop_hook_active":false})";

} // namespace

TEST_CASE("Claude settings launch only the fixed private lifecycle bridge", "[host][claude-hooks]") {
  auto const settings = hooks::settings(session);
  REQUIRE(settings);
  auto const document = centurion::engine::json::document::parse(*settings);
  REQUIRE(document);
  auto const configured = document->at_key("hooks");
  REQUIRE(configured);
  auto const object = configured->get_object();
  REQUIRE(object);
  CHECK(object->size() == 4);
  CHECK(settings->contains(R"("SessionStart":[{"matcher":"startup")"));
  for (std::string_view event : {"SessionStart", "UserPromptSubmit", "Stop", "PermissionRequest"}) {
    CHECK(configured->at_key(event).has_value());
    CHECK(settings->contains(std::format("/usr/bin/env -i /usr/local/bin/node {} {} {}", path, session, event)));
  }
  for (std::string_view invalid : {"../escape", "8B3a356c-1f9d-4cd7-9c9e-1905fc6e9123", "zzzzzzzz-1f9d-4cd7-9c9e-1905fc6e9123",
                                   "8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123;id"}) {
    CHECK_FALSE(hooks::settings(invalid));
  }
}

TEST_CASE("Claude hook snapshots reject partial, unbounded, and raw records", "[host][claude-hooks]") {
  auto const empty = hooks::decode_spool("", session);
  REQUIRE(empty);
  CHECK(empty->empty());
  auto const bytes   = std::format("{}\n{}\n", start, stop);
  auto const records = hooks::decode_spool(bytes, session);
  REQUIRE(records);
  REQUIRE(records->size() == 2);
  CHECK((*records)[0].kind_ == turn::kind::session_start);
  CHECK((*records)[1].kind_ == turn::kind::stop);
  CHECK_FALSE(hooks::decode_spool(bytes, other));
  CHECK_FALSE(hooks::decode_spool(start, session));
  CHECK_FALSE(hooks::decode_spool(bytes + '\n', session));
  CHECK_FALSE(hooks::decode_spool(std::string(4096, 'x') + '\n', session));
  CHECK_FALSE(hooks::decode_spool(
      R"({"hook_event_name":"UserPromptSubmit","session_id":"8b3a356c-1f9d-4cd7-9c9e-1905fc6e9123","prompt":"raw bytes"})"
      "\n",
      session));
}
#endif
