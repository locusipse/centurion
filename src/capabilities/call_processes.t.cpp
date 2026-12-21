// Exercises how an agent call's processes are found by the process group and session the call ran in and by the window
// between its start and its end, and ended: a process of the owner that is in the call's group or session and began inside
// the window is found; nothing else is, whatever its sandbox allows, whatever directory it is in and whatever it holds open.
// Every process here is started by the test, and the test signals a process only after it has checked that the process is one
// it started, by the start time it recorded then: a process id alone may have been reused.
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
import centurion.capabilities.call_processes;

#ifdef __APPLE__
namespace {

namespace calls = centurion::capabilities::call_processes;
using namespace std::chrono_literals;
using clock_type = std::chrono::system_clock;

/// How a test process is started: in its own session or group or in an existing one, in a directory, holding a file, under a
/// sandbox profile.
struct how {
  bool                  session_{false};
  bool                  group_{false};
  pid_t                 join_{0}; ///< The group to join; the group must exist and be in this test's session.
  std::filesystem::path cwd_{};
  std::filesystem::path hold_{};
  std::string           profile_{};
};

/// When @p pid began, in microseconds since the epoch, or nothing when it cannot be read or is gone.
auto began(pid_t pid) -> std::optional<std::int64_t> {
  auto info = proc_bsdinfo{};
  if (::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) != static_cast<int>(sizeof info)) {
    return std::nullopt;
  }
  return static_cast<std::int64_t>(info.pbi_start_tvsec) * 1'000'000 + static_cast<std::int64_t>(info.pbi_start_tvusec);
}

auto alive(pid_t pid) -> bool {
  return ::kill(pid, 0) == 0;
}

auto holds(std::vector<int> const& pids, pid_t pid) -> bool {
  return std::ranges::find(pids, pid) != pids.end();
}

/// The processes this test started, each with the start time recorded when the test saw it: the only ones it ever signals.
class started {
  std::vector<std::pair<pid_t, std::int64_t>> _pids;

public:
  started() = default;
  ~started() {
    for (auto const& [pid, time] : _pids) {
      if (began(pid) == time) {
        ::kill(pid, SIGKILL);
      }
      ::waitpid(pid, nullptr, WNOHANG);
    }
  }
  started(started const&)                    = delete;
  auto operator=(started const&) -> started& = delete;

