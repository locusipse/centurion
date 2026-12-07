// Exercise the headless transport with fixed programs and no vendor account.
#ifdef CENTURION_IMPULSOR_SESSION
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.crypto;
import centurion.host.session_process;

namespace {

namespace process = centurion::host::session_process;
using namespace std::chrono_literals;

constexpr auto fixture_process = R"(printf '%s\n' 'raw transcript marker' >&2
printf '%s\n' '{"type":"result","subtype":"success","is_error":false,"session_id":"fixture","result":"raw stdout marker","permission_denials":[]}')";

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
  auto const cast = read(request.recording_);
  REQUIRE_FALSE(cast.empty());
  CHECK_FALSE(cast.contains("raw stdout marker"));
  CHECK_FALSE(cast.contains("raw transcript marker"));
  CHECK(result.recording_sha256_ == centurion::engine::crypto::sha256_hex(cast));
}
#endif
