#include <catch2/catch_test_macros.hpp>

import std;
import centurion.capabilities.session_codex_observer;

namespace {

namespace codex = centurion::capabilities::session_codex_observer;
using namespace std::chrono_literals;

constexpr auto composer_frame = R"(
  >_ OpenAI Codex (v0.174.0)
     /fixture

────────────────
› Ask Codex to do anything
────────────────
  GPT-6.2-Sol default · /fixture
  ← for agents · ? for shortcuts      ⚠ 2 warnings · f2 to view
)";

} // namespace

TEST_CASE("the pinned Codex observer requires a framed empty composer and its cursor", "[host][codex_observer]") {
  using enum codex::screen_state;
  CHECK(codex::classify(composer_frame, 2, 5) == composer);
  CHECK(codex::classify(composer_frame, 2, 4) == unverified);
  CHECK(codex::classify(composer_frame, {}, {}) == unverified);
  CHECK(codex::classify(composer_frame, 7, 5) == unverified);
  auto const opening = std::string_view{composer_frame}.substr(0, std::string_view{composer_frame}.find("  GPT-"));
  CHECK(codex::classify(std::string{opening} + "  ? for shortcuts", 2, 5) == unverified);
  auto wrong_fixture = std::string{composer_frame};
  wrong_fixture.replace(wrong_fixture.rfind("/fixture"), 8, "/other");
  CHECK(codex::classify(wrong_fixture, 2, 5) == unverified);
  auto titled = std::string{composer_frame};
  titled.insert(titled.rfind("/fixture") + 8, " · Generated task title");
  CHECK(codex::classify(titled, 2, 5) == unverified);
  CHECK(codex::classify(titled, 2, 5, true) == composer);
  auto projected = codex::project(titled, "test prompt");
  REQUIRE(projected);
  CHECK_FALSE(projected->contains("Generated task title"));
  CHECK(codex::classify(std::string(composer_frame) + "Unexpected footer", 2, 5) == unverified);
  CHECK(codex::classify(std::string(composer_frame) + "Choose how you want to use Codex.", 2, 5) == blocked);
  CHECK(codex::classify(std::string(composer_frame) + "Would you like to run the following command?", 2, 5) == blocked);
}

TEST_CASE("an unauthenticated or transient Codex composer cannot become ready", "[host][codex_observer]") {
  using enum codex::screen_state;
  auto       state = codex::readiness{};
  auto const now   = std::chrono::steady_clock::time_point{};
  CHECK_FALSE(state.observe(composer, false, now));
  CHECK_FALSE(state.observe(composer, false, now + 2s));
  CHECK_FALSE(state.observe(composer, true, now + 3s));
  CHECK_FALSE(state.observe(unverified, true, now + 3250ms));
  CHECK_FALSE(state.observe(composer, true, now + 3500ms));
  CHECK_FALSE(state.observe(composer, true, now + 4s)); // A sampling gap resets the dwell.
  CHECK_FALSE(state.observe(composer, true, now + 4250ms));
  CHECK_FALSE(state.observe(composer, true, now + 4500ms));
  CHECK(state.observe(composer, true, now + 4750ms));
  CHECK_FALSE(state.observe(blocked, true, now + 5s));
  CHECK(state.blocked());
  CHECK_FALSE(state.observe(composer, true, now + 6s));
}

TEST_CASE("Codex live projection withholds response text and unapproved composer contents", "[host][codex_observer]") {
  auto const text  = std::string(composer_frame) + "› Write one line\n› an unapproved draft\nPrivate model output\n";
  auto const frame = codex::project(text, "Write one line");
  REQUIRE(frame);
  CHECK(frame->contains("OpenAI Codex (v0.174.0)"));
  CHECK(frame->contains("› Write one line"));
  CHECK_FALSE(frame->contains("an unapproved draft"));
  CHECK_FALSE(frame->contains("Private model output"));
  CHECK_FALSE(codex::project("Private model output\n", "Write one line"));
}
