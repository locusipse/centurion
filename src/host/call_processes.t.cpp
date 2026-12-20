// Exercises how an agent call's processes are found by the marks Centurion set on them and ended: a process in the call's
// group or session, or one that holds the call's own temporary directory, is found; nothing else is, whatever its sandbox
// allows. Every process here is started by the test, and nothing is signalled that the test did not start.
#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#endif

import std;
import centurion.engine.crypto;
import centurion.host.call_processes;

#ifdef __APPLE__
namespace {

namespace calls = centurion::host::call_processes;
using namespace std::chrono_literals;

/// How a test process is started: in its own session or group, in a directory, holding a file, under a sandbox profile.
struct how {
  bool                  session_{false};
  bool                  group_{false};
  std::filesystem::path cwd_{};
  std::filesystem::path hold_{};
  std::string           profile_{};
};

/// The parent of @p pid, or 0 when it cannot be read.
auto parent_of(pid_t pid) -> pid_t {
  auto info = proc_bsdinfo{};
  return ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) == static_cast<int>(sizeof info)
             ? static_cast<pid_t>(info.pbi_ppid)
             : 0;
}

/// Whether @p pid is this test process's own descendant.
auto descends(pid_t pid) -> bool {
  for (auto step = 0; step < 64 && pid > 1; ++step) {
    pid = parent_of(pid);
    if (pid == ::getpid()) {
      return true;
    }
  }
  return false;
}

auto alive(pid_t pid) -> bool {
  return ::kill(pid, 0) == 0;
}

auto holds(std::vector<int> const& pids, pid_t pid) -> bool {
  return std::ranges::find(pids, pid) != pids.end();
}

/// The processes this test started: the only ones it ever signals.
class started {
  std::vector<pid_t> _pids;

public:
  started() = default;
  ~started() {
    for (auto const pid : _pids) {
      ::kill(pid, SIGKILL);
      ::waitpid(pid, nullptr, WNOHANG);
    }
  }
  started(started const&)                    = delete;
  auto operator=(started const&) -> started& = delete;

  void add(pid_t pid) {
    _pids.push_back(pid);
  }
  auto has(pid_t pid) const -> bool {
    return std::ranges::find(_pids, pid) != _pids.end();
  }

  /// A child that sleeps, started as @p mode says.
  auto spawn(how const& mode = {}) -> pid_t {
    auto const cwd     = mode.cwd_.string();
    auto const hold    = mode.hold_.string();
    auto const profile = mode.profile_;
    auto const pid     = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
      if (mode.session_) {
        ::setsid();
      }
      if (mode.group_) {
        ::setpgid(0, 0);
      }
      if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) {
        ::_exit(126);
      }
      if (!hold.empty() && ::open(hold.c_str(), O_RDONLY) < 0) {
        ::_exit(126);
      }
      if (profile.empty()) {
        ::execl("/bin/sleep", "sleep", "60", static_cast<char*>(nullptr));
      } else {
        ::execl("/usr/bin/sandbox-exec", "sandbox-exec", "-p", profile.c_str(), "/bin/sleep", "60", static_cast<char*>(nullptr));
      }
      ::_exit(127);
    }
    add(pid);
    return pid;
  }

  /// A session leader that sleeps, with two children of its own: one in its group and one in a group of its own, both in
  /// its session. Gives the leader and the two ids.
  auto family() -> std::array<pid_t, 3> {
    int ends[2];
    REQUIRE(::pipe(ends) == 0);
    auto const leader = ::fork();
    REQUIRE(leader >= 0);
    if (leader == 0) {
      ::setsid();
      pid_t mates[2] = {0, 0};
      for (auto index = 0; index < 2; ++index) {
        mates[index] = ::fork();
        if (mates[index] == 0) {
          if (index == 1) {
            ::setpgid(0, 0);
          }
          ::execl("/bin/sleep", "sleep", "60", static_cast<char*>(nullptr));
          ::_exit(127);
        }
      }
      ::write(ends[1], mates, sizeof mates);
      ::execl("/bin/sleep", "sleep", "60", static_cast<char*>(nullptr));
      ::_exit(127);
    }
    add(leader);
    pid_t mates[2] = {0, 0};
    REQUIRE(::read(ends[0], mates, sizeof mates) == static_cast<ssize_t>(sizeof mates));
    ::close(ends[0]);
    ::close(ends[1]);
    add(mates[0]);
    add(mates[1]);
    return {leader, mates[0], mates[1]};
  }

  /// Signals @p pid only if this test started it, and only if it descends from this process: anything else fails the test and
  /// is not signalled.
  auto kill_ours(pid_t pid) const -> bool {
    auto const ours = has(pid) && descends(pid);
    CHECK(ours);
    return ours && ::kill(pid, SIGKILL) == 0;
  }
};

