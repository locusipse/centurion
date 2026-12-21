// Drives the gate from typed fake observations. The only forwarded bytes are the approved task.
#include <catch2/catch_test_macros.hpp>

import centurion.engine.crypto;
import centurion.capabilities.session_turn;
import std;

namespace {

using namespace centurion::capabilities::session_turn;

constexpr auto session_id = "owned-session";
constexpr auto turn_id    = "expected-turn";
constexpr auto prompt     = "perform the fixture task";

struct bench {
  std::string              digest_ = centurion::engine::crypto::sha256_hex(prompt);
  gate                     gate_{session_id, turn_id, digest_};
  std::vector<std::string> sent_;

  void event(kind observation_kind, std::string_view session = session_id, std::string_view turn = {},
             std::string_view digest = {}) {
    gate_.observe({.kind_ = observation_kind, .session_ = session, .turn_ = turn, .prompt_sha256_ = digest});
  }

  void ready() {
    event(kind::session_start);
    event(kind::composer_ready);
  }

  auto submit(std::string_view text = prompt) -> bool {
    return gate_.submit(text, [&](std::string_view bytes) {
      sent_.emplace_back(bytes);
      return true;
    });
  }
};

} // namespace

TEST_CASE("one corroborated turn requires readiness before send and after Stop", "[host][session_turn]") {
  auto test = bench{};
  test.event(kind::composer_ready);
  CHECK(test.gate_.status() == state::waiting_for_session);
  test.event(kind::session_start);
  CHECK(test.gate_.status() == state::waiting_for_composer);
  test.event(kind::composer_ready);
  REQUIRE(test.submit());
  CHECK(test.gate_.status() == state::waiting_for_submit);
  test.event(kind::prompt_submitted, session_id, turn_id, test.digest_);
  CHECK(test.gate_.status() == state::waiting_for_stop);
  test.event(kind::composer_ready);
  CHECK(test.gate_.status() == state::waiting_for_stop);
  test.event(kind::stop, session_id, turn_id);
  CHECK(test.gate_.status() == state::waiting_for_return);
  test.event(kind::composer_ready);
  CHECK(test.gate_.status() == state::completed);
  CHECK_FALSE(test.submit());
  CHECK(test.sent_ == std::vector<std::string>{prompt});
}

TEST_CASE("a trust, permission or interrupt observation stops the gate without an answer", "[host][session_turn]") {
  auto test      = bench{};
  auto expected  = state::interrupted;
  auto forwarded = std::size_t{0};
  SECTION("trust can appear before SessionStart") {
    test.event(kind::trust, "");
    expected = state::trust_blocked;
  }
  SECTION("permission can appear when the composer previously looked ready") {
    test.ready();
    test.event(kind::permission, "");
    expected = state::permission_blocked;
  }
  SECTION("the enclosing call can be interrupted while waiting for readiness") {
    test.event(kind::session_start);
    test.event(kind::interrupt, "");
  }
  SECTION("permission requested during the submitted turn receives no further bytes") {
    test.ready();
    REQUIRE(test.submit());
    test.event(kind::prompt_submitted, session_id, turn_id, test.digest_);
    test.event(kind::permission, "");
    test.event(kind::stop, session_id, turn_id);
    forwarded = 1;
    expected  = state::permission_blocked;
  }
  CHECK(test.gate_.status() == expected);
  test.event(kind::composer_ready);
  CHECK_FALSE(test.submit());
  CHECK(test.sent_.size() == forwarded);
  CHECK(test.gate_.status() == expected);
}

