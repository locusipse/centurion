/// @file
/// @brief Finds the processes of an agent call by its process group, session and start window, and ends them.
module;

#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <sys/proc_info.h>
#endif

module centurion.capabilities.call_processes;

import std;

namespace centurion::capabilities::call_processes {
namespace {

#if defined(__APPLE__)
/// `proc_bsdinfo`'s status of a process that has ended and awaits its parent.
constexpr auto zombie = 5U;

/// The microseconds since the epoch of @p moment.
auto micros(std::chrono::system_clock::time_point moment) -> std::int64_t {
  return std::chrono::duration_cast<std::chrono::microseconds>(moment.time_since_epoch()).count();
}
#endif

} // namespace

#if defined(__APPLE__)
namespace {

/// The marks of a call as numbers: its group, and the start window in microseconds since the epoch.
struct window {
  pid_t        group_;
  std::int64_t from_;
  std::int64_t to_;
};

/// The call's marks, or nothing when they name no call: a group or a session that is this process's own, or that is no real
/// one, is no mark of a call, and a call with no start, or one that ended before it began, has no window.
auto window_of(probe const& what) -> std::optional<window> {
  auto const group =
      what.group_ > 1 && what.group_ != ::getpgrp() && what.group_ != ::getsid(0) ? static_cast<pid_t>(what.group_) : 0;
  auto const from = micros(what.started_);
  auto const to   = micros(what.ended_);
  if (group == 0 || what.started_ == std::chrono::system_clock::time_point{} || to < from) {
    return std::nullopt;
  }
  return window{group, from, to};
}

/// Whether @p pid is, as the system shows it now, a process of the owner other than this one that is in the call's group or
/// session and began inside the window. Read afresh each time: a process id may be taken by another process once the
/// first has ended.
auto in_call(window const& call, pid_t pid) -> bool {
  auto info = proc_bsdinfo{};
  if (pid <= 1 || pid == ::getpid() ||
      ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) != static_cast<int>(sizeof info) ||
      info.pbi_uid != ::getuid() || info.pbi_status == zombie) {
    return false;
  }
  auto const began =
      static_cast<std::int64_t>(info.pbi_start_tvsec) * 1'000'000 + static_cast<std::int64_t>(info.pbi_start_tvusec);
  return began >= call.from_ && began <= call.to_ &&
         (static_cast<pid_t>(info.pbi_pgid) == call.group_ || ::getsid(pid) == call.group_);
}

} // namespace
#endif

auto members(probe const& what) -> std::vector<int> {
  auto out = std::vector<int>{};
#if defined(__APPLE__)
  auto const call = window_of(what);
  if (!call) {
    return out;
  }
  auto count = ::proc_listallpids(nullptr, 0);
  if (count <= 0) {
    return out;
  }
  auto pids = std::vector<pid_t>(static_cast<std::size_t>(count) + 64);
  count     = ::proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
  if (count <= 0) {
    return out;
  }
  pids.resize(static_cast<std::size_t>(count));
  for (auto const pid : pids) {
    if (in_call(*call, pid)) {
      out.push_back(pid);
    }
  }
#else
  static_cast<void>(what);
#endif
  return out;
}

auto end(probe const& what, std::function<bool(int)> const& send, std::function<void()> const& after_selection)
    -> std::vector<int> {
  return end_counted(what, send, after_selection).left_;
}

auto end_counted(probe const& what, std::function<bool(int)> const& send, std::function<void()> const& after_selection)
    -> ending {
  auto const signal = send ? send : [](int pid) { return ::kill(pid, SIGKILL) == 0; };
  auto       seen   = std::vector<int>{};
#if defined(__APPLE__)
  auto const call = window_of(what);
#endif
  for (auto round = 1; round <= 5; ++round) {
    auto const found = members(what);
    if (found.empty()) {
      return {.found_ = std::move(seen), .left_ = {}};
    }
    for (auto const pid : found) {
      if (!std::ranges::contains(seen, pid)) {
        seen.push_back(pid);
      }
    }
    if (after_selection) {
      after_selection();
    }
    for (auto const pid : found) {
#if defined(__APPLE__)
      // The list was read a moment ago: the process may have ended and its id been taken by one that is not the call's.
      if (!call || !in_call(*call, pid)) {
        continue;
      }
#endif
      static_cast<void>(signal(pid));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{20 * round});
  }
  auto left = members(what);
  return {.found_ = std::move(seen), .left_ = std::move(left)};
}

auto signal_only_recorded(std::filesystem::path recorded, std::chrono::system_clock::time_point since,
                          std::function<void(int)> refused) -> std::function<bool(int)> {
  return [recorded = std::move(recorded), since, refused = std::move(refused)](int pid) {
    auto in    = std::ifstream{recorded};
    auto known = std::vector<int>{};
    for (auto id = 0; in >> id;) {
      known.push_back(id);
    }
    // A process id of 0 or 1 or below is no process of a test: `kill` reads 0 as the caller's own group.
    auto ok = pid > 1 && std::ranges::contains(known, pid);
#if defined(__APPLE__)
    if (ok) {
      auto info = proc_bsdinfo{};
      ok = ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) == static_cast<int>(sizeof info) &&
           micros(since) <=
               static_cast<std::int64_t>(info.pbi_start_tvsec) * 1'000'000 + static_cast<std::int64_t>(info.pbi_start_tvusec);
    }
#else
    static_cast<void>(since);
#endif
    if (!ok) {
      if (refused) {
        refused(pid);
      }
      return false;
    }
    return ::kill(pid, SIGKILL) == 0;
  };
}

} // namespace centurion::capabilities::call_processes
