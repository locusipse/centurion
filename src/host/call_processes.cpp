/// @file
/// @brief Finds the processes of an agent call by the profile they still run under, and ends them.
module;

#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
extern "C" int sandbox_check(pid_t pid, char const* operation, int type, ...);
#endif

module centurion.host.call_processes;

import std;

namespace centurion::host::call_processes {
namespace {

#if defined(__APPLE__)
/// `sandbox_check`'s filter for a path, and its flag that the check is not reported to the system log.
constexpr auto filter_path = 1;
constexpr auto no_report   = 0x40000000;

/// Whether @p pid's profile allows writing @p path: 0 is allowed, 1 denied, anything else (a process that is gone, or one
/// that cannot be asked) is neither.
auto write_check(pid_t pid, std::filesystem::path const& path) -> int {
  return sandbox_check(pid, "file-write-create", filter_path | no_report, path.c_str());
}

auto real(std::filesystem::path const& path) -> std::filesystem::path {
  auto error = std::error_code{};
  auto out   = std::filesystem::canonical(path, error);
  return error ? path : out;
}
#endif

} // namespace

auto members(probe const& what) -> std::vector<int> {
  auto out = std::vector<int>{};
#if defined(__APPLE__)
  auto const inside  = real(what.inside_);
  auto const outside = real(what.outside_);
  auto       count   = ::proc_listallpids(nullptr, 0);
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
    if (pid > 0 && pid != ::getpid() && write_check(pid, inside) == 0 && write_check(pid, outside) == 1) {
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
