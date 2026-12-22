/// @file
/// @brief Reads a process's unique id and its responsible process from the system.
module;

#if defined(__APPLE__)
#include <dlfcn.h>
#include <libproc.h>
#include <sys/proc_info.h>
#include <sys/types.h>
#include <unistd.h>
#endif

module centurion.process_identity;

import std;

namespace centurion::process_identity {
namespace {

#if defined(__APPLE__)
/// The flavor of `proc_pidinfo` that gives a process's unique id, which the public header does not name.
constexpr auto unique_flavor = 17;

/// What that flavor fills: a UUID, the process's unique id and its parent's, and three reserved words, 56 bytes.
struct unique_info {
  std::array<std::uint8_t, 16> uuid_;
  std::uint64_t                unique_;
  std::uint64_t                parent_unique_;
  std::array<std::uint64_t, 3> reserved_;
};
static_assert(sizeof(unique_info) == 56);

using responsible_function = pid_t (*)(pid_t);

/// The system's `responsibility_get_pid_responsible_for_pid`, which no header declares; none when this system lacks it.
auto responsible_symbol() -> responsible_function {
  static auto const found =
      reinterpret_cast<responsible_function>(::dlsym(RTLD_DEFAULT, "responsibility_get_pid_responsible_for_pid"));
  return found;
}

auto disclaim_symbol_present() -> bool {
  static auto const found = ::dlsym(RTLD_DEFAULT, "responsibility_spawnattrs_setdisclaim") != nullptr;
  return found;
}
#endif

} // namespace

auto unique_id(int pid) -> std::optional<std::uint64_t> {
#if defined(__APPLE__)
  auto info = unique_info{};
  if (pid > 1 && ::proc_pidinfo(pid, unique_flavor, 0, &info, sizeof info) == static_cast<int>(sizeof info) &&
      info.unique_ != 0) {
    return info.unique_;
  }
#else
  static_cast<void>(pid);
#endif
  return std::nullopt;
}

auto responsible_for(int pid) -> std::optional<int> {
#if defined(__APPLE__)
  if (auto const symbol = responsible_symbol(); symbol != nullptr && pid > 1) {
    auto const result = symbol(static_cast<pid_t>(pid));
    if (result > 0) {
      return static_cast<int>(result);
    }
  }
#else
  static_cast<void>(pid);
#endif
  return std::nullopt;
}

auto read(int pid) -> std::optional<reading> {
#if defined(__APPLE__)
  constexpr auto zombie = 5U;
  auto           info   = proc_bsdinfo{};
  if (pid <= 1 || ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) != static_cast<int>(sizeof info) ||
      info.pbi_status == zombie) {
    return std::nullopt;
  }
  auto const unique  = unique_id(pid);
  auto const session = ::getsid(static_cast<pid_t>(pid));
  if (!unique || session < 0) {
    return std::nullopt;
  }
  return reading{.unique_      = *unique,
                 .start_us_    = static_cast<std::int64_t>(info.pbi_start_tvsec) * 1'000'000 +
                                 static_cast<std::int64_t>(info.pbi_start_tvusec),
                 .group_       = static_cast<int>(info.pbi_pgid),
                 .session_     = static_cast<int>(session),
                 .responsible_ = responsible_for(pid)};
#else
  static_cast<void>(pid);
  return std::nullopt;
#endif
}

auto responsibility_available() -> bool {
#if defined(__APPLE__)
  return responsible_symbol() != nullptr && disclaim_symbol_present();
#else
  return false;
#endif
}

} // namespace centurion::process_identity
