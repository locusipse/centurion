/// @file
/// @brief Finds the processes of an agent call by the process group and session Centurion started it in, and ends them.
///
/// A command of a call can start a process that outlives the call: `nohup` keeps it in the call's process group, and
/// `setsid` or a double fork takes it out of the group and out of the call's session. What names a process as the call's is
/// only what Centurion made true of it: it belongs to the owner, it is in the process group or the session the host started
/// the call in, and it started after the call did and before the host saw the call's leader end. The start window is what
/// keeps an unrelated process out: a group or session id is the number of its leader's process, and once every member has
/// gone the number may name a process that has nothing to do with the call, but such a process started after the call
/// ended. A process's sandbox, its working directory and the files it holds open are no mark: a profile that lets a process
/// write what a call's does is one the system's daemons and the owner's applications also run under, and a call can move or
/// link files so that another process appears to hold them. A process that left the group and the session is not found; the
/// call's own sandbox still binds it. Only macOS lists another process's group, session and start time this way; elsewhere
/// no process is found.
export module centurion.capabilities.call_processes;

import std;

namespace centurion::capabilities::call_processes {

/// What Centurion knows of a call's processes.
export struct probe {
  int group_{0}; ///< The call's process group and session, which its leader's id names; 0 for none.
  /// The moment before the call's leader was started. A process that began earlier is not the call's. The clock's own
  /// default value means none, and nothing is found.
  std::chrono::system_clock::time_point started_{};
  /// The moment, after the leader's end was seen, up to which a process counts. A process that began later is never the
  /// call's, whatever its group or session.
  std::chrono::system_clock::time_point ended_{};
};

/// The processes of the owner, other than this one, that are in the call's process group or session and began between
/// `started_` and `ended_`. The host's own group and session never count.
/// @param what The call's marks.
/// @return Their ids.
export [[nodiscard]] auto members(probe const& what) -> std::vector<int>;

/// What ending a call's processes found and left.
export struct ending {
  std::vector<int> found_; ///< Every process a round selected, once each, in the order they were first seen.
  std::vector<int> left_;  ///< Those still there after the last round.
};

/// Signals each process of @p what's call with SIGKILL and looks again, up to five times. Only the processes `members`
/// names are signalled, and each is looked at again right before its signal: one that has ended, left the call's group and
/// session, or began outside the window since is not signalled.
/// @param what The call's marks.
/// @param send Sends the signal to a process; a test passes one that checks the process is its own first. Absent, it is
///             `kill(pid, SIGKILL)`.
/// @param after_selection Called after a round selected its processes and before the first is signalled; a test passes
///                        one that changes them. Absent, nothing is called.
/// @return The processes that are still there.
export [[nodiscard]] auto end(probe const& what, std::function<bool(int)> const& send = {},
                              std::function<void()> const& after_selection = {}) -> std::vector<int>;

/// Ends the call's processes as `end` does, and also says which it found.
/// @param what The call's marks.
/// @param send As for `end`.
/// @param after_selection As for `end`.
/// @return The processes found and the processes still there.
export [[nodiscard]] auto end_counted(probe const& what, std::function<bool(int)> const& send = {},
                                      std::function<void()> const& after_selection = {}) -> ending;

/// The `send` of `end` for a test that runs a real call: it signals a process (with SIGKILL) only when the test recorded it,
/// and when it began at or after @p since. Any other process is not signalled, and @p refused is told its id, so the test
/// fails instead of ending a process it did not start.
/// @param recorded A file of the process ids the test's fakes wrote down, whitespace-separated; read at each signal. A file
///                 that is not there records nothing.
/// @param since The moment the test began.
/// @param refused Told the id of each process that was selected and is not the test's.
/// @return The hook, for `agent_run::options::end_process_`.
export [[nodiscard]] auto signal_only_recorded(std::filesystem::path recorded, std::chrono::system_clock::time_point since,
                                               std::function<void(int)> refused) -> std::function<bool(int)>;

} // namespace centurion::capabilities::call_processes
