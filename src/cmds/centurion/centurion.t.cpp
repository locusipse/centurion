// The `centurion` command tree.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.version;

namespace {

namespace app = centurion::cmd::centurion;

// Runs the application with @p words after the program name; returns the exit code and standard output.
auto run_app(std::vector<char const*> words) -> std::pair<int, std::string> {
  auto application = app::make_application();
  REQUIRE(application.has_value());
  words.insert(words.begin(), "centurion");
  auto out  = std::ostringstream{};
  auto err  = std::ostringstream{};
  auto code = application->run(std::span<char const* const>(words.data(), words.size()), out, err);
  return {code, out.str()};
}

} // namespace

TEST_CASE("version prints Centurion's version and the engine's", "[centurion][version]") {
  auto const [code, out] = run_app({"version"});
  CHECK(code == 0);
  CHECK(out.contains(std::format("centurion {}\n", app::version())));
  CHECK(out.contains(
      std::format("centurion-engine {}\n", centurion::engine::version::to_string(centurion::engine::version::current))));
}

TEST_CASE("an unknown command is a usage error", "[centurion]") {
  CHECK(run_app({"no-such-command"}).first == 2);
}
