// Exercise the headless transport with fixed programs and no vendor account.
#ifdef CENTURION_IMPULSOR_SESSION
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.crypto;
import centurion.capabilities.live_terminal;
import centurion.capabilities.session_process;

namespace {

namespace process = centurion::capabilities::session_process;
using namespace std::chrono_literals;

constexpr auto fixture_process = R"(printf '%s\n' 'raw transcript marker' >&2
printf '%s\n' '{"type":"result","subtype":"success","is_error":false,"session_id":"fixture","result":"raw stdout marker","permission_denials":[],"total_cost_usd":0.004}')";

class scratch {
  std::filesystem::path _path =
      std::filesystem::temp_directory_path() / ("centurion-headless-" + centurion::engine::crypto::random_hex_token());

public:
  scratch() {
    REQUIRE(std::filesystem::create_directory(_path));
  }
  ~scratch() {
    auto error = std::error_code{};
    std::filesystem::remove_all(_path, error);
  }
  auto path() const -> std::filesystem::path const& {
    return _path;
  }
};

auto read(std::filesystem::path const& path) -> std::string {
  auto file = std::ifstream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>{file}, {}};
}

} // namespace

TEST_CASE("the headless transport separates stdout and suppresses raw cast content", "[host][session]") {
  auto const directory = scratch{};
  auto       request   = process::request{.vendor_          = "claude",
                                          .fixture_         = directory.path(),
                                          .recording_       = directory.path() / "turn.cast",
                                          .argv_            = {"/bin/sh", "-c", fixture_process},
                                          .environment_     = {},
                                          .deadline_        = std::chrono::steady_clock::now() + 3s,
                                          .stop_            = {},
                                          .stdout_limit_    = 4096,
                                          .recording_limit_ = 4096};
  auto       expected  = process::outcome::completed;
  SECTION("successful stdout and unrelated stderr") {
  }
  SECTION("an unsuccessful process cannot complete a receipt") {
    request.argv_.back() += "\nexit 7";
    expected = process::outcome::nonzero_exit;
  }
  SECTION("oversized output cannot complete a receipt") {
    request.stdout_limit_ = 8;
    expected              = process::outcome::output_limit;
  }
  SECTION("a task beyond its deadline does not launch") {
    request.deadline_ = std::chrono::steady_clock::now();
    CHECK(process::run(request).outcome_ == process::outcome::timed_out);
    CHECK_FALSE(std::filesystem::exists(request.recording_));
    return;
  }
  auto const result = process::run(request);
  CHECK(result.outcome_ == expected);
  if (expected == process::outcome::completed) {
    CHECK(result.usage_.cost_usd_ == 0.004);
  } else {
    CHECK_FALSE(result.usage_.cost_usd_);
  }
  auto const cast = read(request.recording_);
  REQUIRE_FALSE(cast.empty());
  CHECK_FALSE(cast.contains("raw stdout marker"));
  CHECK_FALSE(cast.contains("raw transcript marker"));
  CHECK(result.recording_sha256_ == centurion::engine::crypto::sha256_hex(cast));
}

TEST_CASE("the opt-in stdout sink hands the bytes over without classifying them and the Colours path does not set it",
          "[host][session]") {
  auto const directory = scratch{};
  auto       request   = process::request{.vendor_          = "claude",
                                          .fixture_         = directory.path(),
                                          .recording_       = directory.path() / "turn.cast",
                                          .argv_            = {"/bin/sh", "-c", fixture_process},
                                          .environment_     = {},
                                          .deadline_        = std::chrono::steady_clock::now() + 3s,
                                          .stop_            = {},
                                          .stdout_limit_    = 4096,
                                          .recording_limit_ = 4096};
  CHECK_FALSE(request.stdout_sink_);
  auto bytes           = std::optional<std::string>{};
  auto calls           = 0;
  auto expected        = process::outcome::completed;
  request.stdout_sink_ = [&](std::string_view received) {
    bytes = std::string{received};
    ++calls;
  };
  SECTION("complete stdout is delivered once and not classified") {
    request.argv_.back() += "\nexit 0";
    request.argv_.back().replace(request.argv_.back().find("\"type\":\"result\""), 15, "\"type\":\"other\"");
  }
  SECTION("a nonzero exit still delivers its stdout") {
    request.argv_.back() += "\nexit 7";
    expected = process::outcome::nonzero_exit;
  }
  SECTION("oversized output is not delivered") {
    request.stdout_limit_ = 8;
    expected              = process::outcome::output_limit;
  }
  auto const result = process::run(request);
  CHECK(result.outcome_ == expected);
  CHECK_FALSE(result.usage_.cost_usd_);
  if (expected == process::outcome::output_limit) {
    CHECK(calls == 0);
  } else {
    REQUIRE(calls == 1);
    REQUIRE(bytes);
    CHECK(bytes->contains("raw stdout marker"));
    CHECK_FALSE(bytes->contains("raw transcript marker"));
  }
  auto const cast = read(request.recording_);
  CHECK_FALSE(cast.contains("raw stdout marker"));
  CHECK_FALSE(cast.contains("raw transcript marker"));
  CHECK(result.recording_sha256_ == centurion::engine::crypto::sha256_hex(cast));
}

