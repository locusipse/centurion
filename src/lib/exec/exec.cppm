/**
 * @file
 * @brief The workspace execution supervisor: run ONE external command under stated limits (ADR-0058).
 *
 * This is the primitive every command-running capability is built on. It
 * spawns a child with an explicit executable and argument vector, a closed
 * environment, a pinned working directory, its own process group and a
 * deadline, captures bounded output, and reports how the child ended.
 *
 * What it does NOT do is as load-bearing as what it does, so both are stated
 * here rather than left to a reader's assumption:
 *
 *  - **No shell, ever.** There is no command string and no interpretation of
 *    one. `executable_` is a path and `arguments_` is a vector; quoting,
 *    globbing, redirection and `;` have no meaning to this supervisor.
 *  - **No PATH resolution.** The executable must be absolute. A relative name
 *    is refused rather than searched, so what runs can never depend on the
 *    daemon's environment or on a directory an attacker can prepend.
 *  - **No environment inheritance.** The child's environment is exactly what
 *    the caller lists. The daemon's own variables — including any credential
 *    it holds — are not passed through.
 *  - **The working directory is NOT a filesystem boundary.** Pinning the cwd
 *    to a workspace root is a convenience for the command. In the host-native
 *    topology the child runs as the daemon's uid and can write outside that
 *    root regardless of where it started. Nothing here claims otherwise, and
 *    nothing in this milestone delivers enforced filesystem confinement.
 *
 * The strongest containment claim this makes about a running child is the
 * closed environment; everything else here bounds what is STARTED and how it
 * is ENDED, not what it may touch once running.
 *
 * Every fallible boundary returns `std::expected`; no exception crosses it.
 */
export module centurion.exec;

export import :encoding;
export import :policy;

import std;

