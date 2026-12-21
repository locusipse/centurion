// Exercises the host's git confinement: the profile's text, the paths it refuses, and, on macOS, a real confined program
// that reads and writes what it was given and nothing else. No model is called.
#include <catch2/catch_test_macros.hpp>

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.engine.crypto;
import centurion.capabilities.git_sandbox;

namespace {

namespace sandbox = centurion::capabilities::git_sandbox;

auto quoted(std::string const& text) -> std::string {
  auto out = std::string{"'"};
  for (auto const ch : text) {
    out += ch == '\'' ? std::string{"'\\''"} : std::string{ch};
  }
  return out + "'";
}

/// Runs a command line and returns its exit status.
auto status_of(std::vector<std::string> const& argv) -> int {
  auto command = std::string{};
  for (auto const& word : argv) {
    command += " " + quoted(word);
  }
  return std::system((command + " >/dev/null 2>&1").c_str());
}

class scratch {
  std::filesystem::path _root;

public:
  scratch() {
    auto error = std::error_code{};
    _root      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 ("centurion-git-sandbox-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(std::filesystem::create_directories(_root));
  }
  ~scratch() {
    auto error = std::error_code{};
    std::filesystem::remove_all(_root, error);
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;

  auto path(std::string_view name) const -> std::filesystem::path {
    return _root / name;
  }
  auto file(std::string_view name, std::string_view text) const -> std::filesystem::path {
    auto const at = path(name);
    std::filesystem::create_directories(at.parent_path());
    auto out = std::ofstream{at};
    out << text;
    return at;
  }
};

} // namespace

TEST_CASE("a profile names each path it grants, quoted, and refuses what it cannot quote", "[host][git_sandbox]") {
  auto const wanted = sandbox::confinement{.read_ = {"/work/tree"}, .write_ = {"/store dir/with \"quotes\""}, .files_ = {"/idx"}};
  auto const text   = sandbox::profile(wanted, "/usr/bin/git");
  REQUIRE(text);
  CHECK(text->starts_with("(version 1)\n(deny default)\n"));
  CHECK(text->contains(R"((allow file-read* (subpath "/work/tree") (subpath "/store dir/with \"quotes\"")))"));
  CHECK(text->contains(R"((allow file-write* (subpath "/store dir/with \"quotes\"")))"));
  CHECK(text->contains(R"((allow file-write* (literal "/idx") (literal "/idx.lock")))"));
  // Nothing opens the network or lets a process signal another.
  CHECK_FALSE(text->contains("network"));
  CHECK_FALSE(text->contains("signal"));
  CHECK_FALSE(sandbox::profile({.read_ = {"/work\ntree"}, .write_ = {}, .files_ = {}}, "/usr/bin/git"));
  CHECK_FALSE(sandbox::profile({.read_ = {"relative/tree"}, .write_ = {}, .files_ = {}}, "/usr/bin/git"));
}

#ifdef __APPLE__
TEST_CASE("a confined program reads and writes what it was given and nothing else", "[host][git_sandbox]") {
  auto const s       = scratch{};
  auto const inside  = s.file("tree/in.txt", "inside\n");
  auto const outside = s.file("elsewhere/out.txt", "outside\n");
  auto const indexed = s.path("index");
  auto const given   = sandbox::confinement{.read_ = {s.path("tree")}, .write_ = {s.path("store")}, .files_ = {indexed}};
  std::filesystem::create_directories(s.path("store"));
  auto const confined = [&](std::vector<std::string> argv) { return sandbox::command(std::move(argv), given); };

  auto const read_inside = confined({"/bin/cat", inside.string()});
  REQUIRE(read_inside);
  CHECK(status_of(*read_inside) == 0);
  auto const read_outside = confined({"/bin/cat", outside.string()});
  REQUIRE(read_outside);
  CHECK(status_of(*read_outside) != 0);
  // Reading through a link whose target is outside is the same refusal: the sandbox compares the target.
  std::filesystem::create_symlink(outside, s.path("tree") / "link");
  auto const read_link = confined({"/bin/cat", (s.path("tree") / "link").string()});
  REQUIRE(read_link);
  CHECK(status_of(*read_link) != 0);

  auto const write_store = confined({"/usr/bin/touch", (s.path("store") / "made").string()});
  REQUIRE(write_store);
  CHECK(status_of(*write_store) == 0);
  CHECK(std::filesystem::exists(s.path("store") / "made"));
  auto const write_tree = confined({"/usr/bin/touch", (s.path("tree") / "made").string()});
  REQUIRE(write_tree);
  CHECK(status_of(*write_tree) != 0);
  auto const write_outside = confined({"/usr/bin/touch", (s.path("elsewhere") / "made").string()});
  REQUIRE(write_outside);
  CHECK(status_of(*write_outside) != 0);
  CHECK_FALSE(std::filesystem::exists(s.path("elsewhere") / "made"));

  // The one index file and its lock are writable; a neighbour is not.
  auto const write_index = confined({"/usr/bin/touch", indexed.string()});
  REQUIRE(write_index);
  CHECK(status_of(*write_index) == 0);
  auto const write_lock = confined({"/usr/bin/touch", indexed.string() + ".lock"});
  REQUIRE(write_lock);
  CHECK(status_of(*write_lock) == 0);
  auto const write_neighbour = confined({"/usr/bin/touch", indexed.string() + ".other"});
  REQUIRE(write_neighbour);
  CHECK(status_of(*write_neighbour) != 0);
}

TEST_CASE("a program that is not an absolute path, or a profile that cannot be made, is not run", "[host][git_sandbox]") {
  CHECK_FALSE(sandbox::command({"git", "status"}, {}));
  CHECK_FALSE(sandbox::command({}, {}));
  CHECK_FALSE(sandbox::command({"/usr/bin/git"}, {.read_ = {"/bad\npath"}, .write_ = {}, .files_ = {}}));
}

TEST_CASE("a confined git runs Apple's real program, not the shim that looks it up through services a profile denies",
          "[host][git_sandbox]") {
  // The shim at /usr/bin/git asks the developer-tools services where the real program is; under a profile that denies
  // them it waits seconds for each call. The host finds the real program outside the profile and runs that.
  auto const line = sandbox::command({"/usr/bin/git", "--version"}, {});
  REQUIRE(line);
  REQUIRE(line->size() == 5);
  CHECK(line->at(3) != "/usr/bin/git");
  CHECK(std::filesystem::path{line->at(3)}.filename() == "git");
  CHECK(::access(line->at(3).c_str(), X_OK) == 0);
  // The owner's own configuration is outside the profile: a run is given none, as the host's runs are.
  ::setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
  ::setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
  auto const started = std::chrono::steady_clock::now();
  CHECK(status_of(*line) == 0);
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{3});
  ::unsetenv("GIT_CONFIG_GLOBAL");
  ::unsetenv("GIT_CONFIG_NOSYSTEM");
}
#endif