  void add(pid_t pid) {
    auto const time = began(pid);
    REQUIRE(time);
    _pids.emplace_back(pid, *time);
  }
  /// Whether @p pid is a process this test started, still alive and with the start time recorded for it.
  auto ours(pid_t pid) const -> bool {
    auto const found = std::ranges::find_if(_pids, [&](auto const& entry) { return entry.first == pid; });
    return found != _pids.end() && began(pid) == found->second;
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
      if (mode.join_ != 0 && ::setpgid(0, mode.join_) != 0) {
        ::_exit(125);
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
    if (mode.group_) {
      ::setpgid(pid, pid); // the child does it too; whichever comes first, the group exists when this returns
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

  /// Signals @p pid only if this test started it and it still has the start time recorded: anything else fails the test and
  /// is not signalled.
  auto kill_ours(pid_t pid) const -> bool {
    auto const mine = ours(pid);
    CHECK(mine);
    return mine && ::kill(pid, SIGKILL) == 0;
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
    REQUIRE(std::filesystem::create_directories(_root / "elsewhere"));
    for (auto const* name : {"call/held", "elsewhere/held"}) {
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
};

/// Every selected process is one this test started, alive with its recorded start time, checked before anything is signalled.
void require_ours(std::vector<int> const& found, started const& mine) {
  for (auto const pid : found) {
    INFO("selected pid " << pid);
    REQUIRE(mine.ours(pid));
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

/// The members of @p what once at least @p count are there, or after two seconds.
auto settled(calls::probe const& what, std::size_t count) -> std::vector<int> {
  auto found = calls::members(what);
  for (auto round = 0; round < 40 && found.size() < count; ++round) {
    std::this_thread::sleep_for(50ms);
    found = calls::members(what);
  }
  return found;
}

} // namespace

TEST_CASE("the call's group and session are found, and a process with neither is not", "[host][call_processes]") {
  auto       mine   = started{};
  auto const before = clock_type::now();
  auto const family = mine.family();
  // None of these is in the call's group or session, though the first can write the whole temporary folder and is denied
  // the evidence directory, as the system's daemons and the owner's applications are.
  auto const temporary = std::filesystem::canonical(std::filesystem::temp_directory_path()).string();
  auto const sandboxed = mine.spawn({.profile_ = "(version 1)(allow default)(deny file-write*)(allow file-write* (subpath \"" +
                                                 temporary + "\") (subpath \"/dev\"))"});
  auto const plain     = mine.spawn();
  auto const left      = mine.spawn({.session_ = true, .cwd_ = "/"});
  auto const what      = calls::probe{.group_ = family[0], .started_ = before, .ended_ = clock_type::now() + 1h};
  auto const found     = settled(what, 3);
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
  CHECK(mine.ours(sandboxed));
  CHECK(mine.ours(plain));
  CHECK(mine.ours(left));
}

// A group or session number is its leader's process id, and once the group has no member the number may be taken by any
// process. A process that began after the call ended is not the call's, whatever group it is in.
TEST_CASE("a process that joins the call's group after the call ended is not selected", "[host][call_processes]") {
  auto       mine   = started{};
  auto const before = clock_type::now();
  auto const leader = mine.spawn({.group_ = true});
  auto const early  = mine.spawn({.join_ = leader});
  auto const over   = calls::probe{.group_ = leader, .started_ = before, .ended_ = clock_type::now()};
  std::this_thread::sleep_for(100ms);
  auto const late = mine.spawn({.join_ = leader});
  for (auto round = 0;
       round < 40 && !holds(calls::members({.group_ = leader, .started_ = before, .ended_ = clock_type::now()}), late); ++round) {
    std::this_thread::sleep_for(50ms);
  }
  // The late process is in the group: a window that has not closed names it. The call's own window does not.
  auto const open = calls::members({.group_ = leader, .started_ = before, .ended_ = clock_type::now()});
  CHECK(holds(open, late));
  auto const found = calls::members(over);
  require_ours(found, mine);
  CHECK(sorted(found) == sorted({leader, early}));
  CHECK_FALSE(holds(found, late));

  CHECK(calls::end(over, [&](int pid) { return mine.kill_ours(pid); }).empty());
  wait_gone(leader);
  wait_gone(early);
  CHECK_FALSE(alive(leader));
  CHECK_FALSE(alive(early));
  // It was never signalled.
  CHECK(mine.ours(late));
  CHECK(alive(late));
}

TEST_CASE("a process that began before the call is not selected", "[host][call_processes]") {
  auto       mine = started{};
  auto const old  = mine.spawn({.group_ = true});
  std::this_thread::sleep_for(100ms);
  auto const what  = calls::probe{.group_ = old, .started_ = clock_type::now(), .ended_ = clock_type::now() + 1h};
  auto const found = calls::members(what);
  CHECK_FALSE(holds(found, old));
  CHECK(found.empty());
}

// The call's worktree, a file in it and its temporary directory are no mark: a call can move or link files so that another
// process appears to hold them, and any process of the owner may work in a directory a call writes.
TEST_CASE("a process with the call's directory as its own or holding a file of it is not selected", "[host][call_processes]") {
  auto const s       = scratch{};
  auto       mine    = started{};
  auto const before  = clock_type::now();
  auto const leader  = mine.spawn({.group_ = true});
  auto const by_cwd  = mine.spawn({.session_ = true, .cwd_ = s.path("call")});
  auto const by_file = mine.spawn({.session_ = true, .cwd_ = "/", .hold_ = s.path("call/held")});
  auto const away    = mine.spawn({.session_ = true, .cwd_ = "/", .hold_ = s.path("elsewhere/held")});
  auto const what    = calls::probe{.group_ = leader, .started_ = before, .ended_ = clock_type::now() + 1h};
  std::this_thread::sleep_for(200ms);
  auto const found = calls::members(what);
  require_ours(found, mine);
  CHECK(sorted(found) == sorted({leader}));
  CHECK_FALSE(holds(found, by_cwd));
  CHECK_FALSE(holds(found, by_file));
  CHECK_FALSE(holds(found, away));
  CHECK(calls::end(what, [&](int pid) { return mine.kill_ours(pid); }).empty());
  wait_gone(leader);
  CHECK(mine.ours(by_cwd));
  CHECK(alive(by_cwd));
  CHECK(alive(by_file));
  CHECK(alive(away));
}

// The mark is Centurion's: a profile that lets a process write what a call's does names nothing of the call.
TEST_CASE("a process the test started outside any call is not selected whatever its sandbox allows", "[host][call_processes]") {
  auto       mine   = started{};
  auto const before = clock_type::now();
  auto const leader = mine.spawn({.group_ = true});
  auto const home   = std::getenv("HOME");
  REQUIRE(home != nullptr);
  auto const evidence = std::filesystem::path{home} / ".local" / "state" /
                        ("centurion-call-processes-test-" + centurion::engine::crypto::random_hex_token());
  REQUIRE(std::filesystem::create_directories(evidence));
  auto       error     = std::error_code{};
  auto const temporary = std::filesystem::canonical(std::filesystem::temp_directory_path(), error).string();
  auto const outsider  = mine.spawn({.profile_ = "(version 1)(allow default)(deny file-write*)(allow file-write* (subpath \"" +
                                                 temporary + "\") (subpath \"/dev\"))"});
  auto const what      = calls::probe{.group_ = leader, .started_ = before, .ended_ = clock_type::now() + 1h};
  auto       found     = false;
  for (auto round = 0; round < 20 && !found; ++round) {
    auto const members = calls::members(what);
    require_ours(members, mine);
    found = holds(members, outsider);
    std::this_thread::sleep_for(50ms);
  }
  std::filesystem::remove_all(evidence, error);
  CHECK_FALSE(found);
}

TEST_CASE("the host's own group and session are never a call's, and a call without a window has no member",
          "[host][call_processes]") {
  auto const before = clock_type::now();
  auto const after  = before + 1h;
  CHECK(calls::members({.group_ = static_cast<int>(::getpgrp()), .started_ = before, .ended_ = after}).empty());
  CHECK(calls::members({.group_ = static_cast<int>(::getsid(0)), .started_ = before, .ended_ = after}).empty());
  CHECK(calls::members({.group_ = 1, .started_ = before, .ended_ = after}).empty());
  CHECK(calls::members({.group_ = 0, .started_ = before, .ended_ = after}).empty());
  auto       mine   = started{};
  auto const leader = mine.spawn({.group_ = true});
  // No start, or an end before the start: no window.
  CHECK(calls::members({.group_ = leader, .started_ = {}, .ended_ = after}).empty());
  CHECK(calls::members({.group_ = leader, .started_ = after, .ended_ = before}).empty());
  CHECK(calls::members({.group_ = leader}).empty());
  CHECK(calls::members({.group_ = leader, .started_ = before, .ended_ = after}) == std::vector<int>{leader});
}

TEST_CASE("a process that cannot be ended is reported", "[host][call_processes]") {
  auto       mine      = started{};
  auto const before    = clock_type::now();
  auto const held      = mine.spawn({.group_ = true});
  auto const what      = calls::probe{.group_ = held, .started_ = before, .ended_ = clock_type::now() + 1h};
  auto       sent      = 0;
  auto const survivors = calls::end(what, [&](int pid) {
    REQUIRE(mine.ours(pid));
    ++sent;
    return false;
  });
  CHECK(holds(survivors, held));
  CHECK(sent == 5);
}

// What ending reports for the host's log: every process it selected, once each however many rounds it took, and the ones
// that were still there at the end.
TEST_CASE("ending a call's processes reports each process found once and those left", "[host][call_processes]") {
  auto       mine   = started{};
  auto const before = clock_type::now();
  auto const family = mine.family();
  auto const what   = calls::probe{.group_ = family[0], .started_ = before, .ended_ = clock_type::now() + 1h};
  auto const ended  = calls::end_counted(what, [&](int pid) { return mine.kill_ours(pid); });
  CHECK(sorted(ended.found_) == sorted({family[0], family[1], family[2]}));
  CHECK(ended.left_.empty());
  for (auto const pid : family) {
    wait_gone(pid);
  }

  auto const held  = mine.spawn({.group_ = true});
  auto const stuck = calls::probe{.group_ = held, .started_ = before, .ended_ = clock_type::now() + 1h};
  auto const left  = calls::end_counted(stuck, [&](int pid) {
    REQUIRE(mine.ours(pid));
    return false;
  });
  CHECK(left.found_ == std::vector<int>{held});
  CHECK(left.left_ == std::vector<int>{held});
  CHECK(calls::end_counted({}).found_.empty());
}

// A process id read once may name another process by the time the signal is sent: the process ended and its id was taken. Each
// process is looked at again right before it is signalled, and one that is gone, or no longer in the call's group or
// session, or began outside the window, is not signalled.
TEST_CASE("a process that ended between its selection and the signal is not signalled", "[host][call_processes]") {
  auto       mine   = started{};
  auto const before = clock_type::now();
  auto const gone   = mine.spawn({.group_ = true});
  auto const what   = calls::probe{.group_ = gone, .started_ = before, .ended_ = clock_type::now() + 1h};
  REQUIRE(holds(settled(what, 1), gone));
  auto       sent  = std::vector<int>{};
  auto const after = [&] {
    // The selected process ends and is reaped before the first signal.
    REQUIRE(mine.ours(gone));
    ::kill(gone, SIGKILL);
    ::waitpid(gone, nullptr, 0);
  };
  auto const survivors = calls::end(
      what,
      [&](int pid) {
        sent.push_back(pid);
        return false;
      },
      after);
  CHECK(sent.empty());
  CHECK(survivors.empty());
}

// Every test that runs a real call gives its settings this hook, so a process the test did not start is never signalled.
TEST_CASE("the hook for a test signals only a process the test recorded, and only one that began after it did",
          "[host][call_processes]") {
  auto       mine  = started{};
  auto const since = clock_type::now() - 1s;
  auto const dir =
      std::filesystem::temp_directory_path() / ("centurion-recorded-" + centurion::engine::crypto::random_hex_token());
  auto const pids    = dir / "pids";
  auto       refused = std::vector<int>{};
  REQUIRE(std::filesystem::create_directories(dir));
  auto const recorded_one = mine.spawn();
  auto const other        = mine.spawn();
  {
    auto out = std::ofstream{pids};
    out << recorded_one << '\n';
  }
  auto const hook = calls::signal_only_recorded(pids, since, [&](int pid) { refused.push_back(pid); });
  REQUIRE(hook);
  // A process that was not recorded is refused and left alone.
  CHECK_FALSE(hook(other));
  CHECK(refused == std::vector<int>{other});
  CHECK(alive(other));
  // A process the host selects that is not a process at all, or not a real one, is refused too.
  CHECK_FALSE(hook(0));
  CHECK_FALSE(hook(1));
  CHECK(alive(other));
  // The recorded one is signalled.
  CHECK(hook(recorded_one));
  for (auto wait = 0; wait < 60 && alive(recorded_one) && !::waitpid(recorded_one, nullptr, WNOHANG); ++wait) {
    std::this_thread::sleep_for(50ms);
  }
  CHECK(refused.size() == 3);
  // One that began before the test did is refused although it is recorded.
  auto const late      = clock_type::now() + 1h;
  auto const hook_late = calls::signal_only_recorded(pids, late, [&](int pid) { refused.push_back(pid); });
  auto       again     = mine.spawn();
  {
    auto out = std::ofstream{pids, std::ios::app};
    out << again << '\n';
  }
  CHECK_FALSE(hook_late(again));
  CHECK(alive(again));
  // No file records nothing.
  auto const none = calls::signal_only_recorded(dir / "absent", since, [&](int pid) { refused.push_back(pid); });
  CHECK_FALSE(none(again));
  CHECK(alive(again));
  std::filesystem::remove_all(dir);
}
#else
TEST_CASE("no process of a call is found where no mark names one", "[host][call_processes]") {
  CHECK(centurion::capabilities::call_processes::members({}).empty());
}
#endif
