/// @file
/// @brief Reads the sandbox denials the system logs while agent calls run, and places them on the calls they belong to.
///
/// On macOS the kernel logs each refusal of a process's sandbox as it happens, readable without privilege, with the process id,
/// the operation and a time, but it does not keep it. This module reads that live log. The host runs one `log stream` child for
/// all the calls that run, reads each line as it arrives and, before anything else, reads what the system says of the denied
/// process (its unique id, its start, its group, session and responsible process), because a process that lived a few
/// milliseconds is gone by the time the host looks again. A call's sweep then writes a mark of its own into the system log and
/// waits for the stream to deliver it: every denial made before the mark has arrived.
///
/// A denial is the call's when something the host recorded about the call says so, and for nothing else: the process
/// responsible for it was the call's valid anchor, or it was in the call's process group or session and began in the call's
/// window, or its pid and start are one of the processes the host recorded for the call and its time lies in that process's life.
/// A denial no call claims is unmatched and is never added to a call's count; one that two calls claim is counted on neither.
/// The process's name and what it was refused are read and dropped inside `parse`: nothing here keeps them.
///
/// What is missed: a process that lived between two looks of the host is mostly gone when its line arrives, so its denial is
/// unmatched; a rule marked `(with no-log)` denies silently; a refusal that is not the system's sandbox never appears; and a
/// denial outside the life of the stream is never seen.
export module centurion.capabilities.sandbox_log;

import std;