TEST_CASE("the native process registers its owned terminal and only publishes approved projections", "[host][session]") {
  namespace live       = centurion::capabilities::live_terminal;
  auto const directory = scratch{};
  auto const feed      = std::make_shared<live::registry>([](std::string_view principal, std::string_view run) {
    return principal == "operator" && run == "run-1" ? live::access::screen : live::access::denied;
  });
  auto       scope     = std::stop_source{};
  auto request  = process::request{.vendor_          = "claude",
                                   .fixture_         = directory.path(),
                                   .recording_       = directory.path() / "turn.cast",
                                   .argv_            = {"/bin/sh", "-c", "printf 'raw marker\n' >&2; exec /bin/sleep 30"},
                                   .environment_     = {},
                                   .deadline_        = std::chrono::steady_clock::now() + 8s,
                                   .stop_            = scope.get_token(),
                                   .stdout_limit_    = 4096,
                                   .recording_limit_ = 4096,
                                   .live_ = process::observation{.feed_ = feed, .owner_ = {"run-1", "activity-1", "attempt-1"}}};
  auto withhold = std::atomic<bool>{false};
  auto expected = live::availability::withheld;
  SECTION("sensitive output is discoverable without a screen") {
  }
  SECTION("revoking the projection withdraws a previously visible screen") {
    expected                = live::availability::ready;
    request.live_->project_ = [&](std::string_view rendered) -> std::optional<std::string> {
      if (!withhold.load() && rendered.contains("raw marker")) {
        return "sanitized marker";
      }
      return std::nullopt;
    };
  }
  auto       result   = std::optional<process::result>{};
  auto       worker   = std::jthread([&](std::stop_token stopped) {
    auto cancel = std::stop_callback(stopped, [&] { scope.request_stop(); });
    result      = process::run(request);
  });
  auto const end      = std::chrono::steady_clock::now() + 4s;
  auto       sessions = feed->list("operator");
  while (sessions.empty() && std::chrono::steady_clock::now() < end) {
    std::this_thread::sleep_for(5ms);
    sessions = feed->list("operator");
  }
  REQUIRE(sessions.size() == 1);
  CHECK(sessions.front().owner_.attempt_ == "attempt-1");
  CHECK(feed->list("outsider").empty());
  auto const& id    = sessions.front().session_;
  auto        state = feed->read("operator", id);
  while (state.state_ != expected && std::chrono::steady_clock::now() < end) {
    std::this_thread::sleep_for(5ms);
    state = feed->read("operator", id);
  }
  REQUIRE(state.state_ == expected);
  if (expected == live::availability::ready) {
    REQUIRE(state.screen_);
    CHECK(state.screen_->text_ == "sanitized marker");
    withhold            = true;
    auto const deadline = std::chrono::steady_clock::now() + 2s;
    while (feed->read("operator", id).screen_ && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(5ms);
    }
    CHECK(feed->read("operator", id).state_ == live::availability::waiting);
  } else {
    CHECK_FALSE(state.screen_);
  }
  worker.request_stop();
  worker.join();
  REQUIRE(result);
  CHECK(result->outcome_ == process::outcome::cancelled);
  CHECK(feed->list("operator").empty());
  CHECK(feed->read("operator", id).state_ == live::availability::unavailable);
  CHECK_FALSE(read(request.recording_).contains("raw marker"));
}
#endif