export namespace centurion::exec {

/** @brief Why a command could not be supervised at all. */
enum class error_code : std::uint8_t {
  invalid_request, /**< The request violates a stated precondition (relative executable, absent root, empty argv). */
  spawn_failed,    /**< The child could not be started. */
  supervisor,      /**< The supervisor's own machinery failed (loop, pipes, timers). */
};

/** @brief A classified supervision failure. */
struct error {
  error_code  code_{};  /**< Stable classification. */
  std::string message_; /**< Diagnostic naming what was wrong. */
};

/** @brief One environment entry handed to the child. */
struct environment_entry {
  std::string name_;  /**< Variable name. */
  std::string value_; /**< Variable value. */
};

/** @brief One ceiling a child may be started under. */
enum class resource_limit : std::uint8_t {
  cpu_time,      /**< `RLIMIT_CPU`: CPU seconds, after which the kernel signals the child. */
  address_space, /**< `RLIMIT_AS`: virtual address space. */
  descriptors,   /**< `RLIMIT_NOFILE`: open file descriptors. */
  processes,     /**< `RLIMIT_NPROC`: processes. See the caveat on `resource_limits`. */
};

/**
 * @brief Ceilings applied to the child between fork and exec.
 *
 * An unset field means "do not touch that limit", which is not the same as
 * "unlimited": the child inherits whatever the daemon had.
 *
 * **`processes_` is not a per-child ceiling.** `RLIMIT_NPROC` is enforced per
 * REAL UID on both Linux and macOS, so it bounds every process that user is
 * running, not just this child's descendants. It still blunts a fork bomb, and
 * it is stated here rather than left for a reader to assume otherwise.
 *
 * **`address_space_bytes_` is opt-in** and unset by default. A ceiling on
 * virtual address space is measured in mappings rather than in memory actually
 * used, so a runtime that reserves a large arena up front dies under a limit
 * that sounds generous. macOS refuses `RLIMIT_AS` outright with `EINVAL`, and
 * it is reported as not applied there rather than silently ignored.
 */
struct resource_limits {
  std::optional<std::chrono::seconds> cpu_time_;            /**< CPU seconds. */
  std::optional<std::uint64_t>        address_space_bytes_; /**< Virtual address space, opt-in. */
  std::optional<std::uint64_t>        descriptors_;         /**< Open file descriptors. */
  std::optional<std::uint64_t>        processes_;           /**< Processes per real UID; see above. */
};

/** @brief What sort of workload a child is, which decides its default ceilings. */
enum class workload_kind : std::uint8_t {
  command,        /**< A workflow's own command: short, single-purpose, few descriptors. */
  provider_agent, /**< A headless provider agent: spawns tools and opens many connections. */
};

/**
 * @brief The default ceilings for a kind of workload.
 * @param kind What sort of child this is.
 * @return Ceilings suited to it.
 *
 * A `provider_agent` gets higher process and descriptor ceilings than a plain
 * command, because spawning tools and holding many connections is its normal
 * behaviour rather than a symptom. Neither kind sets an address-space ceiling:
 * that stays opt-in for the reason given on `resource_limits`.
 *
 * This enum is deliberately separate from the store's `command_kind`. The two
 * describe the same distinction for different purposes, and `centurion.exec`
 * must not depend on the store to run a process.
 */
[[nodiscard]] auto default_limits(workload_kind kind) noexcept -> resource_limits;

/** @brief Whether a ceiling was actually established on the child. */
struct limit_outcome {
  resource_limit limit_{};   /**< Which ceiling. */
  bool           applied_{}; /**< Whether the kernel accepted it for this child. */
};

/**
 * @brief Where to stage a command's stdout transcript, when one should be kept.
 *
 * The directory is runtime-owned and confined by the caller; this supervisor
 * writes one file in it and never chooses the location itself.
 */
struct transcript_staging {
  /** @brief Runtime-owned staging directory. Must already exist. */
  std::filesystem::path directory_;
  /** @brief File name within it. The caller owns the key space. */
  std::string object_key_;
};

/** @brief What was staged, and how far it can be trusted. */
struct staged_transcript {
  /** @brief The key the caller supplied. */
  std::string object_key_;
  /** @brief Full path to the staged file, which is retained even when incomplete. */
  std::filesystem::path path_;
  /** @brief Bytes on disk. */
  std::size_t bytes_{};
  /** @brief Lowercase SHA-256 of exactly those bytes. */
  std::string digest_;
  /** @brief Whether the transcript is valid UTF-8 or had to be repaired to be. */
  stream_encoding encoding_{stream_encoding::utf8};
  /** @brief Whether the byte ceiling cut it short. */
  bool truncated_{};
  /**
   * @brief Whether staging itself did not complete.
   *
   * A write failed, or the file could not be finalized. The file is RETAINED
   * and marked rather than deleted: a partial transcript of a command that
   * really ran is evidence, and discarding it would leave the operator with
   * nothing at the moment they most need something.
   *
   * Distinct from `truncated_`, which is the ceiling doing its job.
   */
  bool partial_{};
};

/**
 * @brief Per-attempt scratch directories handed to the child as `HOME` and `TMPDIR`.
 *
 * A command that writes into the daemon's own `HOME` leaves state behind that
 * the next attempt can read, so each attempt gets its own and it is removed
 * when the attempt ends.
 *
 * **The supervisor CREATES these and therefore may remove them.** A path that
 * already exists is refused. That rule is what makes removal safe: a caller
 * that passed a real home directory, or a workspace, gets an error rather than
 * having it deleted. Each directory also carries a marker file written at
 * creation, and removal refuses any directory without one — so a recovery pass
 * acting on recorded paths cannot delete something that merely occupies the
 * same location later.
 */
struct attempt_scratch {
  /** @brief Becomes `HOME` in the child. Must not already exist. */
  std::filesystem::path home_;
  /** @brief Becomes `TMPDIR` in the child. Must not already exist. */
  std::filesystem::path temp_;
};

/**
 * @brief Create both scratch directories, refusing either that already exists.
 * @param scratch Paths to create.
 * @return Nothing, or why it was refused.
 *
 * Called by `run` when a request carries scratch. Exposed because recovery and
 * tests need the same creation rule, and because a caller that wants to
 * prepare the scratch itself must get the marker written the same way.
 */
[[nodiscard]] auto create_attempt_scratch(const attempt_scratch& scratch) -> std::expected<void, error>;

/**
 * @brief Remove both scratch directories, if they carry the creation marker.
 * @param scratch Paths to remove.
 * @return Nothing, or why removal was refused.
 *
 * Idempotent: an absent directory is success, because the caller's goal is
 * that it not be there. A directory WITHOUT the marker is refused and left
 * alone — that is the case where the path no longer means what the caller
 * thinks, and deleting it would be the worst possible response.
 *
 * Recovery calls this after its survivor check, once nothing can still be
 * writing into the scratch.
 */
[[nodiscard]] auto remove_attempt_scratch(const attempt_scratch& scratch) -> std::expected<void, error>;

/** @brief What to run, where, with what, and for how long. */
struct command_request {
  /** Absolute path to the executable. A relative path is refused, never searched. */
  std::filesystem::path executable_;
  /** Arguments after argv[0]; passed literally, never parsed. */
  std::vector<std::string> arguments_;
  /** The child's working directory, pinned from an existing directory. NOT a confinement boundary. */
  std::filesystem::path working_directory_;
  /** The child's COMPLETE environment. Nothing is inherited from the daemon. */
  std::vector<environment_entry> environment_;
  /** How long the child may run before the supervisor ends its process group. */
  std::chrono::milliseconds deadline_{std::chrono::seconds{60}};
  /** How long the group has to exit after `SIGTERM` before `SIGKILL`. */
  std::chrono::milliseconds termination_grace_{std::chrono::seconds{5}};
  /** Maximum bytes retained per stream; beyond it output is dropped and marked truncated. */
  std::size_t output_limit_{1U << 20U};
  /** Ceilings established on the child between fork and exec. */
  resource_limits limits_;
  /**
   * @brief Where to stage the stdout transcript, when one should be kept.
   *
   * Absent means no transcript is staged and stdout is only captured in
   * memory, bounded by `output_limit_` as before.
   */
  std::optional<transcript_staging> transcript_;
  /**
   * @brief Per-attempt `HOME` and `TMPDIR`, created before the spawn and
   *        removed on every terminal path.
   *
   * When set, the supervisor adds `HOME` and `TMPDIR` to the child's
   * environment. These are the ONLY entries it adds: ADR-0058's closed
   * environment is otherwise exactly what the caller listed, and the caller
   * cannot name paths the supervisor is responsible for creating.
   */
  std::optional<attempt_scratch> scratch_;
};

/** @brief Whether the supervisor could confirm the child's process group is gone. */
enum class termination_confirmation : std::uint8_t {
  /** @brief No force termination was needed; the child ended on its own. */
  not_required,
  /** @brief The group was force-terminated and no member remained afterwards. */
  confirmed,
  /**
   * @brief The group was force-terminated and a member may still be running.
   *
   * A survivor can still write to the workspace, so this is not a detail to
   * log and move past: the caller must run its survivor check before treating
   * any classification as final, including a successful one.
   */
  unconfirmed,
};

/** @brief How the child ended. */
enum class disposition : std::uint8_t {
  exited,    /**< The child exited on its own, with `exit_status_`. */
  signalled, /**< The child was terminated by a signal it did not choose. */
  timed_out, /**< The deadline expired and the supervisor ended the process group. */
  cancelled, /**< The caller asked the supervisor to stop, and it ended the process group. */
};

/** @brief What one supervised command produced. */
struct command_outcome {
  disposition               disposition_{};        /**< How it ended. */
  int                       exit_status_{};        /**< Exit status when it exited. */
  int                       termination_signal_{}; /**< Signal that ended it, when one did. */
  std::string               standard_output_;      /**< Captured stdout, up to the limit. */
  std::string               standard_error_;       /**< Captured stderr, up to the limit. */
  bool                      output_truncated_{};   /**< Whether stdout hit the limit. */
  bool                      error_truncated_{};    /**< Whether stderr hit the limit. */
  std::chrono::milliseconds duration_{};           /**< Wall time from spawn to reap. */
  /**
   * @brief What became of each ceiling the request asked for.
   *
   * Only limits the request actually set appear. A limit the kernel refused is
   * present with `applied_` false rather than absent, because "we did not ask"
   * and "we asked and could not" are different facts about how contained this
   * child really was, and only the record can tell them apart afterwards.
   */
  std::vector<limit_outcome> limits_;
  /**
   * @brief What the supervisor could establish about the process group's end.
   *
   * `not_required` when the child ended on its own. After a force termination
   * this is `confirmed` only when no group member remained.
   */
  termination_confirmation termination_{termination_confirmation::not_required};
  /** @brief The staged transcript, when the request asked for one. */
  std::optional<staged_transcript> transcript_;
};

/**
 * @name Telemetry and audit evidence
 *
 * Telemetry leaves the trust boundary: a log line reaches a file, a shipper, a
 * dashboard and eventually people who were never party to the command, and
 * audit evidence is durable and read later by whoever is reconstructing an
 * incident. Both are the wrong place for a credential.
 *
 * Three things a supervised command carries are therefore never emitted:
 *
 *  - **The argument tail.** A token, a password or a signed URL is most often
 *    an argument. The record keeps the argument COUNT and the digest the
 *    ledger already stores — enough to tell two invocations apart and to match
 *    one to its ledger row — and never the values.
 *  - **The output.** Captured stdout and stderr are whatever the command chose
 *    to print, which routinely includes the secret it was given. Sizes,
 *    truncation and fidelity are reported; content is not. A transcript that
 *    needs reading is staged as an artifact under access control.
 *  - **Absolute host paths.** `/Users/someone/...` discloses the account the
 *    daemon runs as and the layout of the host. Paths are reduced to a final
 *    component, and free text that may embed one is swept.
 *
 * Redaction happens where the record is BUILT, not in a logging sink: a sink
 * can be reconfigured, replaced or bypassed, and a record that never contained
 * the secret cannot leak it.
 * @{
 */
/** @brief What a command's telemetry says, with nothing sensitive in it. */
struct command_telemetry {
  /** @brief Final component of the executable path; never the directories above it. */
  std::string executable_name_;
  /** @brief How many arguments followed argv[0]. Never which. */
  std::size_t argument_count_{};
  /** @brief Digest of the canonical argument vector, matching the ledger row. */
  std::string argument_digest_;
  /** @brief Final component of the working directory, or empty when there was none. */
  std::string working_directory_name_;
  /** @brief How it ended, as the supervisor classified it. */
  std::string disposition_;
  /** @brief Exit status when the child exited. */
  std::optional<int> exit_status_;
  /** @brief Signal that ended the child, when one did. */
  std::optional<int> termination_signal_;
  /** @brief Bytes captured on stdout. The bytes themselves are not here. */
  std::size_t standard_output_bytes_{};
  /** @brief Bytes captured on stderr. The bytes themselves are not here. */
  std::size_t standard_error_bytes_{};
  /** @brief Whether the stdout ceiling was reached. */
  bool output_truncated_{};
  /** @brief Whether the stderr ceiling was reached. */
  bool error_truncated_{};
  /** @brief Wall time from spawn to reap, in milliseconds. */
  std::int64_t duration_ms_{};
  /** @brief Ceilings that were established on the child. */
  std::vector<resource_limit> applied_limits_;
  /** @brief Ceilings the request asked for that the kernel refused. */
  std::vector<resource_limit> unapplied_limits_;
};

/**
 * @brief Replace absolute paths in free text with their final component.
 * @param text Text that may embed a host path.
 * @return The same text with each absolute path reduced.
 *
 * Supervisor diagnostics name the executable and the working directory, so a
 * message like `cannot start /Users/someone/bin/tool` would disclose the
 * account the daemon runs as. This sweeps the text a record is about to carry
 * rather than trusting each message to have been written carefully.
 *
 * It is a reduction, not an encryption: `/usr/bin/env` becomes `env`, which is
 * still enough to read a diagnostic.
 */
[[nodiscard]] auto redact_host_paths(std::string_view text) -> std::string;

/**
 * @brief Build the telemetry record for one finished command.
 * @param request What was asked for.
 * @param outcome What happened.
 * @return A record safe to log and to keep.
 *
 * Takes the request as well as the outcome because the argument count and the
 * paths come from it, and reducing them is the whole point of doing this in
 * one place.
 */
[[nodiscard]] auto telemetry_for(const command_request& request, const command_outcome& outcome) -> command_telemetry;

/**
 * @brief Render a telemetry record as canonical JSON.
 * @param telemetry The record.
 * @return A JSON object suitable for a log field or an audit evidence body.
 *
 * Keys are emitted in a fixed order so two records of the same command produce
 * the same bytes, which is what lets audit evidence be compared and digested.
 */
[[nodiscard]] auto telemetry_json(const command_telemetry& telemetry) -> std::string;

/**
 * @brief Render a supervision failure as a redacted diagnostic.
 * @param failure The error the supervisor reported.
 * @return The message with host paths reduced.
 *
 * A spawn failure names the executable it could not start, which is an
 * absolute path by construction — this is the path that would otherwise reach
 * a log verbatim.
 */
[[nodiscard]] auto redacted_message(const error& failure) -> std::string;

/** @} */

/** @brief How the WORK ended, which is not the same question as what became of the process. */
enum class run_classification : std::uint8_t {
  /** @brief A terminal object was parsed before the deadline. */
  succeeded,
  /** @brief The deadline passed with no terminal object. */
  timeout,
  /** @brief The group could not be confirmed dead; defer to the survivor check. */
  termination_unconfirmed,
  /** @brief The caller stopped the run before any terminal object was parsed. */
  cancelled,
};

/** @brief The classification of one run, keeping the facts it rests on visible. */
struct run_result {
  /** @brief The operational answer, with `termination_unconfirmed` taking precedence. */
  run_classification classification_{};
  /**
   * @brief Whether the work produced its terminal object in time.
   *
   * Kept separately because `termination_unconfirmed` takes precedence in
   * `classification_`, and a caller that has completed its survivor check
   * still needs to know whether the work itself succeeded.
   */
  bool succeeded_{};
  /** @brief What the supervisor could establish about the group. */
  termination_confirmation termination_{};
};

/**
 * @brief Classify what a finished run means.
 * @param outcome What the supervisor observed.
 * @param terminal_object_seen Whether the caller parsed a terminal object, and when.
 * @return The classification and the facts behind it.
 *
 * A terminal object parsed BEFORE the deadline means the work succeeded, even
 * if the group was terminated afterwards: an agent that printed its result and
 * then declined to exit has still done the work, and calling that a timeout
 * would discard a real result and invite a retry that repeats the effect.
 *
 * Without one, a run the supervisor ended on its deadline is a `timeout`.
 *
 * A force termination that could not be confirmed outranks both in
 * `classification_`, because a survivor still holding the workspace is the
 * fact that decides what the caller may safely do next. It does not erase the
 * success, which stays readable in `succeeded_`.
 */
[[nodiscard]] auto classify_run(const command_outcome& outcome, std::optional<std::chrono::milliseconds> terminal_object_seen)
    -> run_result;

/**
 * @brief Validate a request against the preconditions this supervisor states.
 *
 * Exposed separately so a caller can refuse a bad request before committing
 * anything durable, and so the rules are testable without spawning.
 * @param request The request to check.
 * @return Nothing, or the first violated precondition.
 */
[[nodiscard]] auto validate(const command_request& request) -> std::expected<void, error>;

/**
 * @brief Run one command to completion, a deadline, or a spawn failure.
 *
 * Blocks the calling thread for the child's lifetime on a loop of its own, so
 * it composes with any threading model without imposing one. The child runs in
 * its OWN process group: a deadline or a cancellation ends the whole group
 * (`SIGTERM`, a bounded grace, then `SIGKILL`), because a command that spawned
 * children of its own would otherwise leave them running after the supervisor
 * reported the command finished.
 * @param request What to run.
 * @return How it ended, or why it could not be supervised.
 */
/**
 * @brief Hooks the supervisor calls at the three fixed points of a launch.
 *
 * The supervisor owns the ORDER; the caller owns what happens at each point.
 * That inversion is deliberate: publishing durable evidence needs the store,
 * and `centurion.exec` must not depend on it to run a process. The sequence —
 * intent committed before any child exists, identity captured the instant one
 * does, outcome recorded once it is reaped — is a property of this supervisor
 * and not of whoever calls it.
 *
 * Every hook is optional. A default-constructed observer makes `run` behave
 * exactly as the single-argument overload.
 */
struct launch_observer {
  /**
   * @brief Called BEFORE anything is forked.
   *
   * This is where an intent record is committed. Returning an error ABORTS the
   * launch and nothing is spawned, which is what makes a missing intent proof
   * that the command never started — the only negative knowledge recovery has
   * (ADR-0045/0046). A supervisor that spawned anyway would destroy it.
   */
  std::function<std::expected<void, std::string>()> before_spawn;

