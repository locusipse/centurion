// The live registry uses synthetic screens and authorization with no vendor or network dependency.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.capabilities.live_terminal;
#ifdef CENTURION_IMPULSOR_SESSION
import impulsor.session;
import impulsor.session.local;
#endif

namespace {

using namespace centurion::capabilities::live_terminal;

auto visible(std::string_view principal, std::string_view run) -> access {
  if (principal == "operator") {
    return access::screen;
  }
  if (principal == "reviewer" && run == "run-1") {
    return access::metadata;
  }
  return access::denied;
}

} // namespace

TEST_CASE("live terminals are discoverable across visible runs and scoped to their attempts", "[host][live_terminal]") {
  auto feed = registry(visible);
  auto a    = feed.activate({"run-1", "activity-1", "attempt-1"}, true);
  auto b    = feed.activate({"run-2", "activity-2", "attempt-2"}, true);
  REQUIRE(a);
  REQUIRE(b);
  CHECK(feed.list("operator").size() == 2);
  auto subset = feed.list("reviewer");
  REQUIRE(subset.size() == 1);
  CHECK(subset.front().session_ == a->id());
  CHECK(feed.list("operator", {.run_ = "run-2", .attempt_ = "attempt-1"}).empty());
  CHECK(feed.list("operator", {.attempt_ = "attempt-2"}).size() == 1);
  CHECK(feed.list("stranger").empty());
  CHECK(feed.read("reviewer", b->id()).state_ == availability::unavailable);
  CHECK(feed.read("reviewer", a->id()).state_ == availability::withheld);
  CHECK(feed.read("", a->id()).state_ == availability::unavailable);
}

TEST_CASE("snapshots coalesce and permissions are checked on every read", "[host][live_terminal]") {
  auto policy  = access::screen;
  auto feed    = registry([&](std::string_view, std::string_view) { return policy; });
  auto session = feed.activate({"run-1", "activity-1", "attempt-1"}, true);
  REQUIRE(session);
  auto const id = session->id();
  CHECK(feed.read("operator", id).state_ == availability::waiting);
  REQUIRE(session->publish({80, 24, "ready\n"}));
  auto const first = feed.read("operator", id);
  REQUIRE(first.screen_);
  CHECK(first.state_ == availability::ready);
  CHECK(first.screen_->columns_ == 80);
  CHECK(first.screen_->rows_ == 24);
  CHECK(first.screen_->text_ == "ready\n");
  CHECK(first.revision_ == 1);
  REQUIRE(session->publish({80, 24, "ready\n"}));
  auto const same = feed.read("operator", id, first.revision_);
  CHECK(same.state_ == availability::unchanged);
  CHECK_FALSE(same.screen_);
  REQUIRE(session->publish({80, 24, "working\n"}));
  auto const next = feed.read("operator", id, first.revision_);
  REQUIRE(next.screen_);
  CHECK(next.screen_->text_ == "working\n");
  CHECK(next.revision_ == 2);
  policy = access::metadata;
  CHECK(feed.read("operator", id, next.revision_).state_ == availability::withheld);
  policy = access::denied;
  CHECK(feed.read("operator", id).state_ == availability::unavailable);
  CHECK(feed.list("operator").empty());
}

TEST_CASE("a terminal with no content approval refuses frames and a retry has a fresh handle", "[host][live_terminal]") {
  auto feed    = registry(visible);
  auto session = feed.activate({"run-1", "activity-1", "attempt-1"});
  REQUIRE(session);
  auto const first_id = std::string(session->id());
  CHECK_FALSE(session->publish({80, 24, "withhold me"}));
  CHECK(feed.read("operator", first_id).state_ == availability::withheld);
  session.reset();
  CHECK(feed.list("operator").empty());
  CHECK(feed.read("operator", first_id).state_ == availability::unavailable);
  auto retry = feed.activate({"run-1", "activity-1", "attempt-2"}, true);
  REQUIRE(retry);
  CHECK(retry->id() != first_id);
  CHECK(feed.read("operator", retry->id()).state_ == availability::waiting);
}

