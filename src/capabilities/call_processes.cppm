/// @file
/// @brief Finds the processes of an agent call by what Centurion made true of them, and ends them.
///
/// A command of a call can start a process that outlives the call: `nohup` keeps it in the call's process group, and
/// `setsid` or a double fork takes it out of the group and out of the call's session. What names a process as the call's is
/// only what Centurion made true of it. It belongs to the owner and it started after the call did and before the host saw the
/// call's leader end, and one of these holds:
///
/// - it is in the process group or the session the host started the call in;
/// - the call's anchor is the process the system holds responsible for it. The anchor is Centurion's own program, started with
///   the responsibility disclaimed, and every process that starts under it, in whatever session and through however many
///   forks, is attributed to it for as long as the anchor lives, so the host keeps it alive until it has looked;
/// - the host saw it start as a descendant of the call's leader, and its unique id is the one it saw. This is the second
///   mark, for a call that was started without an anchor.
///
/// The start window is what keeps an unrelated process out of the first: a group or session id is the number of its leader's
/// process, and once every member has gone the number may name a process that has nothing to do with the call, but such a
/// process started after the call ended. A process's sandbox, its working directory, its environment and the files it holds
/// open are no mark: a profile that lets a process write what a call's does is one the system's daemons and the owner's
/// applications also run under, a call can move or link files so that another process appears to hold them, and a command
/// can clear or set its environment as it likes. A process that disclaims the responsibility itself, or that a service of the
/// system starts for the call (`launchctl submit`, `open`), is not found; the call's own sandbox still binds it. Only macOS
/// lists another process's group, session, start time and responsible process this way; elsewhere no process is found.
export module centurion.capabilities.call_processes;

import std;
import centurion.process_identity;

namespace centurion::capabilities::call_processes {

/// A process as the host saw it: its id and the unique id the system gave it when it started. A process id may be taken by
/// another process once the first has ended; the unique id never is.
export struct identity {
  int           pid_{0};      ///< The process id.
  std::uint64_t unique_{0};   ///< The system's unique id of the process.
  std::int64_t  start_us_{0}; ///< When it began, in microseconds since the epoch, when the host read it; 0 when it did not.