  /**
   * @brief Called immediately after the fork, with the child's pid.
   *
   * Immediately, because attesting a process start reads a marker that only
   * exists while the process does. A failure here does NOT abort: the child is
   * already running, and refusing to acknowledge it would be the one outcome
   * worse than an unattested checkpoint.
   */
  std::function<void(std::int64_t)> after_spawn;

  /** @brief Called once after the child is reaped, with the outcome that will be returned. */
  std::function<void(const command_outcome&)> after_exit;

  /**
   * @brief Called with each chunk of stdout as it arrives, before retention.
   *
   * Every byte the child writes is offered, including any beyond
   * `output_limit_`. Returning `false` asks the supervisor to stop: the group
   * is ended as for a deadline (SIGTERM, grace, SIGKILL) and the outcome is
   * `cancelled`. This is how a caller that recognises a terminal condition in
   * the stream, such as a vendor refusing its credentials, ends the run
   * without waiting for the child's own retries or its deadline.
   */
  std::function<bool(std::string_view)> on_output;

  /**
   * @brief Rewrites stdout before it is retained or staged (task 6591, decision 1152).
   *
   * Called with each stdout chunk, after `on_output` has seen it raw, and
   * returns the bytes to keep in its place; it may hold bytes back (a secret
   * can straddle two reads) and must return them on the final call, made
   * once at end of stream with an empty chunk and `final` true. The retained
   * `standard_output_`, the staged transcript and its digest all describe the
   * rewritten bytes. Absent keeps stdout exactly as the child wrote it.
   */
  std::function<std::string(std::string_view chunk, bool final)> redact_output;