TEST_CASE("the gate refuses input when readiness or user submission identity is wrong", "[host][session_turn]") {
  auto test      = bench{};
  auto expected  = state::unexpected_event;
  auto forwarded = std::size_t{0};
  SECTION("a ready event before SessionStart cannot authorize submission") {
    test.event(kind::composer_ready);
    CHECK_FALSE(test.submit());
  }
  SECTION("a different SessionStart cannot authorize submission") {
    test.event(kind::session_start, "other-session");
    expected = state::session_mismatch;
  }
  SECTION("the transport never receives a prompt with another digest") {
    test.ready();
    CHECK_FALSE(test.submit("different task"));
    expected = state::prompt_mismatch;
  }
  SECTION("an observed submission needs a preceding authorized send") {
    test.ready();
    test.event(kind::prompt_submitted, session_id, turn_id, test.digest_);
  }
  SECTION("a submit hook for another turn cannot corroborate the send") {
    test.ready();
    REQUIRE(test.submit());
    forwarded = 1;
    test.event(kind::prompt_submitted, session_id, "another-turn", test.digest_);
    expected = state::turn_mismatch;
  }
  SECTION("a submit hook with the wrong prompt cannot corroborate the send") {
    test.ready();
    REQUIRE(test.submit());
    forwarded = 1;
    test.event(kind::prompt_submitted, session_id, turn_id, "wrong-digest");
    expected = state::prompt_mismatch;
  }
  SECTION("a duplicate submit hook ends the call") {
    test.ready();
    REQUIRE(test.submit());
    forwarded = 1;
    test.event(kind::prompt_submitted, session_id, turn_id, test.digest_);
    test.event(kind::prompt_submitted, session_id, turn_id, test.digest_);
  }
  SECTION("Stop for another turn cannot finish it") {
    test.ready();
    REQUIRE(test.submit());
    forwarded = 1;
    test.event(kind::prompt_submitted, session_id, turn_id, test.digest_);
    test.event(kind::stop, session_id, "another-turn");
    expected = state::turn_mismatch;
  }
  SECTION("Stop for another session cannot finish it even with the same turn") {
    test.ready();
    REQUIRE(test.submit());
    forwarded = 1;
    test.event(kind::prompt_submitted, session_id, turn_id, test.digest_);
    test.event(kind::stop, "other-session", turn_id);
    expected = state::session_mismatch;
  }
  CHECK(test.gate_.status() == expected);
  CHECK_FALSE(test.submit());
  CHECK(test.sent_.size() == forwarded);
}

TEST_CASE("an uncertain transport send cannot be repeated", "[host][session_turn]") {
  auto test = bench{};
  test.ready();
  auto send = [&](std::string_view bytes) {
    test.sent_.emplace_back(bytes);
    return false;
  };
  CHECK_FALSE(test.gate_.submit(prompt, send));
  CHECK(test.gate_.status() == state::submission_unknown);
  CHECK_FALSE(test.submit());
  CHECK(test.sent_ == std::vector<std::string>{prompt});
}

TEST_CASE("a vendor can allocate its turn identifier when it accepts the prompt", "[host][session_turn]") {
  auto digest  = centurion::engine::crypto::sha256_hex(prompt);
  auto session = gate{session_id, "", digest};
  session.observe({kind::session_start, session_id});
  session.observe({kind::composer_ready, session_id});
  REQUIRE(session.submit(prompt, [](std::string_view) { return true; }));
  session.observe({kind::prompt_submitted, session_id, turn_id, digest});
  session.observe({kind::stop, session_id, turn_id});
  session.observe({kind::composer_ready, session_id});
  CHECK(session.status() == state::completed);
}

TEST_CASE("synchronous observations cannot override an unconfirmed send", "[host][session_turn]") {
  auto test = bench{};
  test.ready();
  auto send = [&](std::string_view bytes) {
    test.sent_.emplace_back(bytes);
    test.event(kind::prompt_submitted, session_id, turn_id, test.digest_);
    test.event(kind::stop, session_id, turn_id);
    test.event(kind::composer_ready);
    return false;
  };
  CHECK_FALSE(test.gate_.submit(prompt, send));
  CHECK(test.gate_.status() == state::submission_unknown);
  CHECK_FALSE(test.submit());
  CHECK(test.sent_ == std::vector<std::string>{prompt});
}