  /// Compares the process id and the unique id: the start is read from the process and never tells two apart.
  /// @param other The identity to compare with.
  /// @return Whether both ids are equal.
  auto operator==(identity const& other) const -> bool {
    return pid_ == other.pid_ && unique_ == other.unique_;
  }
};

/// How the host named a process as the call's, the first that held in this order.
export enum class found_by {
  group,       ///< It is in the call's process group.
  session,     ///< It is in the call's session.
  responsible, ///< The call's anchor is the process responsible for it.
  descendant,  ///< The host saw it start under the call's leader.
};

/// A process a round selected and how it was named.
export struct member {
  int          pid_{0};              ///< The process id.
  found_by     by_{found_by::group}; ///< The mark that named it.
  std::int64_t start_us_{0};         ///< When it began, in microseconds since the epoch.
};

/// How a call's processes are named beyond its group and session.
export enum class mark {
  responsibility, ///< Through the call's anchor.
  descendant,     ///< Through the descendants the host saw start.
  none,           ///< Only through the group and the session.
};

/// What became of the call's anchor.
export enum class anchor_state {
  not_used, ///< The call had none.
  kept,     ///< It was alive and the right process until the processes were ended, and the host ended it after them.
  lost,     ///< It ended before the processes were looked for.
  unread,   ///< Its report could not be read or named a process that is not the anchor.
  failed,   ///< It could not be started, or it could not be ended.
};

/// How a process of a call ended when the host ended the call's processes.
export enum class process_end {
  signalled,          ///< The host signalled it.
  gone_before_signal, ///< It ended after it was selected and before its signal: it was never signalled.
  left,               ///< It was still there after the last round.
};

/// How the host watched a call's processes while the call ran.
export enum class observation {
  tracked, ///< It saw the leader's descendants start.
  polled,  ///< It listed, once a second, the processes the anchor is responsible for.
  none,    ///< It watched nothing.
};

/// The word the log and the metrics use for how a process was named.
/// @param value The value to name.
/// @return Its word.
export [[nodiscard]] auto name(found_by value) -> std::string_view;
/// The word the log and the metrics use for how a process of a call ended.
/// @param value The value to name.
/// @return Its word.
export [[nodiscard]] auto name(process_end value) -> std::string_view;
/// The word the log and the metrics use for how a call's processes were watched.
/// @param value The value to name.
/// @return Its word.
export [[nodiscard]] auto name(observation value) -> std::string_view;
/// The word the log and the metrics use for the mark a call used.
/// @param value The value to name.
/// @return Its word.
export [[nodiscard]] auto name(mark value) -> std::string_view;
/// The word the log and the metrics use for what became of a call's anchor.
/// @param value The value to name.
/// @return Its word.
export [[nodiscard]] auto name(anchor_state value) -> std::string_view;

/// A process the host saw during the call and found gone when it looked at the end.
export struct sighting {
  int          pid_{0};                ///< The process id it had.
  std::int64_t start_us_{0};           ///< When it began, in microseconds since the epoch.
  observation  by_{observation::none}; ///< How the host saw it.
};

/// What Centurion knows of a call's processes.
export struct probe {
  int group_{0}; ///< The call's process group and session, which its leader's id names; 0 for none.
  /// The moment before the call's leader was started. A process that began earlier is not the call's. The clock's own
  /// default value means none, and nothing is found.
  std::chrono::system_clock::time_point started_{};
  /// The moment, after the leader's end was seen, up to which a process counts. A process that began later is never the
  /// call's by its group, its session or because it was tracked: those ids may be another process's by then. One the anchor
  /// holds responsible is the call's whenever it began, as long as the anchor is valid.
  std::chrono::system_clock::time_point ended_{};
  /// The call's anchor as its report named it; none when the call has none or it could not be read. It names processes only
  /// while it is valid: alive, the program the host started, its own responsible process, the owner's, and begun in the window.
  std::optional<identity> anchor_{};
  /// The program the host started as the anchor. The anchor is valid only if it runs this program.
  std::filesystem::path program_{};
  /// The processes the host saw start under the call's leader.
  std::vector<identity> tracked_{};
  /// The processes the host saw during the call, by `observation_`. They name no process as the call's: `gone` reads them, and
  /// no round of `end` selects or signals one for being in this list.
  std::vector<identity> observed_{};
  observation           observation_{observation::none}; ///< How `observed_` was gathered.
};

/// The processes of the owner, other than this one, that began between `started_` and `ended_` and are in the call's process
/// group or session, or are the anchor's responsibility, or were tracked. The host's own group and session never count, and
/// neither does the anchor.
/// @param what The call's marks.
/// @return Their ids.
export [[nodiscard]] auto members(probe const& what) -> std::vector<int>;

/// The processes `members` names, each with the mark that named it.
/// @param what The call's marks.
/// @return Each selected process and how it was found.
export [[nodiscard]] auto selected(probe const& what) -> std::vector<member>;

/// What ending a call's processes found and left.
export struct ending {
  std::vector<sighting>     gone_;     ///< The observed processes that were gone before the first round, apart from those found.
  std::vector<int>          found_;    ///< Every process a round selected, once each, in the order they were first seen.
  std::vector<found_by>     found_by_; ///< How each of `found_` was first named, in the same order.
  std::vector<std::int64_t> start_us_; ///< When each of `found_` began, in microseconds since the epoch, in the same order.
  std::vector<process_end>  end_;      ///< How each of `found_` ended, in the same order.
  std::vector<int>          left_;     ///< Those still there after the last round.
};

/// Signals each process of @p what's call with SIGKILL and looks again, up to five times. Only the processes `members`
/// names are signalled, and each is looked at again right before its signal: one that has ended, left the call's marks, or began
/// outside the window since is not signalled.
/// @param what The call's marks.
/// @param send Sends the signal to a process; a test passes one that checks the process is its own first. Absent, it is
///             `kill(pid, SIGKILL)`.
/// @param after_selection Called after a round selected its processes and before the first is signalled; a test passes
///                        one that changes them. Absent, nothing is called.
/// @return The processes that are still there.
export [[nodiscard]] auto end(probe const& what, std::function<bool(int)> const& send = {},
                              std::function<void()> const& after_selection = {}) -> std::vector<int>;

/// The processes the host observed during the call, that are no longer there: absent, ended and awaiting their parent, or
/// holding another unique id now (their process id was taken). It only reads: no process is selected or signalled.
/// @param what The call's marks.
/// @return Each observed process that is gone, in the order they were observed.
export [[nodiscard]] auto gone(probe const& what) -> std::vector<sighting>;

/// Ends the call's processes as `end` does, and also says which it found and how.
/// @param what The call's marks.
/// @param send As for `end`.
/// @param after_selection As for `end`.
/// @return The processes found and the processes still there.
export [[nodiscard]] auto end_counted(probe const& what, std::function<bool(int)> const& send = {},
                                      std::function<void()> const& after_selection = {}) -> ending;

export using process_identity::responsibility_available;
export using process_identity::responsible_for;
export using process_identity::unique_id;

/// Whether the call's anchor is valid now: still there, not ended, the owner's, begun in the window, running the program the
/// host started, with the unique id its report gave, and responsible for itself.
/// @param what The call's marks.
/// @return Whether it is.
export [[nodiscard]] auto anchor_valid(probe const& what) -> bool;

/// Ends the call's anchor with SIGKILL once its processes are ended, after checking that it is valid, and waits up to two
/// seconds for it to be gone.
/// @param what The call's marks.
/// @return Whether the anchor is gone: it was not valid, or it ended.
export [[nodiscard]] auto end_anchor(probe const& what) -> bool;

/// What the anchor program wrote about itself.
export struct anchor_report {
  std::optional<identity>    anchor_{};      ///< The anchor's id and unique id.
  std::optional<int>         vendor_exit_{}; ///< The wait status of the vendor program, as the system gave it.
  bool                       lost_{false};   ///< The anchor ended before the vendor program did.
  std::optional<std::string> failed_{};      ///< The step that failed before the vendor program ran, with its error number.
};

/// Reads the report the anchor program wrote.
/// @param path The report file.
/// @return What it says; none when the file cannot be read, is not a regular file of the owner or is not understood.
export [[nodiscard]] auto read_report(std::filesystem::path const& path) -> std::optional<anchor_report>;

/// Watches the descendants of a process as they start, so that they can be named later. It is the second mark, for a call
/// that was started without an anchor. A process that forks and ends faster than the host can look is missed.
export class tracker {
public:
  /// Starts watching @p leader's descendants.
  /// @param leader The process id of the call's leader.
  explicit tracker(int leader);
  tracker(tracker const&)                    = delete;
  auto operator=(tracker const&) -> tracker& = delete;
  /// Moves the watch.
  tracker(tracker&&) noexcept;
  /// Moves the watch, stopping this one's.
  /// @return This tracker.
  auto operator=(tracker&&) noexcept -> tracker&;
  /// Stops watching.
  ~tracker();

