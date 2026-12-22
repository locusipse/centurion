// Exercises how an agent call's processes are found by the process group and session the call ran in and by the window
// between its start and its end, and ended: a process of the owner that is in the call's group or session and began inside
// the window is found; nothing else is, whatever its sandbox allows, whatever directory it is in and whatever it holds open.
// Every process here is started by the test, and the test signals a process only after it has checked that the process is one
// it started, by the start time it recorded then: a process id alone may have been reused.
#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#if defined(__APPLE__)
#include <dlfcn.h>
#endif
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

/// Waits until @p pid has ended, though another process holds it as a zombie: it is gone from the system's list or its status
/// says so.
void wait_ended(pid_t pid) {
  for (auto round = 0; round < 100; ++round) {
    auto info = proc_bsdinfo{};
    if (::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) != static_cast<int>(sizeof info) || info.pbi_status == 5U) {
      return;
    }
    std::this_thread::sleep_for(20ms);
  }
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

/// A call started as the host starts it: the anchor program as the leader of a session of its own, running a vendor program that
/// the test gives. The test is the leader's parent. The marks are what the host would build from the anchor's report.
struct anchored {
  pid_t        leader_{0};
  calls::probe probe_{};
};

auto start_anchored(started& mine, scratch const& place, std::vector<std::string> vendor) -> anchored {
  auto const report = place.path("report");
  auto const before = clock_type::now();
  auto const until  = std::chrono::duration_cast<std::chrono::seconds>((clock_type::now() + 120s).time_since_epoch()).count();
  auto       words  = std::vector<std::string>{CENTURION_CALL_ANCHOR,      "--report", report.string(),       "--host",
                                               std::to_string(::getpid()), "--until",  std::to_string(until), "--"};
  words.insert(words.end(), vendor.begin(), vendor.end());
  auto argv = std::vector<char*>{};
  for (auto& word : words) {
    argv.push_back(word.data());
  }
  argv.push_back(nullptr);
  auto const leader = ::fork();
  REQUIRE(leader >= 0);
  if (leader == 0) {
    ::setsid();
    ::execv(argv[0], argv.data());
    ::_exit(126);
  }
  mine.add(leader);
  auto out = anchored{.leader_ = leader};
  for (auto wait = 0; wait < 600; ++wait) {
    if (auto const read = calls::read_report(report); read && read->anchor_) {
      mine.add(read->anchor_->pid_);
      out.probe_ = {.group_   = leader,
                    .started_ = before,
                    .ended_   = clock_type::now() + 1h,
                    .anchor_  = read->anchor_,
                    .program_ = CENTURION_CALL_ANCHOR};
      break;
    }
    std::this_thread::sleep_for(10ms);
  }
  REQUIRE(out.probe_.anchor_);
  return out;
}

/// The ids a vendor program wrote into @p file, once @p count of them are there or after ten seconds.
auto written(std::filesystem::path const& file, std::size_t count) -> std::vector<int> {
  auto ids = std::vector<int>{};
  for (auto wait = 0; wait < 1000 && ids.size() < count; ++wait) {
    ids.clear();
    auto in = std::ifstream{file};
    for (auto id = 0; in >> id;) {
      ids.push_back(id);
    }
    std::this_thread::sleep_for(10ms);
  }
  return ids;
}

/// A perl program that starts @p count processes that detach, one way each in turn, and writes each one's id to its first
/// argument: a plain child, a child in a session of its own, a double fork, and a double fork with an empty environment. Each
/// ends as `sleep`, so a hundred of them are light. @p pause makes the middle process of a double fork wait that many
/// microseconds before it forks the last one. When @p gate is a path, the leader and each middle process stay until that file
/// exists (for at most ten seconds) and only then end.
auto detaching_program(std::size_t count, int pause, std::string const& gate = {}) -> std::string {
  auto const hold =
      gate.empty() ? std::string{} : "for (1 .. 1000) { last if -e q(" + gate + "); select(undef, undef, undef, 0.01) } ";
  return "use POSIX; my ($f) = @ARGV; for my $i (0 .. " + std::to_string(count - 1) +
         ") { my $how = $i % 4; defined(my $a = fork) or die; "
         "next if $a; POSIX::setsid() if $how >= 1; if ($how >= 2) { select(undef, undef, undef, " +
         std::to_string(pause) + " / 1e6); defined(my $b = fork) or die; if ($b) { " + hold +
         "exit 0 } } %ENV = () if $how == 3; open(my $o, q(>>), $f) or die; "
         "print $o \"$$\\n\"; close $o; exec q(/bin/sleep), q(120); } " +
         hold + "exit 0";
}