class scratch {
  std::filesystem::path _root;

public:
  scratch() {
    auto error = std::error_code{};
    _root      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 ("centurion-call-processes-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(std::filesystem::create_directories(_root / "call"));
    REQUIRE(std::filesystem::create_directories(_root / "call-other"));
    REQUIRE(std::filesystem::create_directories(_root / "elsewhere"));
    for (auto const* name : {"call/held", "call-other/held", "elsewhere/held"}) {
      auto out = std::ofstream{_root / name};
      out << "x";
    }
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
  /// The call's own temporary directory.
  auto call() const -> std::filesystem::path {
    return path("call");
  }
};

/// Every selected process is one this test started and descends from it, checked before anything is signalled.
void require_ours(std::vector<int> const& found, started const& mine) {
  for (auto const pid : found) {
    INFO("selected pid " << pid);
    REQUIRE(mine.has(pid));
    REQUIRE(descends(pid));
  }
}

auto sorted(std::vector<int> pids) -> std::vector<int> {
  std::ranges::sort(pids);
  return pids;
}

void wait_gone(pid_t pid) {
  for (auto round = 0; round < 100; ++round) {
    ::waitpid(pid, nullptr, WNOHANG);
    if (!alive(pid)) {
      return;
    }
    std::this_thread::sleep_for(50ms);
  }
}

} // namespace

TEST_CASE("the call's group and session are found, and a process with neither mark is not", "[host][call_processes]") {
  auto const s      = scratch{};
  auto       mine   = started{};
  auto const family = mine.family();
  // None of these has the call's group, session or directory, though the first can write the whole temporary folder and
  // is denied the evidence directory, as the system's daemons and the owner's applications are.
  auto const temporary = std::filesystem::canonical(std::filesystem::temp_directory_path()).string();
  auto const sandboxed = mine.spawn({.profile_ = "(version 1)(allow default)(deny file-write*)(allow file-write* (subpath \"" +
                                                 temporary + "\") (subpath \"/dev\"))"});
  auto const plain     = mine.spawn();
  auto const left      = mine.spawn({.session_ = true, .cwd_ = "/"});
  auto const what      = calls::probe{.group_ = family[0], .tmpdir_ = s.call()};
  auto       found     = calls::members(what);
  for (auto round = 0; round < 40 && found.size() < 3; ++round) {
    std::this_thread::sleep_for(50ms);
    found = calls::members(what);
  }
  require_ours(found, mine);
  CHECK(sorted(found) == sorted({family[0], family[1], family[2]}));
  CHECK_FALSE(holds(found, sandboxed));
  CHECK_FALSE(holds(found, plain));
  CHECK_FALSE(holds(found, left));
  CHECK_FALSE(holds(found, ::getpid()));

  auto const survivors = calls::end(what, [&](int pid) { return mine.kill_ours(pid); });
  CHECK(survivors.empty());
  for (auto const pid : family) {
    wait_gone(pid);
    CHECK_FALSE(alive(pid));
  }
  // What had neither mark is still running.
  CHECK(alive(sandboxed));
  CHECK(alive(plain));
  CHECK(alive(left));
}

TEST_CASE("a process that left the session and holds the call's temporary directory is found, any other is not",
          "[host][call_processes]") {
  auto const s    = scratch{};
  auto       mine = started{};
  // Each took itself out of the call's session; two still hold the call's directory, by an open file and as its directory.
  auto const by_file = mine.spawn({.session_ = true, .cwd_ = "/", .hold_ = s.path("call/held")});
  auto const by_cwd  = mine.spawn({.session_ = true, .cwd_ = s.call()});
  // The directory beside it whose name begins with the call's, another directory and nothing at all are not the call's.
  auto const neighbour = mine.spawn({.session_ = true, .cwd_ = "/", .hold_ = s.path("call-other/held")});
  auto const away      = mine.spawn({.session_ = true, .cwd_ = "/", .hold_ = s.path("elsewhere/held")});
  auto const nothing   = mine.spawn({.session_ = true, .cwd_ = "/"});
  auto const what      = calls::probe{.tmpdir_ = s.call()};
  auto       found     = calls::members(what);
  for (auto round = 0; round < 40 && found.size() < 2; ++round) {
    std::this_thread::sleep_for(50ms);
    found = calls::members(what);
  }
  require_ours(found, mine);
  CHECK(sorted(found) == sorted({by_file, by_cwd}));

  CHECK(calls::end(what, [&](int pid) { return mine.kill_ours(pid); }).empty());
  wait_gone(by_file);
  wait_gone(by_cwd);
  CHECK_FALSE(alive(by_file));
  CHECK_FALSE(alive(by_cwd));
  CHECK(alive(neighbour));
  CHECK(alive(away));
  CHECK(alive(nothing));
}

// The mark is Centurion's: a profile that lets a process write what a call's does names nothing of the call. The evidence
// path is outside the temporary folder, as the real one is, and the process can write the whole temporary folder.
TEST_CASE("a process the test started outside any call is not selected whatever its sandbox allows", "[host][call_processes]") {
  auto const s    = scratch{};
  auto       mine = started{};
  auto const home = std::getenv("HOME");
  REQUIRE(home != nullptr);
  auto const evidence = std::filesystem::path{home} / ".local" / "state" /
                        ("centurion-call-processes-test-" + centurion::engine::crypto::random_hex_token());
  REQUIRE(std::filesystem::create_directories(evidence));
  auto       error     = std::error_code{};
  auto const temporary = std::filesystem::canonical(std::filesystem::temp_directory_path(), error).string();
  auto const outsider  = mine.spawn({.profile_ = "(version 1)(allow default)(deny file-write*)(allow file-write* (subpath \"" +
                                                 temporary + "\") (subpath \"/dev\"))"});
  auto const what      = calls::probe{.group_ = 0, .tmpdir_ = s.call()};
  auto       found     = false;
  for (auto round = 0; round < 20 && !found; ++round) {
    auto const members = calls::members(what);
    require_ours(members, mine);
    found = holds(members, outsider);
    std::this_thread::sleep_for(50ms);
  }
  std::filesystem::remove_all(evidence, error);
  CHECK_FALSE(found);
  CHECK(calls::members(what).empty());
}

TEST_CASE("the host's own group and session are never a call's", "[host][call_processes]") {
  auto const s = scratch{};
  CHECK(calls::members({.group_ = static_cast<int>(::getpgrp()), .tmpdir_ = {}}).empty());
  CHECK(calls::members({.group_ = static_cast<int>(::getsid(0)), .tmpdir_ = {}}).empty());
  CHECK(calls::members({.group_ = 1, .tmpdir_ = {}}).empty());
  CHECK(calls::members({.group_ = 0, .tmpdir_ = {}}).empty());
  CHECK(calls::members({.group_ = 0, .tmpdir_ = "relative"}).empty());
}

TEST_CASE("a process that cannot be ended is reported", "[host][call_processes]") {
  auto const s    = scratch{};
  auto       mine = started{};
  auto const held = mine.spawn({.session_ = true, .cwd_ = "/", .hold_ = s.path("call/held")});
  auto const what = calls::probe{.tmpdir_ = s.call()};
  for (auto round = 0; round < 40 && calls::members(what).empty(); ++round) {
    std::this_thread::sleep_for(50ms);
  }
  auto       sent      = 0;
  auto const survivors = calls::end(what, [&](int pid) {
    REQUIRE(mine.has(pid));
    ++sent;
    return false;
  });
  CHECK(holds(survivors, held));
  CHECK(sent == 5);
}
#else
TEST_CASE("no process of a call is found where no mark names one", "[host][call_processes]") {
  CHECK(centurion::host::call_processes::members({}).empty());
}
#endif
