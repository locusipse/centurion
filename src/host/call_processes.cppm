/// @file
/// @brief Finds the processes of an agent call by a mark Centurion itself set, and ends them.
///
/// A command of a call can start a process that outlives the call: `nohup` keeps it in the call's process group, which the
/// host ends with the call, and `setsid` or a double fork takes it out of the group and out of the call's session. What
/// names a process as the call's is only what Centurion made true of it: it is in the process group or the session the host
/// started the call in, or it holds the call's own temporary directory (a directory made for the call alone, under a name
/// no other process has reason to open) as its working directory or through an open file. A process's sandbox is no mark: a
/// profile that lets a process write what a call's does is one the system's daemons and the owner's applications also run
/// under. A process that left the group and the session and holds nothing of the call is therefore not found. Only macOS
/// lists another process's directory and files this way; elsewhere no process is found.
export module centurion.host.call_processes;

import std;

namespace centurion::host::call_processes {

/// What Centurion set on a call's processes.
export struct probe {
  int                   group_{0}; ///< The call's process group and session, which its leader's id names; 0 for none.
  std::filesystem::path tmpdir_{};   ///< The call's own temporary directory, an existing absolute path made for it alone.
  std::chrono::system_clock::time_point started_{}; ///< The moment before the call's leader was started.
  std::chrono::system_clock::time_point ended_{};   ///< The moment up to which a process counts as the call's.
};

/// The processes, other than this one, that are in the call's process group or session, or that have the call's temporary
/// directory as their working directory or hold a file in it open. The host's own group and session never count.
/// @param what The call's marks.
/// @return Their ids.
export [[nodiscard]] auto members(probe const& what) -> std::vector<int>;

/// Signals each process of @p what's call with SIGKILL and looks again, up to five times. Only the processes `members`
/// names are signalled.
/// @param what The call's marks.
/// @param send Sends the signal to a process; a test passes one that checks the process is its own first. Absent, it is
///             `kill(pid, SIGKILL)`.
/// @return The processes that are still there.
export [[nodiscard]] auto end(probe const& what, std::function<bool(int)> const& send = {}) -> std::vector<int>;

} // namespace centurion::host::call_processes
