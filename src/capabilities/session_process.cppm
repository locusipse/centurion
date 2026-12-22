/// @file
/// @brief Runs bounded vendor processes through Impulsor and finalizes their evidence.
export module centurion.capabilities.session_process;

import std;
import centurion.capabilities.call_processes;
import centurion.capabilities.live_terminal;
import centurion.capabilities.session_codex_rollout;
import centurion.capabilities.session_stdout;

namespace centurion::capabilities::session_process {

/// Binds an owned process to a live-session registry with an explicit content policy.
export struct observation {
  std::shared_ptr<live_terminal::registry> feed_;  ///< Native host registry.
  live_terminal::attempt                   owner_; ///< Identity from the native activity claim.
  std::function<std::optional<std::string>(std::string_view)>
      project_{}; ///< Sanitizes the rendered screen. Absence withholds all content.
};

/// A native profile supplies these values after checking its launch and evidence directories.
export struct request {
  std::string                                      vendor_;          ///< The structured-output profile to expect.
  std::filesystem::path                            fixture_;         ///< Absolute working directory.
  std::filesystem::path                            recording_;       ///< New cast file in the host-owned evidence directory.
  std::vector<std::string>                         argv_;            ///< Trusted argv beginning with an absolute executable.
  std::vector<std::pair<std::string, std::string>> environment_;     ///< Explicit child variables.
  std::chrono::steady_clock::time_point            deadline_;        ///< Monotonic deadline for accepting the result.
  std::stop_token                                  stop_;            ///< Cancels the call and stops its terminal.
  std::size_t                                      stdout_limit_;    ///< Bound for unretained stdout bytes.
  std::size_t                                      recording_limit_; ///< Bound for the encoded cast.
  std::optional<observation>                       live_{};          ///< Optional live discovery and approved screen projection.
  /// Opt-in seam for a caller that classifies its own stdout (the agent activity). When set, the complete captured
  /// stdout bytes are handed to it once, before `run` returns, and `run` does not classify them: its outcome reports
  /// only the lifecycle (`completed` for exit 0 with complete stdout, `nonzero_exit`, `output_limit`, `invalid_stdout`
  /// for an incomplete capture, `timed_out`, `cancelled`). The Colours path never sets it, and its receipt never
  /// carries output.
  std::function<void(std::string_view)> stdout_sink_{};
  /// End the processes of the call's group and session when the call ends, whatever the outcome: a command of the call can
  /// start a process that stays in the group (`nohup`) and would otherwise run on after the call. Only processes of the
  /// owner that began after the call did and before its end was seen are ended; a process that left the group and the
  /// session is not reached here.
  bool end_group_{false};
  /// The program that starts the vendor program as the call's anchor (`centurion-call-anchor`), when the request ends the group.
  /// Every process the call starts, in whatever session, is then named as the call's through it. Absent or not an executable
  /// file, or where the system cannot say which process is responsible for another, the host watches the call's descendants
  /// instead, which misses a process that forks and ends faster than the host can look.
  std::filesystem::path anchor_{};
  /// The file the anchor writes its identity in, in a private directory of the host's; a file left there is removed first.
  std::filesystem::path report_{};
  /// Names the mark to use instead of choosing one; a test passes `descendant` to run a call as if the system could not say
  /// which process is responsible for another.
  std::optional<call_processes::mark> mark_{};
  /// Sends the signal to a process the host selected to end; absent it is SIGKILL. A test passes one that checks the process
  /// is one it started before it signals.
  std::function<bool(int)> end_process_{};
  /// Sees the process id of the call's leader as it was read and returns the one to use; a test passes one that returns
  /// nothing, as a read that failed does. Absent, the id is used as read.
  std::function<std::optional<int>(std::optional<int>)> leader_{};
};

/// The host reports lifecycle and stdout classification without returning process output.
export enum class outcome {
  completed,        ///< Structured stdout and process exit report success.
  blocked,          ///< The vendor denied permission to complete a required operation.
  vendor_failed,    ///< The vendor's result reported a failure.
  invalid_stdout,   ///< The output was malformed or incomplete.
  output_limit,     ///< The private stdout limit was exceeded.
  nonzero_exit,     ///< The child exited unsuccessfully or received a signal.
  timed_out,        ///< The deadline expired and the child was stopped.
  cancelled,        ///< The invocation was cancelled and any child was stopped.
  evidence_failure, ///< The cast could not be finalized or verified.
  launch_failure,   ///< The native request was refused or failed before dispatch.
  unknown,          ///< The process outcome or stop could not be established.
};

/// Metadata corroborating one completed Codex turn.
export struct turn_evidence {
  std::string                                         session_;       ///< Vendor session ID.
  std::string                                         turn_;          ///< Vendor turn ID.
  std::string                                         prompt_sha256_; ///< Digest of the one approved prompt.
  std::optional<session_codex_rollout::turn_interval> timing_{};      ///< Timing from the corroborated rollout.
};

/// A process result with bounded evidence.
export struct result {
  outcome outcome_; ///< The lifecycle and output classification.
  /// The child's status: its exit code, or 128 + N when signal N ended it, including the SIGKILL the host sends on a
  /// deadline or a stop request. None when its end was not seen.
  std::optional<int>           exit_code_{};
  std::optional<std::string>   recording_sha256_{}; ///< SHA-256 of a finalized cast when available.
  session_stdout::measurements usage_{};            ///< Validated numeric vendor measurements.
  std::optional<turn_evidence> turn_{};             ///< Verified Codex turn when available.
  std::string                  codex_thread_{};     ///< Bounded identity from validated headless stdout.
  /// The processes of the call's group or session that were still there after they were signalled, when the request asked
  /// to end the group.
  std::vector<int> left_{};
  /// The processes of the call's group or session that were found when the request asked to end the group, each once: those
  /// ended are the ones not in `left_`.
  std::vector<int> found_{};
  /// How each of `found_` was named, in the same order.
  std::vector<call_processes::found_by> found_by_{};
  std::vector<std::int64_t> start_us_{}; ///< When each of `found_` began, in microseconds since the epoch, in the same order.
  /// How each of `found_` ended, in the same order.
  std::vector<call_processes::process_end> end_{};
  /// The processes the host saw during the call and found gone when it looked for the call's processes.
  std::vector<call_processes::sighting> gone_{};
  /// How the host watched the call's processes while it ran.
  call_processes::observation observation_{call_processes::observation::none};
  /// How long the host spent listing the anchor's processes while the call ran, when it did.
  std::chrono::milliseconds poll_{};
  /// Set when the request asked to end the group and the call's processes could not all be looked for: the id of the call's
  /// leader could not be read, or the call's anchor was lost, unreadable or failed. A process of the call may still be running.
  bool                         leader_unread_{false};
  call_processes::mark         mark_{call_processes::mark::none};               ///< How the call's processes were named.
  call_processes::anchor_state anchor_{call_processes::anchor_state::not_used}; ///< What became of the call's anchor.
  /// Why the call is tracked by descendants and not through an anchor: `symbols_missing`, `anchor_missing`, `report_missing`,
  /// `argv_too_long`, `forced`, or `anchor_failed` when the anchor program could not start the call and the call was started
  /// again; empty when it is not.
  std::string mark_reason_{};
};

/// Runs a single headless process. The caller owns profile enforcement and the fixture's file oracle.
/// @param profile The native launch configuration and bounds.
/// @return The bounded process result without retained stdout or terminal text.
export [[nodiscard]] auto run(request const& profile) -> result;

/// A Codex launcher runs a fixed task in one fresh, attested guest rollout slot.
export struct codex_request {
  request               launch_;  ///< Native argv, deadlines and evidence policy.
  std::filesystem::path socket_;  ///< Local Docker socket.
  std::string           guest_;   ///< Full attested guest ID.
  std::string           attempt_; ///< Engine attempt UUID, also bound to the guest timer.
  std::string_view      prompt_;  ///< Exact, host-approved prompt.
};

/// Runs one prompt through the owned Codex terminal and corroborates its completed vendor turn.
/// @param profile The fixed launch and guest binding, after the host's authentication preflight.
/// @return A bounded receipt without raw terminal or rollout contents.
export [[nodiscard]] auto run_codex(codex_request const& profile) -> result;

/// Runs one reviewed headless Codex prompt and corroborates its completed stdout thread against its rollout.
/// @param profile The fixed launch and guest binding, after the host's authentication preflight.
/// @return A bounded receipt without raw stdout, terminal or rollout contents.
export [[nodiscard]] auto run_reviewed_exec(codex_request const& profile) -> result;

} // namespace centurion::capabilities::session_process