namespace centurion::capabilities::sandbox_log {

/// One denial line, reduced to what a record may carry: when, which process, which operation and how many times. The name of the
/// process and what it was refused are dropped by `parse` and kept nowhere.
export struct line {
  std::int64_t  time_us_{}; ///< When the system logged it, in microseconds since the epoch; 0 when the line has no readable time.
  int           pid_{};     ///< The process that was refused.
  std::string   operation_{}; ///< Its operation, 1 to 40 characters of `[a-z0-9*-]`, otherwise `other`.
  std::uint32_t count_{1};    ///< How many denials the line stands for: 1, or the `k` of `k duplicate reports`.
};

/// Reads a line of `log stream --style ndjson` as a denial of the system's sandbox.
/// @param text One line of the stream.
/// @return The denial; none when the line is a header, a mark, another message or not understood.
export [[nodiscard]] auto parse(std::string_view text) -> std::optional<line>;

/// The subsystem the host's marks carry in the system log.
export inline constexpr auto mark_subsystem = std::string_view{"com.locusipse.centurion.sandbox-window"};

/// Reads a line of the stream as one of the host's marks.
/// @param text One line of the stream.
/// @return The mark's sequence number; none when the line is not a mark.
export [[nodiscard]] auto parse_mark(std::string_view text) -> std::optional<std::uint64_t>;

/// The closed set an operation is counted under, in the order `operation_class` indexes it.
export inline constexpr auto classes = std::to_array<std::string_view>(
    {"file_read", "file_write", "process_exec", "mach_lookup", "network", "job_creation", "signal", "other"});

/// The class of an operation.
/// @param operation An operation name as `parse` gives it.
/// @return The index of its class in `classes`.
export [[nodiscard]] auto operation_class(std::string_view operation) -> std::size_t;

/// What the host read about a denied process when its line arrived.
export struct who {
  std::uint64_t unique_{};             ///< The system's unique id of the process.
  std::int64_t  start_us_{};           ///< When it began, in microseconds since the epoch.
  int           responsible_{};        ///< The process the system holds responsible for it; 0 when it does not say.
  std::uint64_t responsible_unique_{}; ///< The unique id of that process; 0 when it is not known.
  int           group_{};              ///< Its process group.
  int           session_{};            ///< Its session.
};

/// One denial as the host buffers it.
export struct denial {
  std::int64_t       time_us_{};     ///< When the system logged it; the host's receipt when the line gave no time.
  std::int64_t       received_us_{}; ///< When the host read the line.
  int                pid_{};         ///< The process that was refused.
  std::string        operation_{};   ///< Its operation, from the closed spelling `parse` gives.
  std::uint32_t      count_{1};      ///< How many denials it stands for.
  std::optional<who> who_{};         ///< What was read of the process on receipt; none when it was gone.
};

/// A process the host recorded for a call, and when it was there.
export struct life {
  int           pid_{};      ///< The process id.
  std::uint64_t unique_{};   ///< The unique id the host read, or 0.
  std::int64_t  start_us_{}; ///< When it began, in microseconds since the epoch, or 0.
  std::int64_t  until_us_{}; ///< When the host saw it gone; 0 for the call's sweep.
};

/// What the host knows of one call, as the call's sweep passes it for placing denials.
export struct call_marks {
  std::int64_t      began_us_{};      ///< Before the call's leader was started, in microseconds since the epoch.
  std::int64_t      until_us_{};      ///< The moment of the call's mark: a denial made later is not looked at.
  int               group_{};         ///< The call's process group and session, which its leader's id names; 0 for none.
  int               anchor_{};        ///< The pid of the call's anchor while it is valid; 0 when it is not or there is none.
  std::uint64_t     anchor_unique_{}; ///< The anchor's unique id.
  std::vector<life> processes_{};     ///< The processes found, tracked or observed for the call.
};

/// What placing the denials of one call's window came to.
export struct placement {
  std::int64_t                             matched_{};            ///< The denials that are the call's, duplicates added.
  std::int64_t                             unmatched_{};          ///< The denials in the call's window that no call claimed.
  std::int64_t                             ambiguous_{};          ///< The denials the call and another call both claimed.
  std::array<std::int64_t, classes.size()> matched_by_class_{};   ///< `matched_` by class.
  std::array<std::int64_t, classes.size()> unmatched_by_class_{}; ///< `unmatched_` by class.
  std::vector<std::string>                 operations_{};         ///< The distinct operations of the matched denials, sorted.
};

/// Places the denials in the window of one call, given every call that was running in it.
/// @param calls The calls whose windows overlap the call's, the call itself among them.
/// @param mine The index of the call in @p calls.
/// @param denials The denials the host buffered.
/// @return What came of them for the call.
export [[nodiscard]] auto place(std::span<call_marks const> calls, std::size_t mine, std::span<denial const> denials)
    -> placement;

/// How much the log says of a call.
export enum class state {
  streamed,    ///< The stream ran through the whole call and the mark arrived: the count is what the system logged.
  partial,     ///< It ran for part of the call or lost entries: the count is a lower bound.
  unavailable, ///< It could not run during the call: no count.
  unsupported, ///< This system does not log the denials this way: no count.
};

/// The word the log and the metrics use for a state.
/// @param value The state.
/// @return Its word.
export [[nodiscard]] auto name(state value) -> std::string_view;

/// How many distinct operations a record lists.
export inline constexpr std::size_t operations_listed = 8;

/// What the log said of one call.
export struct record {
  state                                    state_{state::unsupported}; ///< How much the log says of the call.
  std::int64_t                             denials_{}; ///< The denials placed on the call; only under `streamed` and `partial`.
  std::vector<std::string>                 operations_{};         ///< The first eight distinct operations of those, sorted.
  std::int64_t                             operations_omitted_{}; ///< The distinct operations beyond the first eight.
  std::int64_t                             unmatched_{};        ///< The denials logged in the call's window that no call claimed.
  std::int64_t                             ambiguous_{};        ///< The denials two calls claimed, counted on neither.
  std::int64_t                             calls_running_{};    ///< The calls that ran in the call's window, the call among them.
  std::array<std::int64_t, classes.size()> denials_by_class_{}; ///< `denials_` by class.
  std::array<std::int64_t, classes.size()> unmatched_by_class_{}; ///< `unmatched_` by class.
};

/// Builds a record from a placement.
/// @param how Whether the stream was complete.
/// @param placed What placing found.
/// @param calls_running The calls that ran in the window.
/// @return The record; with `unavailable` and `unsupported` it carries no count.
export [[nodiscard]] auto summarize(state how, placement const& placed, std::int64_t calls_running) -> record;

} // namespace centurion::capabilities::sandbox_log