  /// Stops watching.
  /// @return Every descendant seen, each with the unique id it had.
  [[nodiscard]] auto stop() -> std::vector<identity>;

private:
  struct state;
  std::unique_ptr<state> _state;
};

/// Lists, at an interval, the processes the system holds the call's anchor responsible for, so that one that has ended by the
/// time the call's processes are looked for can still be told apart from one that never started. It is for observation only:
/// what it lists names no process as the call's and is never signalled. It waits for the anchor's report to name the anchor,
/// and starts listing once the anchor is its own responsible process. Only macOS lists a process's responsible process; elsewhere
/// it lists nothing.
export class responsibility_poll {
public:
  /// What the poll watched.
  struct watched {
    std::vector<identity>     seen_{};  ///< Each process the anchor was responsible for, once, at most 4096.
    std::chrono::milliseconds spent_{}; ///< The time the poll spent listing, in all.
  };

  /// Starts listing as soon as the report names the anchor.
  /// @param report The file the anchor writes its identity in.
  /// @param interval How long to wait between two listings.
  explicit responsibility_poll(std::filesystem::path report, std::chrono::milliseconds interval = std::chrono::seconds{1});
  responsibility_poll(responsibility_poll const&)                    = delete;
  auto operator=(responsibility_poll const&) -> responsibility_poll& = delete;
  /// Moves the poll.
  responsibility_poll(responsibility_poll&&) noexcept;
  /// Moves the poll, stopping this one's.
  /// @return This poll.
  auto operator=(responsibility_poll&&) noexcept -> responsibility_poll&;
  /// Stops listing.
  ~responsibility_poll();

  /// Stops listing, after one last listing. A second call answers the same.
  /// @return What was seen and the time spent.
  [[nodiscard]] auto stop() -> watched;

private:
  struct state;
  std::unique_ptr<state> _state;
};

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