  /**
   * @brief A stop request from the caller: an activity cancelled, a host
   *   shutting down. Honoured within a few milliseconds of being requested,
   *   exactly as `on_output` returning `false` is.
   */
  std::stop_token stop;
};

/**
 * @name What the hooks mean when a launch fails
 *
 * Two failure shapes are worth stating, because each leaves a different and
 * deliberately honest trace:
 *
 *  - **Failing before the fork** — the pipes could not be created, or
 *    `before_spawn` refused. `after_spawn` never runs, so no checkpoint
 *    exists, and the absence IS the proof that nothing started.
 *  - **Failing after the fork** — the child could not `execve`. `after_spawn`
 *    has already run, because a process really was started; it simply never
 *    became the command. `after_exit` does NOT run, because the supervisor
 *    produces no outcome, and the operation is left for reconciliation to
 *    resolve rather than closed with an outcome nobody observed.
 *
 * Reporting a synthesized outcome in the second case was rejected: the child
 * does exit 127, but recording that as the command's result would erase the
 * distinction between "the tool said no" and "we could not run the tool" that
 * ADR-0058 exists to keep.
 * @{
 */
/** @} */

[[nodiscard]] auto run(const command_request& request) -> std::expected<command_outcome, error>;

/**
 * @brief Supervise one command, publishing launch evidence around it.
 * @param request What to run.
 * @param observer Hooks invoked before the fork, after it, and after the reap.
 * @return The outcome, or a classified supervision failure.
 *
 * When `before_spawn` reports an error the result is `invalid_request` and NO
 * process is started — not a spawn failure, because nothing was spawned.
 */
[[nodiscard]] auto run(const command_request& request, const launch_observer& observer) -> std::expected<command_outcome, error>;

} // namespace centurion::exec