/// A scratch directory's own file for a name.
auto script_of(std::string program, std::filesystem::path const& pids) -> std::vector<std::string> {
  return {"/usr/bin/perl", "-e", std::move(program), pids.string()};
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

// The anchor is the process the system holds responsible for everything the vendor program starts, in whatever session, for as
// long as it lives. A process that called `setsid` is in no group or session of the call and is found through it.
TEST_CASE("a process that called setsid under the anchor is found by its responsible process", "[host][call_processes]") {
  auto const place = scratch{};
  auto       mine  = started{};
  auto const pids  = place.path("pids");
  auto const call  = start_anchored(mine, place, script_of(detaching_program(4, 1000), pids));
  auto const ids   = written(pids, 4);
  REQUIRE(ids.size() == 4);
  for (auto const pid : ids) {
    mine.add(pid);
  }
  auto selected = std::vector<calls::member>{};
  for (auto round = 0; round < 100 && selected.size() < 4; ++round) {
    selected = calls::selected(call.probe_);
    std::this_thread::sleep_for(20ms);
  }
  for (auto const& found : selected) {
    INFO("selected pid " << found.pid_);
    REQUIRE(mine.ours(found.pid_));
  }
  // Every one is found. The plain child is in the call's group; the three that left the group and the session are found by
  // their responsible process.
  for (auto const pid : ids) {
    CAPTURE(pid);
    auto const at = std::ranges::find_if(selected, [&](calls::member const& entry) { return entry.pid_ == pid; });
    REQUIRE(at != selected.end());
    CHECK(calls::responsible_for(pid) == std::optional{call.probe_.anchor_->pid_});
  }
  CHECK(std::ranges::count_if(selected, [](calls::member const& entry) { return entry.by_ == calls::found_by::group; }) == 1);
  CHECK(std::ranges::count_if(selected, [](calls::member const& entry) { return entry.by_ == calls::found_by::responsible; }) ==
        3);
  auto const left = calls::end_counted(call.probe_, [&](int pid) { return mine.kill_ours(pid); });
  CHECK(left.left_.empty());
  CHECK(sorted(left.found_) == sorted(ids));
  CHECK(std::ranges::count(left.found_by_, calls::found_by::responsible) == 3);
  for (auto const pid : ids) {
    wait_gone(pid);
    CHECK_FALSE(alive(pid));
  }
  CHECK(calls::end_anchor(call.probe_));
}

TEST_CASE("a process the anchor holds that began after the window's end is still selected, and by that mark alone",
          "[host][call_processes]") {
  auto const place = scratch{};
  auto       mine  = started{};
  auto const pids  = place.path("pids");
  auto call = start_anchored(mine, place, script_of("select(undef, undef, undef, 0.8);" + detaching_program(4, 1000), pids));
  // The window ends now; the vendor program starts its processes after it.
  call.probe_.ended_ = clock_type::now();
  auto const ids     = written(pids, 4);
  REQUIRE(ids.size() == 4);
  for (auto const pid : ids) {
    mine.add(pid);
  }
  auto selected = std::vector<calls::member>{};
  for (auto round = 0; round < 100 && selected.size() < 4; ++round) {
    selected = calls::selected(call.probe_);
    std::this_thread::sleep_for(20ms);
  }
  // The plain child is in the call's group too, but the group is not named once the window has ended: all four are the
  // anchor's.
  for (auto const& found : selected) {
    INFO("selected pid " << found.pid_);
    REQUIRE(mine.ours(found.pid_));
    CHECK(found.by_ == calls::found_by::responsible);
  }
  CHECK(selected.size() == 4);
  auto const left = calls::end_counted(call.probe_, [&](int pid) { return mine.kill_ours(pid); });
  CHECK(left.left_.empty());
  CHECK(left.found_.size() == 4);
  CHECK(calls::end_anchor(call.probe_));
}

TEST_CASE("every grandchild of a hundred double forks is found while the anchor lives", "[host][call_processes]") {
  auto const place = scratch{};
  auto       mine  = started{};
  auto const pids  = place.path("pids");
  // A hundred detached processes, a quarter of them with no pause at all between the forks, as a loop in a command can be.
  auto const call = start_anchored(mine, place, script_of(detaching_program(100, 0), pids));
  auto const ids  = written(pids, 100);
  REQUIRE(ids.size() == 100);
  for (auto const pid : ids) {
    mine.add(pid);
  }
  auto selected = calls::selected(call.probe_);
  for (auto round = 0; round < 100 && selected.size() < ids.size(); ++round) {
    std::this_thread::sleep_for(20ms);
    selected = calls::selected(call.probe_);
  }
  for (auto const& found : selected) {
    INFO("selected pid " << found.pid_);
    REQUIRE(mine.ours(found.pid_));
  }
  auto found = std::vector<int>{};
  for (auto const& entry : selected) {
    found.push_back(entry.pid_);
  }
  CHECK(sorted(found) == sorted(ids));
  auto const ended = calls::end_counted(call.probe_, [&](int pid) { return mine.kill_ours(pid); });
  CHECK(ended.left_.empty());
  CHECK(ended.found_.size() == ids.size());
  CHECK(calls::end_anchor(call.probe_));
}

// What the call's anchor is not responsible for is never found, whatever the owner runs at the same time: the test's own
// processes, one that disclaimed the responsibility itself, one a service of the system started.
TEST_CASE("a process outside the anchor's tree is never found", "[host][call_processes]") {
  auto const place  = scratch{};
  auto       mine   = started{};
  auto const pids   = place.path("pids");
  auto const inner  = place.path("inner");
  auto const nested = place.path("nested");
  // The vendor program starts another anchor, which disclaims the responsibility again: what that one starts is its own.
  auto const script =
      "echo $$ >> " + pids.string() +
      "; /usr/bin/perl -e 'use POSIX; POSIX::setsid(); exec @ARGV' " CENTURION_CALL_ANCHOR " --report " + inner.string() +
      " --host $$ --until " +
      std::to_string(std::chrono::duration_cast<std::chrono::seconds>((clock_type::now() + 100s).time_since_epoch()).count()) +
      " -- /bin/sh -c 'echo $$ >> " + nested.string() + "; exec /bin/sleep 60' & wait";
  auto const outside = mine.spawn({.session_ = true});
  auto const plain   = mine.spawn();
  auto const call    = start_anchored(mine, place, {"/bin/sh", "-c", script});
  auto const nest    = written(nested, 1);
  REQUIRE(nest.size() == 1);
  mine.add(nest.front());
  if (auto const report = calls::read_report(inner); report && report->anchor_) {
    mine.add(report->anchor_->pid_);
  }
  std::this_thread::sleep_for(200ms);
  // The vendor program's own shell and the inner trampoline are the call's and are selected; none is signalled here.
  auto const found = calls::members(call.probe_);
  CHECK_FALSE(holds(found, outside));
  CHECK_FALSE(holds(found, plain));
  CHECK_FALSE(holds(found, nest.front()));
  CHECK_FALSE(holds(found, ::getpid()));
  CHECK(calls::responsible_for(nest.front()) != std::optional{call.probe_.anchor_->pid_});
  CHECK(mine.ours(outside));
  CHECK(mine.ours(plain));
  CHECK(mine.ours(nest.front()));
  CHECK(calls::end_anchor(call.probe_));
}

TEST_CASE("a job the system's launcher started is not the anchor's", "[host][call_processes]") {
  auto const place = scratch{};
  auto       mine  = started{};
  auto const label = "centurion.test." + centurion::engine::crypto::random_hex_token().substr(0, 16);
  auto const call  = start_anchored(mine, place, {"/bin/sh", "-c", "sleep 30"});
  if (std::system(("/bin/launchctl submit -l " + label + " -- /bin/sleep 60 >/dev/null 2>&1").c_str()) != 0) {
    SKIP("the system's launcher does not accept a job here");
  }
  // The job is removed by its own label, which only this test knows.
  auto const remove = [&] { std::system(("/bin/launchctl remove " + label + " >/dev/null 2>&1").c_str()); };
  auto       pid    = 0;
  for (auto wait = 0; wait < 50 && pid == 0; ++wait) {
    auto const pipe = ::popen(("/bin/launchctl list " + label + " 2>/dev/null").c_str(), "r");
    auto       text = std::string{};
    if (pipe != nullptr) {
      auto buffer = std::array<char, 512>{};
      while (std::fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr) {
        text += buffer.data();
      }
      ::pclose(pipe);
    }
    if (auto const at = text.find("\"PID\" = "); at != std::string::npos) {
      pid = std::atoi(text.c_str() + at + 8);
    }
    std::this_thread::sleep_for(100ms);
  }
  if (pid == 0) {
    remove();
    SKIP("the job did not start");
  }
  auto const found = calls::members(call.probe_);
  CHECK_FALSE(holds(found, pid));
  CHECK(calls::responsible_for(pid) != std::optional{call.probe_.anchor_->pid_});
  remove();
  CHECK(calls::end_anchor(call.probe_));
}

TEST_CASE("once the anchor has ended its mark selects nothing, and the loss is reported", "[host][call_processes]") {
  auto const place = scratch{};
  auto       mine  = started{};
  auto const pids  = place.path("pids");
  auto const call  = start_anchored(mine, place, script_of(detaching_program(4, 1000), pids));
  auto const ids   = written(pids, 4);
  REQUIRE(ids.size() == 4);
  for (auto const pid : ids) {
    mine.add(pid);
  }
  CHECK(calls::anchor_valid(call.probe_));
  REQUIRE(mine.kill_ours(call.probe_.anchor_->pid_));
  for (auto wait = 0; wait < 100 && calls::anchor_valid(call.probe_); ++wait) {
    std::this_thread::sleep_for(20ms);
  }
  CHECK_FALSE(calls::anchor_valid(call.probe_));
  // The group of the call is empty by now; what the anchor held is attributed to each process itself again.
  for (auto const pid : ids) {
    CHECK(calls::responsible_for(pid) != std::optional{call.probe_.anchor_->pid_});
  }
  auto marks   = call.probe_;
  marks.group_ = 0;
  CHECK(calls::members(marks).empty());
  CHECK(calls::end_anchor(marks));
  for (auto const pid : ids) {
    CHECK(mine.ours(pid));
  }
}

TEST_CASE("an anchor whose unique id differs is no anchor", "[host][call_processes]") {
  auto const place = scratch{};
  auto       mine  = started{};
  auto const pids  = place.path("pids");
  auto const call  = start_anchored(mine, place, script_of(detaching_program(4, 1000), pids));
  auto const ids   = written(pids, 4);
  REQUIRE(ids.size() == 4);
  for (auto const pid : ids) {
    mine.add(pid);
  }
  CHECK_FALSE(calls::members(call.probe_).empty());
  auto marks = call.probe_;
  marks.anchor_->unique_ += 1;
  marks.group_ = 0;
  CHECK_FALSE(calls::anchor_valid(marks));
  CHECK(calls::members(marks).empty());
  // It is not ended either: a process that is not the anchor is not the host's to kill.
  CHECK(calls::end_anchor(marks));
  CHECK(mine.ours(call.probe_.anchor_->pid_));
  // The program must be the one the host started.
  marks          = call.probe_;
  marks.program_ = "/bin/sleep";
  CHECK_FALSE(calls::anchor_valid(marks));
  CHECK(calls::anchor_valid(call.probe_));
}

TEST_CASE("the anchor is never selected and is ended after the call's processes", "[host][call_processes]") {
  auto const place = scratch{};
  auto       mine  = started{};
  auto const pids  = place.path("pids");
  auto const call  = start_anchored(mine, place, script_of(detaching_program(4, 1000), pids));
  auto const ids   = written(pids, 4);
  REQUIRE(ids.size() == 4);
  for (auto const pid : ids) {
    mine.add(pid);
  }
  auto const anchor = call.probe_.anchor_->pid_;
  // The anchor is in the call's session, which names the call's leader; it is still not selected.
  CHECK(::getsid(anchor) == call.leader_);
  auto       sent  = std::vector<int>{};
  auto const ended = calls::end_counted(call.probe_, [&](int pid) {
    sent.push_back(pid);
    return mine.kill_ours(pid);
  });
  CHECK_FALSE(holds(sent, anchor));
  CHECK_FALSE(holds(ended.found_, anchor));
  CHECK(alive(anchor));
  CHECK(calls::anchor_valid(call.probe_));
  CHECK(calls::end_anchor(call.probe_));
  wait_gone(anchor);
  CHECK_FALSE(alive(anchor));
}

// The second mark, for a call started without an anchor: the host watches the leader's descendants as they start, and names a
// process by the unique id it saw. The leader and the middle processes of the double forks stay until the tracker has stopped:
// a parent that forks and ends at once, before the tracker lists its children, is the miss the tracker accepts.
TEST_CASE("without the responsibility symbols a setsid child is found as a descendant", "[host][call_processes]") {
  auto const place  = scratch{};
  auto       mine   = started{};
  auto const pids   = place.path("pids");
  auto const before = clock_type::now();
  auto const gate   = place.path("gate");
  auto       words  = script_of(detaching_program(4, 100'000, gate.string()), pids);
  auto       argv   = std::vector<char*>{};
  for (auto& word : words) {
    argv.push_back(word.data());
  }
  argv.push_back(nullptr);
  auto const leader = ::fork();
  REQUIRE(leader >= 0);
  if (leader == 0) {
    ::setsid();
    ::execv(argv[0], argv.data());
    ::_exit(126);
  }
  mine.add(leader);
  auto       watch = calls::tracker{leader};
  auto const ids   = written(pids, 4);
  REQUIRE(ids.size() == 4);
  for (auto const pid : ids) {
    mine.add(pid);
  }
  auto marks = calls::probe{.started_ = before, .ended_ = clock_type::now() + 1h, .tracked_ = watch.stop()};
  // The parents end now, and the leader is reaped before the host selects, as it is when a call ends.
  std::ofstream{gate};
  REQUIRE(::waitpid(leader, nullptr, 0) == leader);
  auto selected = calls::selected(marks);
  // The middle processes of the double forks are the leader's descendants too, and may still be there: they are the call's, and
  // the test did not record them, so it signals none of them.
  // The plain child is found as the leader's descendant, and so are the ones that went on through a session of their own.
  for (auto const pid : ids) {
    CAPTURE(pid);
    auto const at = std::ranges::find_if(selected, [&](calls::member const& entry) { return entry.pid_ == pid; });
    REQUIRE(at != selected.end());
    CHECK(at->by_ == calls::found_by::descendant);
  }
  CHECK(calls::end(marks, [&](int pid) { return mine.ours(pid) && ::kill(pid, SIGKILL) == 0; }).size() <= 4);
}

TEST_CASE("a tracked pid whose unique id changed is not selected", "[host][call_processes]") {
  auto       mine   = started{};
  auto const before = clock_type::now();
  auto const other  = mine.spawn({.session_ = true});
  auto const unique = calls::unique_id(other);
  REQUIRE(unique);
  auto marks = calls::probe{.started_ = before, .ended_ = clock_type::now() + 1h, .tracked_ = {{other, *unique}}};
  CHECK(calls::members(marks) == std::vector<int>{other});
  marks.tracked_.front().unique_ += 1;
  CHECK(calls::members(marks).empty());
  CHECK(alive(other));
}

// What ending a call's processes tells about each process it found: when it began and how it ended. One the host signalled is
// signalled, one that was still there after the last round is left, and one that ended between its selection and its signal,
// and so was never signalled, is gone before the signal.
TEST_CASE("ending names each found process with its start time and how it ended", "[host][call_processes]") {
  auto       mine   = started{};
  auto const before = clock_type::now();
  auto const family = mine.family();
  auto       starts = std::map<int, std::int64_t>{};
  for (auto const pid : family) {
    starts[pid] = *began(pid);
  }
  auto const what  = calls::probe{.group_ = family[0], .started_ = before, .ended_ = clock_type::now() + 1h};
  auto       taken = false;
  auto const ended = calls::end_counted(
      what,
      [&](int pid) {
        REQUIRE(mine.ours(pid));
        if (pid == family[0]) {
          return mine.kill_ours(pid);
        }
        CHECK(pid == family[1]); // the third was gone before any signal
        return false;
      },
      [&] {
        // The third process ends after the round selected it and before the first signal.
        if (!taken) {
          taken = true;
          REQUIRE(mine.kill_ours(family[2]));
          wait_ended(family[2]);
        }
      });
  REQUIRE(ended.found_.size() == 3);
  REQUIRE(ended.start_us_.size() == 3);
  REQUIRE(ended.end_.size() == 3);
  auto const outcome = [&](pid_t pid) {
    auto const at = std::ranges::find(ended.found_, pid);
    REQUIRE(at != ended.found_.end());
    auto const index = static_cast<std::size_t>(at - ended.found_.begin());
    CHECK(ended.start_us_[index] == starts[pid]);
    return ended.end_[index];
  };
  CHECK(outcome(family[0]) == calls::process_end::signalled);
  CHECK(outcome(family[1]) == calls::process_end::left);
  CHECK(outcome(family[2]) == calls::process_end::gone_before_signal);
  CHECK(ended.left_ == std::vector<int>{family[1]});
  CHECK(calls::name(calls::process_end::signalled) == "signalled");
  CHECK(calls::name(calls::process_end::gone_before_signal) == "gone_before_signal");
  CHECK(calls::name(calls::process_end::left) == "left");
  for (auto const pid : family) {
    wait_gone(pid);
  }
}

// A process the host saw during the call, and finds gone when it sweeps, is told apart from one that never was: it is listed
// with how it was seen and when it began, and it is never asked to end.
TEST_CASE("a tracked process that exits before the sweep is gone and never signalled", "[host][call_processes]") {
  auto       mine   = started{};
  auto const before = clock_type::now();
  auto const quick  = mine.spawn({.session_ = true});
  auto const alive1 = mine.spawn({.session_ = true});
  auto const reused = mine.spawn({.session_ = true});
  auto const seen   = [&](pid_t pid, std::uint64_t shift = 0) {
    auto const unique = calls::unique_id(pid);
    REQUIRE(unique);
    return calls::identity{pid, *unique + shift, *began(pid)};
  };
  auto const watched = std::vector{seen(quick), seen(alive1), seen(reused, 1)};
  auto const start   = *began(quick);
  REQUIRE(mine.kill_ours(quick));
  ::waitpid(quick, nullptr, 0);
  auto const what = calls::probe{
      .started_ = before, .ended_ = clock_type::now() + 1h, .observed_ = watched, .observation_ = calls::observation::tracked};
  auto const ended = calls::end_counted(what, [&](int pid) {
    FAIL_CHECK("signalled " << pid);
    return false;
  });
  CHECK(ended.found_.empty());
  REQUIRE(ended.gone_.size() == 2);
  auto const gone_of = [&](pid_t pid) {
    return std::ranges::find_if(ended.gone_, [&](calls::sighting const& each) { return each.pid_ == pid; });
  };
  REQUIRE(gone_of(quick) != ended.gone_.end());
  CHECK(gone_of(quick)->start_us_ == start);
  CHECK(gone_of(quick)->by_ == calls::observation::tracked);
  // A process id another process took is gone too: its unique id is not the one that was seen.
  CHECK(gone_of(reused) != ended.gone_.end());
  CHECK(gone_of(alive1) == ended.gone_.end());
  CHECK(calls::gone(what).size() == 2);
  CHECK(alive(alive1));
  CHECK(alive(reused));
  CHECK(calls::name(calls::observation::tracked) == "tracked");
  CHECK(calls::name(calls::observation::polled) == "polled");
  CHECK(calls::name(calls::observation::none) == "none");
}

// A signal that fails is not a signal sent: a process the host failed to signal and that ended by itself was never signalled.
TEST_CASE("a signal that fails is not recorded as sent", "[host][call_processes]") {
  auto       mine   = started{};
  auto const before = clock_type::now();
  auto const held   = mine.spawn({.group_ = true});
  auto const what   = calls::probe{.group_ = held, .started_ = before, .ended_ = clock_type::now() + 1h};
  auto const ended  = calls::end_counted(what, [&](int pid) {
    // The system refuses the signal here, and the process ends by itself a moment later.
    REQUIRE(mine.kill_ours(pid));
    wait_ended(pid);
    return false;
  });
  REQUIRE(ended.found_ == std::vector<int>{held});
  CHECK(ended.end_.front() == calls::process_end::gone_before_signal);
  CHECK(ended.left_.empty());
}

// The tracker reads each descendant's start when it first sees it, so a tracked process that ended is listed with when it began.
TEST_CASE("a tracked process that ended is gone with the start time the tracker read", "[host][call_processes]") {
  auto       mine   = started{};
  auto const before = clock_type::now();
  auto       words  = std::vector<std::string>{"/bin/sh", "-c", "/bin/sleep 0.4 & wait"};
  auto       argv   = std::vector<char*>{};
  for (auto& word : words) {
    argv.push_back(word.data());
  }
  argv.push_back(nullptr);
  auto const leader = ::fork();
  REQUIRE(leader >= 0);
  if (leader == 0) {
    ::setsid();
    ::execv(argv[0], argv.data());
    ::_exit(126);
  }
  mine.add(leader);
  auto watch = calls::tracker{leader};
  std::this_thread::sleep_for(1500ms);
  auto const seen = watch.stop();
  REQUIRE_FALSE(seen.empty());
  for (auto const& each : seen) {
    CHECK(each.start_us_ >= std::chrono::duration_cast<std::chrono::microseconds>(before.time_since_epoch()).count());
  }
  auto const what = calls::probe{.started_     = before,
                                 .ended_       = clock_type::now() + 1h,
                                 .tracked_     = seen,
                                 .observed_    = seen,
                                 .observation_ = calls::observation::tracked};
  auto const gone = calls::gone(what);
  REQUIRE_FALSE(gone.empty());
  for (auto const& each : gone) {
    CHECK(each.start_us_ > 0);
    CHECK(each.by_ == calls::observation::tracked);
  }
}

TEST_CASE("a process the host never observed is in neither list", "[host][call_processes]") {
  auto       mine   = started{};
  auto const before = clock_type::now();
  auto const quick  = mine.spawn({.session_ = true});
  auto const other  = mine.spawn({.session_ = true});
  auto const unique = calls::unique_id(quick);
  REQUIRE(unique);
  auto const watched = std::vector{calls::identity{quick, *unique, *began(quick)}};
  REQUIRE(mine.kill_ours(quick));
  ::waitpid(quick, nullptr, 0);
  auto const what = calls::probe{
      .started_ = before, .ended_ = clock_type::now() + 1h, .observed_ = watched, .observation_ = calls::observation::polled};
  auto const ended = calls::end_counted(what, [&](int pid) {
    FAIL_CHECK("signalled " << pid);
    return false;
  });
  CHECK(ended.found_.empty());
  REQUIRE(ended.gone_.size() == 1);
  CHECK(ended.gone_.front().pid_ == quick);
  CHECK(ended.gone_.front().by_ == calls::observation::polled);
  CHECK(alive(other));
  // Nothing observed, nothing gone, whoever has ended since.
  CHECK(calls::gone({.started_ = before, .ended_ = clock_type::now() + 1h}).empty());
}

// The poll watches the processes the system holds the anchor responsible for, once a second in the host and faster here. It
// records each with the unique id and the start it had, once, and records no other process.
TEST_CASE("the responsibility poll records only processes the anchor is responsible for", "[host][call_processes]") {
  auto const place = scratch{};
  auto       mine  = started{};
  auto const pids  = place.path("pids");
  auto const call  = start_anchored(mine, place, script_of(detaching_program(4, 1000), pids));
  auto const other = mine.spawn({.session_ = true});
  auto       watch = calls::responsibility_poll{place.path("report"), 20ms};
  auto const ids   = written(pids, 4);
  REQUIRE(ids.size() == 4);
  for (auto const pid : ids) {
    mine.add(pid);
  }
  std::this_thread::sleep_for(400ms);
  auto const watched = watch.stop();
  for (auto const pid : ids) {
    CAPTURE(pid);
    auto const at = std::ranges::find_if(watched.seen_, [&](calls::identity const& each) { return each.pid_ == pid; });
    REQUIRE(at != watched.seen_.end());
    CHECK(at->unique_ == calls::unique_id(pid));
    CHECK(at->start_us_ == began(pid));
    CHECK(std::ranges::count_if(watched.seen_, [&](calls::identity const& each) { return each.pid_ == pid; }) == 1);
  }
  for (auto const& each : watched.seen_) {
    CHECK(each.pid_ != other);
    CHECK(each.pid_ != call.probe_.anchor_->pid_);
    CHECK(calls::responsible_for(each.pid_).value_or(call.probe_.anchor_->pid_) == call.probe_.anchor_->pid_);
  }
  CHECK(watched.spent_ >= 0ms);
  // Stopped again, it answers the same and starts nothing.
  CHECK(watch.stop().seen_.size() == watched.seen_.size());
  auto const left = calls::end_counted(call.probe_, [&](int pid) { return mine.kill_ours(pid); });
  CHECK(left.left_.empty());
  CHECK(calls::end_anchor(call.probe_));
}

// What the poll saw is for telling what was gone at the sweep: it names no process, so that a process the anchor holds is found
// only by the marks that found it before.
TEST_CASE("the poll never selects", "[host][call_processes]") {
  auto const place = scratch{};
  auto       mine  = started{};
  auto const pids  = place.path("pids");
  auto const call  = start_anchored(mine, place, script_of(detaching_program(2, 1000), pids));
  auto       watch = calls::responsibility_poll{place.path("report"), 20ms};
  auto const ids   = written(pids, 2);
  REQUIRE(ids.size() == 2);
  for (auto const pid : ids) {
    mine.add(pid);
  }
  std::this_thread::sleep_for(300ms);
  auto const watched = watch.stop();
  REQUIRE_FALSE(watched.seen_.empty());
  // Without the anchor's own mark the polled processes are alive and named by nothing.
  auto const what = calls::probe{.started_     = clock_type::now() - 1h,
                                 .ended_       = clock_type::now() + 1h,
                                 .observed_    = watched.seen_,
                                 .observation_ = calls::observation::polled};
  CHECK(calls::members(what).empty());
  CHECK(calls::selected(what).empty());
  auto const ended = calls::end_counted(what, [&](int pid) {
    FAIL_CHECK("signalled " << pid);
    return false;
  });
  CHECK(ended.found_.empty());
  for (auto const pid : ids) {
    CHECK(alive(pid));
  }
  auto const left = calls::end_counted(call.probe_, [&](int pid) { return mine.kill_ours(pid); });
  CHECK(left.left_.empty());
  CHECK(calls::end_anchor(call.probe_));
}

#else
TEST_CASE("no process of a call is found where no mark names one", "[host][call_processes]") {
  CHECK(centurion::capabilities::call_processes::members({}).empty());
}
#endif
