/// @file
/// @brief Finds the processes of an agent call by the profile they still run under, and ends them.
///
/// A command of a call can start a process that outlives the call: `nohup` keeps it in the call's process group, which the
/// host ends with the call, and `setsid` or a double fork takes it out of the group and out of the call's session. Such a
/// process keeps the profile it was started under, which it cannot remove, and the profile is what names it: it lets the
/// process write the call's own temporary directory, which no other call's profile does, and it denies the evidence
/// directory, which an ordinary process of the owner may write. The test asks the kernel what each process's profile
/// allows (`sandbox_check`), so a process that changes its directory, closes its files or renames itself is found all the
/// same. Only macOS has such profiles; elsewhere no process is found.
export module centurion.host.call_processes;

import std;

namespace centurion::host::call_processes {

/// What tells a call's processes from every other process.
export struct probe {
  std::filesystem::path inside_; ///< An existing path of the call's own that its profile lets it write and no other profile does.
  std::filesystem::path outside_; ///< An existing path that every call's profile denies and an ordinary process may write.
};

/// The processes, other than this one, whose profile allows writing @p what's inside path and denies writing its outside
/// path.
/// @param what The call's two paths.
/// @return Their ids.
export [[nodiscard]] auto members(probe const& what) -> std::vector<int>;

/// Signals each process of @p what's call with SIGKILL and looks again, up to five times.
/// @param what The call's two paths.
/// @param send Sends the signal to a process; a test passes one that sends nothing. Absent, it is `kill(pid, SIGKILL)`.
/// @return The processes that are still there.
export [[nodiscard]] auto end(probe const& what, std::function<bool(int)> const& send = {}) -> std::vector<int>;

} // namespace centurion::host::call_processes
