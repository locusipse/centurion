#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.crypto;
import centurion.capabilities.live_terminal;
import centurion.capabilities.live_terminal_socket;

namespace {

namespace live   = centurion::capabilities::live_terminal;
namespace socket = centurion::capabilities::live_terminal_socket;

class scratch {
  std::filesystem::path _directory =
      std::filesystem::path("/tmp") / ("centurion-feed-" + centurion::engine::crypto::random_hex_token());

public:
  scratch() {
    REQUIRE(std::filesystem::create_directory(_directory));
    std::filesystem::permissions(_directory, std::filesystem::perms::owner_all);
  }
  ~scratch() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(_directory, ignored);
  }
  auto path() const -> std::filesystem::path const& {
    return _directory;
  }
};

} // namespace

TEST_CASE("the local terminal socket serves only its fixed principal and active attempts", "[host][live_terminal_socket]") {
  auto const directory = scratch{};
  auto const path      = directory.path() / "feed.sock";
  auto const feed      = std::make_shared<live::registry>([](std::string_view principal, std::string_view run) {
    return principal == "owner" && run == "owned-run" ? live::access::screen : live::access::denied;
  });
  auto       a         = feed->activate({"owned-run", "activity-1", "attempt-1"}, true);
  auto       b         = feed->activate({"other-run", "activity-2", "attempt-2"}, true);
  REQUIRE(a);
  REQUIRE(b);
  REQUIRE(a->publish({80, 24, "live terminal"}));
  REQUIRE(b->publish({80, 24, "private terminal"}));
  {
    auto server = socket::server::start(path, feed, "owner");
    REQUIRE(server);
    auto const listing = socket::call(path, "terminal.list", "{}");
    REQUIRE(listing);
    CHECK(listing->contains("owned-run"));
    CHECK_FALSE(listing->contains("other-run"));
    auto const arguments = std::format(R"({{"session_id":"{}"}})", a->id());
    auto const frame     = socket::call(path, "terminal.snapshot", arguments);
    REQUIRE(frame);
    CHECK(frame->contains("live terminal"));
    CHECK_FALSE(socket::call(path, "terminal.input", "{}"));
    CHECK_FALSE(socket::call(path, "terminal.list", R"({"principal":"operator"})"));
    a.reset();
    auto const ended = socket::call(path, "terminal.snapshot", arguments);
    REQUIRE(ended);
    CHECK(*ended == R"({"state":"unavailable"})");
  }
  CHECK_FALSE(std::filesystem::exists(path));
  CHECK_FALSE(socket::call(path, "terminal.list", "{}"));
}

TEST_CASE("the local terminal socket refuses unsafe directories and leaves an existing listener in place",
          "[host][live_terminal_socket]") {
  auto const directory = scratch{};
  auto const path      = directory.path() / "feed.sock";
  auto const feed      = std::make_shared<live::registry>(live::authorize{});
  std::filesystem::permissions(directory.path(), std::filesystem::perms::group_read, std::filesystem::perm_options::add);
  CHECK_FALSE(socket::server::start(path, feed, "owner"));
  CHECK_FALSE(std::filesystem::exists(path));
  std::filesystem::permissions(directory.path(), std::filesystem::perms::owner_all);
  auto server = socket::server::start(path, feed, "owner");
  REQUIRE(server);
  CHECK_FALSE(socket::server::start(path, feed, "owner"));
  auto const response = socket::call(path, "terminal.list", "{}");
  REQUIRE(response);
  CHECK(*response == R"({"terminals":[]})");
}
