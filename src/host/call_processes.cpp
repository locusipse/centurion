/// @file
/// @brief Finds the processes of an agent call by a mark Centurion itself set, and ends them.
module;

#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <sys/proc_info.h>
#endif

module centurion.host.call_processes;

import std;

namespace centurion::host::call_processes {
namespace {

#if defined(__APPLE__)
/// `proc_bsdinfo`'s status of a process that has ended and awaits its parent.
constexpr auto zombie = 5U;

/// Whether @p path is @p dir or inside it, by whole path components.
auto within(std::string_view path, std::string const& dir) -> bool {
  return path == dir || (path.size() > dir.size() && path.starts_with(dir) && path[dir.size()] == '/');
}

auto real(std::filesystem::path const& path) -> std::filesystem::path {
  auto error = std::error_code{};
  auto out   = std::filesystem::canonical(path, error);
  return error ? path : out;
}

/// Whether @p pid has @p dir (a real path) as its working directory or holds a file inside it open.
auto holds(pid_t pid, std::string const& dir) -> bool {
  auto here = proc_vnodepathinfo{};
  if (::proc_pidinfo(pid, PROC_PIDVNODEPATHINFO, 0, &here, sizeof here) == static_cast<int>(sizeof here) &&
      within(here.pvi_cdir.vip_path, dir)) {
    return true;
  }
  auto const size = ::proc_pidinfo(pid, PROC_PIDLISTFDS, 0, nullptr, 0);
  if (size <= 0) {
    return false;
  }
  auto       files = std::vector<proc_fdinfo>(static_cast<std::size_t>(size) / sizeof(proc_fdinfo) + 8);
  auto const got   = ::proc_pidinfo(pid, PROC_PIDLISTFDS, 0, files.data(), static_cast<int>(files.size() * sizeof(proc_fdinfo)));
  if (got <= 0) {
    return false;
  }
  files.resize(static_cast<std::size_t>(got) / sizeof(proc_fdinfo));
  for (auto const& file : files) {
    if (file.proc_fdtype != PROX_FDTYPE_VNODE) {
      continue;
    }
    auto info = vnode_fdinfowithpath{};
    if (::proc_pidfdinfo(pid, file.proc_fd, PROC_PIDFDVNODEPATHINFO, &info, sizeof info) == static_cast<int>(sizeof info) &&
        within(info.pvip.vip_path, dir)) {
      return true;
    }
  }
  return false;
}
#endif

} // namespace

auto members(probe const& what) -> std::vector<int> {
  auto out = std::vector<int>{};
#if defined(__APPLE__)
  auto const self = ::getpid();
  // A group or a session that is this process's own, or that is no real one, is no mark of a call.
  auto const group =
      what.group_ > 1 && what.group_ != ::getpgrp() && what.group_ != ::getsid(0) ? static_cast<pid_t>(what.group_) : 0;
  auto const dir = what.tmpdir_.is_absolute() ? real(what.tmpdir_).string() : std::string{};
  if (group == 0 && dir.empty()) {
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
    auto info = proc_bsdinfo{};
    if (pid <= 1 || pid == self ||
        ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) != static_cast<int>(sizeof info) ||
        info.pbi_uid != ::getuid() || info.pbi_status == zombie) {
      continue;
    }
    if ((group != 0 && (static_cast<pid_t>(info.pbi_pgid) == group || ::getsid(pid) == group)) ||
        (!dir.empty() && holds(pid, dir))) {
      out.push_back(pid);
    }
  }
#else
  static_cast<void>(what);
#endif
  return out;
}

auto end(probe const& what, std::function<bool(int)> const& send) -> std::vector<int> {
  auto const signal = send ? send : [](int pid) { return ::kill(pid, SIGKILL) == 0; };
  for (auto round = 1; round <= 5; ++round) {
    auto const found = members(what);
    if (found.empty()) {
      return {};
    }
    for (auto const pid : found) {
      static_cast<void>(signal(pid));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{20 * round});
  }
  return members(what);
}

} // namespace centurion::host::call_processes
