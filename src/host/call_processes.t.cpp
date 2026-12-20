// Exercises how an agent call's processes are found by their profile and ended: a process under a profile of the call's
// own is found, wherever it went, and nothing else is. A profile here is `sandbox-exec`'s, as the host's own confinement
// is, and no model is called.
#include <catch2/catch_test_macros.hpp>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.engine.crypto;
import centurion.host.call_processes;

#ifdef __APPLE__
namespace {

namespace calls = centurion::host::call_processes;
using namespace std::chrono_literals;

class scratch {
  std::filesystem::path _root;

public:
  scratch() {
    auto error = std::error_code{};
    _root      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 ("centurion-call-processes-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(std::filesystem::create_directories(_root / "inside"));
    REQUIRE(std::filesystem::create_directories(_root / "evidence"));
    REQUIRE(std::filesystem::create_directories(_root / "another"));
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
  auto probe() const -> calls::probe {
    return {.inside_ = path("inside"), .outside_ = path("evidence")};
  }
};

/// Starts @p command in the background under a profile that lets it write only @p where, and gives its pid. The command
/// is a shell line; `$!` is the pid of the sandbox-exec, which is the process the command runs as.
auto start(std::string const& command, std::filesystem::path const* where) -> pid_t {
  auto const profile = where ? "(version 1)(allow default)(deny file-write*)(allow file-write* (subpath \"" + where->string() +
                                   "\") (subpath \"/dev\"))"
                             : std::string{"(version 1)(allow default)"};
  auto       text    = std::string{};
  auto pipe = ::popen(("/usr/bin/sandbox-exec -p '" + profile + "' " + command + " >/dev/null 2>&1 & echo $!").c_str(), "r");
  REQUIRE(pipe != nullptr);
  char buffer[64];
  while (auto const count = std::fread(buffer, 1, sizeof buffer, pipe)) {
    text.append(buffer, count);
  }
  ::pclose(pipe);
  return static_cast<pid_t>(std::stol(text));
}

auto alive(pid_t pid) -> bool {
  return ::kill(pid, 0) == 0;
}

auto holds(std::vector<pid_t> const& pids, pid_t pid) -> bool {
  return std::ranges::find(pids, pid) != pids.end();
}

auto wait_for_members(calls::probe const& what, pid_t pid) -> bool {
  for (auto round = 0; round < 100; ++round) {
    if (holds(calls::members(what), pid)) {
      return true;
    }
    std::this_thread::sleep_for(50ms);
  }
  return false;
}

} // namespace

TEST_CASE("a process under the call's profile is a member of the call, and no other process is", "[host][call_processes]") {
  auto const s      = scratch{};
  auto const inside = s.path("inside");
  auto const other  = s.path("another");
  auto const ours   = start("/bin/sleep 60", &inside);
  auto const theirs = start("/bin/sleep 60", &other);
  auto const owner  = start("/bin/sleep 60", nullptr);
  REQUIRE(wait_for_members(s.probe(), ours));
  auto const found = calls::members(s.probe());
  CHECK(holds(found, ours));
  // Another call's profile writes its own directory, and an ordinary process's writes everything: neither is a member.
  CHECK_FALSE(holds(found, theirs));
  CHECK_FALSE(holds(found, owner));
  CHECK_FALSE(holds(found, ::getpid()));
  for (auto const pid : {ours, theirs, owner}) {
    ::kill(pid, SIGKILL);
  }
}

TEST_CASE("a process that left the call's session and holds nothing of the call is still found and ended",
          "[host][call_processes]") {
  auto const s      = scratch{};
  auto const inside = s.path("inside");
  // It starts its own session, goes to the root directory and holds no file: nothing but its profile ties it to the call.
  auto const escaped = start("/usr/bin/perl -e 'use POSIX; POSIX::setsid(); chdir \"/\"; sleep 60'", &inside);
  REQUIRE(wait_for_members(s.probe(), escaped));
  auto const survivors = calls::end(s.probe());
  CHECK(survivors.empty());
  for (auto round = 0; round < 60 && alive(escaped); ++round) {
    std::this_thread::sleep_for(50ms);
  }
  CHECK_FALSE(alive(escaped));
  ::kill(escaped, SIGKILL);
}

TEST_CASE("a process that cannot be ended is reported", "[host][call_processes]") {
  auto const s      = scratch{};
  auto const inside = s.path("inside");
  auto const held   = start("/bin/sleep 60", &inside);
  REQUIRE(wait_for_members(s.probe(), held));
  auto       sent      = 0;
  auto const survivors = calls::end(s.probe(), [&](pid_t) {
    ++sent;
    return false;
  });
  CHECK(holds(survivors, held));
  CHECK(sent == 5);
  ::kill(held, SIGKILL);
}
// A profile is not a mark of Centurion's: any process whose sandbox can write what a call's can, and not write the evidence,
// would be taken for the call's, and the macOS daemons and the helpers of the owner's applications are such processes. The
// evidence path is outside the temporary folder, as the real one is.
TEST_CASE("a process the test started outside any call is not selected whatever its sandbox allows", "[host][call_processes]") {
  auto const s        = scratch{};
  auto const home     = std::getenv("HOME");
  REQUIRE(home != nullptr);
  auto const evidence = std::filesystem::path{home} / ".local" / "state" /
                        ("centurion-call-processes-test-" + centurion::engine::crypto::random_hex_token());
  REQUIRE(std::filesystem::create_directories(evidence));
  auto       error     = std::error_code{};
  auto const calls_dir = std::filesystem::canonical(std::filesystem::temp_directory_path(), error);
  // It can write the whole of the temporary folder, so its profile allows the call's directory, and it is denied the evidence.
  auto const outsider = start("/bin/sleep 60", &calls_dir);
  auto const what     = calls::probe{.inside_ = s.path("inside"), .outside_ = evidence};
  auto       found    = false;
  for (auto round = 0; round < 40 && !found; ++round) {
    found = holds(calls::members(what), outsider);
    std::this_thread::sleep_for(50ms);
  }
  ::kill(outsider, SIGKILL);
  std::filesystem::remove_all(evidence, error);
  CHECK_FALSE(found);
}
#else
TEST_CASE("no process of a call is found where no profile names one", "[host][call_processes]") {
  CHECK(centurion::host::call_processes::members({}).empty());
}
#endif
