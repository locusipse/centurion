/// @file
/// @brief Runs one external command in its own process group, under a deadline.
///
/// The call blocks the thread that makes it, so a caller runs it on a thread of its own. It has no shell: the
/// executable is an absolute path and `argv` is a vector. It has no environment but the one it is given, no
/// descriptors but stdin, stdout and stderr, and the working directory when the caller says to keep it, and no working
/// directory but the one the caller opened.
///
/// What it does not do is as much a part of the contract. It is not a sandbox: the command runs as the caller's user
/// and may write anywhere that user can. A command that calls `setsid` itself, or double-forks into a group of its
/// own, leaves the group this call ends and survives it. This call applies no resource ceiling; where one would go is
/// marked in the implementation.
export module centurion.supervisor;

export import :encoding;

import std;

namespace centurion::supervisor {

/// Why a command could not be supervised at all. A command that ran and failed is an `outcome`, not an error.
export enum class error_code : std::uint8_t {
  invalid_request,   ///< The request breaks a stated precondition.
  spawn_failed,      ///< The child could not be started or could not reach `execve`.
  supervisor_failed, ///< The supervisor's own machinery failed.
};

/// A classified supervision failure.
export struct error {
  error_code  code_;    ///< Stable classification.
  std::string message_; ///< What was wrong.
};

/// One environment variable of the child.
export struct environment_entry {
  std::string name_;  ///< Non-empty, without `=` or NUL.
  std::string value_; ///< Without NUL.
};

/// What to run, where, with what, and for how long.
export struct request {
  /// Absolute path, passed to `execve` as it is. A relative path is refused, never searched.
  std::filesystem::path executable_;
  /// The complete argument vector, `argv[0]` included, passed literally.
  std::vector<std::string> argv_;
  /// An open directory descriptor, numbered 3 or more. The child calls `fchdir` on it. The caller keeps it open
  /// for the call and closes it afterwards.
  int cwd_;
  /// The child's complete environment. Nothing is inherited.
  std::vector<environment_entry> environment_;
  /// Bytes for the child's stdin, which is closed after them. Absent, the child reads `/dev/null`.
  std::optional<std::string> stdin_;
  /// How long the child may run before its group is ended.
  std::chrono::milliseconds deadline_;
  /// How long the group has after SIGTERM before SIGKILL. Production uses five seconds.
  std::chrono::milliseconds grace_;
  /// The most encoded bytes kept of each stream, at least 1.
  std::size_t output_limit_;
  /// A stop request ends the group as the deadline does and sets `outcome::stopped_`.
  std::stop_token stop_;
  /// Values removed from both streams.
  std::vector<secret> secrets_;
  /// Called on the supervisor's thread each round while stdout is open, at least every 10 ms, with the stdout read since
  /// the last call (possibly none), scrubbed of `secrets_` and not yet encoded, in order; together the pieces are the raw
  /// form of `outcome::stdout_`. It must not throw. Empty, stdout is only collected.
  std::function<void(std::string_view)> on_stdout_{};
  /// Keep the last `output_limit_` bytes of each stream instead of the first. Not with `on_stdout_`.
  bool keep_end_{false};
  /// The child keeps `cwd_` open through `execve`, and what it starts inherits it: a lock the caller holds on that
  /// directory then lasts until the last of them ends or closes it.
  bool keep_cwd_{false};
};

/// Whether the supervisor could confirm the child's group is gone.
export enum class confirmation : std::uint8_t {
  not_required, ///< The command and its group ended on their own.
  confirmed,    ///< The group was ended by signal and no member was left.
  unconfirmed,  ///< A member was still alive five seconds after the first SIGKILL.
};

/// How the command ended and what it wrote.
export struct outcome {
  std::optional<int>        exit_status_; ///< The leader's exit status, or absent when a signal ended it.
  std::optional<int>        signal_;      ///< The signal that ended the leader, when one did.
  bool                      timed_out_;   ///< The deadline ended the group while the leader was still running.
  bool                      stopped_;     ///< A stop request ended the group while the leader was still running.
  stream_text               stdout_;      ///< Standard output.
  stream_text               stderr_;      ///< Standard error.
  confirmation              group_;       ///< What is known about the group's end.
  std::chrono::milliseconds duration_;    ///< Wall time from fork to the end of the call.
};

/// Runs the command and waits for it.
/// @param call What to run.
/// @return How it ended, or why it could not be run.
///
/// The child gets a session and process group of its own, default signal dispositions, an empty signal mask and only
/// stdin, stdout and stderr, with `keep_cwd_` also the working directory. When the leader exits while members of the group
/// remain, the group is sent SIGTERM at once, then SIGKILL after `grace_` and every 50 ms for at most five seconds more, and the
/// call reports `confirmation::unconfirmed` if any is left. Once the group is gone the pipes are read for at most 100 ms and
/// closed, so a process that escaped the group cannot keep the call open. A reaped pid is never signalled.
export auto run(const request& call) -> std::expected<outcome, error>;

} // namespace centurion::supervisor