TEST_CASE("live registry rejects terminal commands and oversized frames", "[host][live_terminal]") {
  auto feed = registry(visible);
  CHECK_FALSE(feed.activate({"run", "", "attempt"}));
  auto session = feed.activate({"run", "activity", "attempt"}, true);
  REQUIRE(session);
  CHECK_FALSE(session->publish({0, 80, "invalid dimensions"}));
  CHECK_FALSE(session->publish({80, 24, "\x1b]52;clipboard"}));
  CHECK_FALSE(session->publish({80, 24, "\xc2\x9b"}));
  CHECK_FALSE(session->publish({80, 24, "\xe0\x82\x9b"}));
  CHECK_FALSE(session->publish({80, 24, "\xe2\x82"}));
  CHECK_FALSE(session->publish({80, 24, std::string(64 * 1024 + 1, 'x')}));
  CHECK(feed.read("operator", session->id()).state_ == availability::waiting);
  CHECK(session->publish({80, 24, "❯ ready\n"}));
}

TEST_CASE("closing a worker lease while authorization is checked refuses the stale screen", "[host][live_terminal]") {
  auto lease = std::optional<registration>{};
  auto feed  = registry([&](std::string_view, std::string_view) {
    lease.reset();
    return access::screen;
  });
  lease      = feed.activate({"run", "activity", "attempt"}, true);
  REQUIRE(lease);
  REQUIRE(lease->publish({80, 24, "one owned screen"}));
  auto const id = std::string(lease->id());
  CHECK(feed.read("operator", id).state_ == availability::unavailable);
  CHECK(feed.list("operator").empty());
}

#ifdef CENTURION_IMPULSOR_SESSION
TEST_CASE("an owned Impulsor terminal can supply a rendered screen without viewer input", "[host][live_terminal]") {
  using namespace std::chrono_literals;
  namespace terminal = impulsor::session;
  auto host          = terminal::local::local_host{};
  auto group         = host.open_empty_group("synthetic live viewer");
  REQUIRE(group);
  auto child = host.spawn({.group_id_            = group->group_id_,
                           .label_               = "synthetic live viewer",
                           .cwd_                 = std::filesystem::temp_directory_path(),
                           .command_             = {},
                           .env_                 = {},
                           .size_                = terminal::size{.cols_ = 48, .rows_ = 8},
                           .argv_                = {"/bin/sh", "-c", "printf 'waiting for a line\n'; read -r ignored"},
                           .terminal_replies_    = false,
                           .inherit_environment_ = false});
  REQUIRE(child);
  auto feed  = registry(visible);
  auto lease = feed.activate({"run-1", "activity-1", "attempt-1"}, true);
  REQUIRE(lease);
  auto const until = std::chrono::steady_clock::now() + 3s;
  auto       view  = host.take_snapshot(child->session_id_);
  while (view && !view->text_.contains("waiting for a line") && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(5ms);
    view = host.take_snapshot(child->session_id_);
  }
  REQUIRE(view);
  REQUIRE(view->size_);
  REQUIRE(view->text_.contains("waiting for a line"));
  REQUIRE(lease->publish({view->size_->cols_, view->size_->rows_, view->text_}));
  auto const id     = std::string(lease->id());
  auto const viewer = feed.read("operator", id);
  REQUIRE(viewer.screen_);
  CHECK(viewer.screen_->text_.contains("waiting for a line"));
  CHECK(viewer.screen_->columns_ == 48);
  auto const still_running = host.exit_status_of(child->session_id_);
  REQUIRE(still_running);
  CHECK_FALSE(still_running->has_value());
  auto events = host.events(child->session_id_, 0);
  REQUIRE(events);
  CHECK(std::ranges::none_of(*events, [](auto const& item) { return item.kind_ == terminal::event_kind::input; }));
  REQUIRE(host.close_group(group->group_id_));
  lease.reset();
  CHECK(feed.read("operator", id).state_ == availability::unavailable);
}
#endif
