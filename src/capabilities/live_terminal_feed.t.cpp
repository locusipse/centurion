#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.json;
import centurion.capabilities.live_terminal;
import centurion.capabilities.live_terminal_feed;

namespace {

namespace live = centurion::capabilities::live_terminal;
namespace feed = centurion::capabilities::live_terminal_feed;
namespace json = centurion::engine::json;

} // namespace

TEST_CASE("the terminal feed discovers and opens only authorized active attempts", "[host][live_terminal_feed]") {
  auto registry = live::registry([](std::string_view principal, std::string_view run) {
    if (run != "visible-run") {
      return live::access::denied;
    }
    if (principal == "operator") {
      return live::access::screen;
    }
    return principal == "reviewer" ? live::access::metadata : live::access::denied;
  });
  auto session  = registry.activate({"visible-run", "activity-1", "attempt-1"}, true);
  auto hidden   = registry.activate({"private-run", "activity-2", "attempt-2"}, true);
  REQUIRE(session);
  REQUIRE(hidden);
  REQUIRE(session->publish({80, 24, "allowed frame"}));
  REQUIRE(hidden->publish({80, 24, "hidden frame"}));
  auto const list = feed::call(registry, "operator", "terminal.list", "{}");
  REQUIRE(list);
  CHECK(list->contains("attempt-1"));
  CHECK_FALSE(list->contains("private-run"));
  CHECK_FALSE(list->contains("frame"));
  auto const filtered = feed::call(registry, "operator", "terminal.list", R"({"attempt_id":"attempt-2"})");
  REQUIRE(filtered);
  CHECK(*filtered == R"({"terminals":[]})");

  auto const args    = std::format(R"({{"session_id":"{}"}})", session->id());
  auto const content = feed::call(registry, "operator", "terminal.snapshot", args);
  REQUIRE(content);
  auto const parsed = json::document::parse(*content);
  REQUIRE(parsed);
  CHECK(parsed->at_pointer("/screen/text").value().get<std::string_view>().value() == "allowed frame");
  CHECK(parsed->at_pointer("/screen/columns").value().get<std::uint64_t>().value() == 80);

  auto const repeated = feed::call(registry, "operator", "terminal.snapshot",
                                   std::format(R"({{"session_id":"{}","after_revision":1}})", session->id()));
  REQUIRE(repeated);
  CHECK(*repeated == R"({"state":"unchanged","revision":1})");
  auto const withheld = feed::call(registry, "reviewer", "terminal.snapshot", args);
  REQUIRE(withheld);
  CHECK(*withheld == R"({"state":"withheld"})");

  auto const denied =
      feed::call(registry, "operator", "terminal.snapshot", std::format(R"({{"session_id":"{}"}})", hidden->id()));
  REQUIRE(denied);
  session.reset();
  auto const ended = feed::call(registry, "operator", "terminal.snapshot", args);
  REQUIRE(ended);
  CHECK(*ended == *denied);
}

TEST_CASE("terminal feed requests cannot supply a principal or mutate the session", "[host][live_terminal_feed]") {
  auto registry = live::registry({});
  CHECK(feed::call(registry, "caller", "terminal.input", "{}").error() == feed::failure::unknown_method);
  CHECK(feed::call(registry, "caller", "terminal.list", R"({"principal":"operator"})").error() == feed::failure::invalid_input);
  CHECK(feed::call(registry, "caller", "terminal.list", R"({"run_id":true})").error() == feed::failure::invalid_input);
  CHECK(feed::call(registry, "caller", "terminal.snapshot", R"({"session_id":"a","after_revision":-1})").error() ==
        feed::failure::invalid_input);
  CHECK(feed::call(registry, "caller", "terminal.snapshot", "{}").error() == feed::failure::invalid_input);
  CHECK(feed::call(registry, "caller", "terminal.list", std::string(1025, ' ')).error() == feed::failure::invalid_input);
}
