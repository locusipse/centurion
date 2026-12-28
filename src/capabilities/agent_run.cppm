/// @file
/// @brief Runs one headless Claude Code call of the agent activity in the run tree's worktree.
///
/// The runner takes an explicit `scope` instead of an engine `capability_context`, so it needs nothing from the engine
/// that is not pinned today. The capability that adapts the context to the scope comes in a later step. On a build
/// without `CENTURION_IMPULSOR_SESSION` the runner is a stub that always reports `launch_failure`.
export module centurion.capabilities.agent_run;

import std;
import centurion.capabilities.agent_contract;
import centurion.capabilities.call_processes;
import centurion.capabilities.codex_cost;
import centurion.capabilities.session_stdout;
import centurion.pool_lease;

namespace centurion::capabilities::agent_run {

/// Who is calling, as the engine reports it for one attempt.
export struct scope {
  std::string root_run_id_; ///< The root of the run tree, a UUID. One worktree belongs to it.
  std::string run_id_;      ///< The calling run, a path-safe id. Names the evidence directory.
  std::string activity_id_; ///< The calling activity, a path-safe id. Names the cast.
  std::string origin_;      ///< Origin of the calling definition. Only "file" (an installed bundle) is admitted.
  std::chrono::steady_clock::time_point deadline_{std::chrono::steady_clock::time_point::max()}; ///< The attempt deadline.
  std::stop_token                       stop_{};                                                 ///< Cancels the call.
  std::function<void()> launching_{}; ///< Called once, right before the agent's process starts; never for a call refused earlier.
  /// Variables of this call alone, added to the vendor program's: what the step holds of the host's pools. Kept apart
  /// from the settings' variables, which name what is asked of an installation once.
  std::vector<std::pair<std::string, std::string>> environment_{};
};

/// Host-owned settings. An empty path means "resolve from the environment".
export struct options {
  std::filesystem::path claude_{};         ///< Absolute `claude`; else CENTURION_CLAUDE, else `PATH`.
  std::filesystem::path codex_{};          ///< Absolute `codex`; else CENTURION_CODEX, else `PATH`.
  std::filesystem::path git_{};            ///< Absolute `git`; else /usr/bin/git.
  std::filesystem::path worktrees_root_{}; ///< Absolute; else CENTURION_WORKTREES, else $HOME/.local/state/centurion/worktrees.
  std::filesystem::path evidence_root_{};  ///< Absolute; else `evidence` beside the worktrees root.
  std::vector<std::pair<std::string, std::string>> environment_{}; ///< Extra child variables, for tests.
  /// Claude Code's temporary trees, whose directories a call with commands may not write; empty
  /// means `/tmp/claude-<uid>` and `/private/tmp/claude-<uid>`. For tests.
  std::vector<std::filesystem::path> claude_temp_roots_{};
  /// The absolute `centurion-call-anchor` that starts each call's vendor program, so that every process of the call is named
  /// through it; else CENTURION_CALL_ANCHOR, else the one beside the running program. One that is not there makes the call watch
  /// its descendants instead, and say so in its log.
  std::filesystem::path call_anchor_{};
  /// For a test: the mark every call's processes are named by, instead of the one the system allows.
  std::optional<call_processes::mark> mark_{};
  /// Sends the signal that ends a process of a call when the call ends; absent, SIGKILL. A test passes one that checks the
  /// process is one it started before it signals.
  std::function<bool(int)> end_process_{};
  /// Replaces the process id of a call's leader as it was read; a test passes one that returns nothing, as a failed read
  /// does. Absent, the id is used as read.
  std::function<std::optional<int>(std::optional<int>)> leader_{};
  /// What `config.toml` says about Codex cost: rates that replace or add to the pinned table, and the sign-in when it need not be
  /// asked.
  codex_cost::settings codex_cost_{};
  /// Called by a take after it has recorded the root's worktree and merged, and before it sets the worktree: a test changes the
  /// worktree here, as a call that shares it would. Absent in production.
  std::function<void()> before_take_restore_{};
  /// What a call's commands get to take part in the host's pools (`pool_lease::step`), by its activity. The capability
  /// asks it, not the runner. None adds nothing.
  pool_lease::provider pools_{};
};

/// A refusal before anything ran. It is an activity failure, not a result.
export struct refusal {
  std::string code_;   ///< `agent_admission_refused`, or `agent_input_refused` past the grant's isolated worktrees.
  std::string reason_; ///< Fixed host text.
};

/// Runs one call. It blocks until the call ends: the capability calls it on a dedicated thread so that the Lua home
/// executor is never blocked. Admission (origin "file") is checked first; then the vendor's executable is resolved and
/// its version checked, the run tree's worktree is created or verified under a file lock, and one call runs in it
/// through `session_process::run` with an explicit environment, a 32 KiB cast and a deadline of the smaller of the
/// call's and the scope's. A Claude call is one `claude -p` with a 1 MiB stdout bound, parsed by
/// `agent_contract::parse`. A version 2 Claude call with commands (`agent.run/claude-headless@2`) reads
/// `stream-json` with an 8 MiB bound, parsed by `agent_contract::parse_claude_stream`, runs with its own `TMPDIR`, the
/// cache variables under it and `BASH_DEFAULT_TIMEOUT_MS` and `BASH_MAX_TIMEOUT_MS` set to the call's per-command
/// timeout, and keeps its stream as `<evidence>/<run_id>/<activity_id>.jsonl` (mode 0600). A Codex call is
/// one `codex exec --json` with the argv of `agent_contract::codex_argv`, an 8 MiB stream bound, the schema in a 0600 file beside
/// the evidence, a per-call `TMPDIR` with the common cache variables under it, and `CODEX_HOME` only when
/// Centurion's own environment sets it; its stream is kept as `<evidence>/<run_id>/<activity_id>.jsonl` (mode 0600) and parsed by
/// `agent_contract::parse_codex`. A version 3 call with `isolation` runs instead in a worktree of its own,
/// `<worktrees>/<root_run_id>.calls/<activity_id>` (both ids UUIDs), cut under the root's lock from a commit of the
/// root worktree's current state (tracked changes and untracked files that are not ignored, recorded through a private
/// index with a fixed author and date); a root that has made the grant's `isolated_worktrees` is refused
/// `agent_input_refused`, and an existing path is `worktree_failed`. After a call in the root's shared worktree that completed,
/// the worktree's state is recorded in the root's store under the root's lock and named by `state_commit_` and
/// `state_store_` of the result's workspace. Once the call ends, whatever its outcome, an
/// unchanged worktree is removed, and a changed one is kept, its state committed and
/// `refs/centurion/calls/<root_run_id>/<activity_id>` pointed at the commit. Every other end is a result with an
/// outcome, never a refusal.
/// @param where The caller's identity and the cancellation token.
/// @param call A call validated against `granted`.
/// @param granted The validated grant limits.
/// @param settings Host settings.
/// @return The result (not yet encoded), or a refusal when the origin is not admitted or the isolated worktrees are used.
export [[nodiscard]] auto run(scope const& where, agent_contract::input const& call, agent_contract::limits const& granted,
                              options const& settings) -> std::expected<agent_contract::result, refusal>;

/// What one model turn's run reports besides the vendor's result.
export struct turn_run {
  agent_contract::result     result_;            ///< The vendor's result, parsed as an agent call's.
  std::optional<std::string> backend_version_{}; ///< The CLI's version line.
  std::uint64_t              latency_ms_{0};     ///< Wall time from launch to end.
};

/// Runs one model turn of `centurion.turn@1`: the vendor's CLI with no tool of its own, in an empty
/// private directory made for the call under the host's TMPDIR and removed after it, never in a worktree. A Claude turn is
/// one `claude -p --output-format stream-json --verbose --include-partial-messages` with `--tools ""`, parsed by
/// `agent_contract::parse_claude_stream`; a Codex turn is one `codex exec --json` in the `read-only` sandbox
/// with a private `CODEX_HOME`, its schema in a 0600 file, parsed by `agent_contract::parse_codex`, its stream kept as an agent
/// call's is. Both keep their stderr in the evidence directory. While the turn runs, its stdout is read a line at a time by the
/// vendor's stream reader, and @p on_progress is given what the stream shows at most once a second, when a line has arrived since
/// it was last given, within a second of that line. A Claude turn also asks for
/// `--include-partial-messages`, so its text and reply arrive as they are written.
/// @param where The caller's identity and the cancellation token.
/// @param call The agent runner's input from `turn_contract::agent_input`: no tools, no commands.
/// @param settings Host settings.
/// @param on_progress Receives the turn's progress on the calling thread; may be empty. It must not throw.
/// @return The run, or a refusal when the origin is not admitted.
export [[nodiscard]] auto run_turn(scope const& where, agent_contract::input const& call, options const& settings,
                                   std::function<void(session_stdout::live_progress const&)> const& on_progress = {})
    -> std::expected<turn_run, refusal>;

/// Where the worktree of a run tree is, or would be made: the worktrees root of @p settings (else CENTURION_WORKTREES, else
/// `$HOME/.local/state/centurion/worktrees`) and the root run id. It checks nothing on disk. The read-only
/// `workspace.changes` capability uses it, so both name one directory.
/// @param root_run_id The root run's UUID.
/// @param settings Host settings.
/// @return The absolute path, or nothing when the id is not a UUID or no absolute root is known.
export [[nodiscard]] auto worktree_path(std::string_view root_run_id, options const& settings)
    -> std::optional<std::filesystem::path>;

/// A state an earlier run's store keeps, that a resumed run's worktree is to be set to.
export struct source_state {
  std::filesystem::path store_;          ///< The earlier run's store, which is only read.
  std::string           state_ref_{};    ///< The ref in it that names the state; empty when the worktree is not set.
  std::string           state_commit_{}; ///< The state the ref names.
  std::string           kept_ref_{}; ///< An isolated call's kept ref in it, to copy into this run's store under the same name.
  /// Where the earlier run recorded this state among its own, 0 when the state is not one of a shared call. `advance` keeps the
  /// largest one it has set for the root, in a file under the root's lock: a state with a lower place than one already set
  /// leaves the worktree as it is, whichever process asks, and this call's state ref names the worktree's state.
  std::uint64_t source_sequence_{};
};

/// What `advance` made of a resumed run's worktree.
export struct advanced {
  std::string           base_commit_;  ///< The commit the worktree stands at.
  std::string           state_commit_; ///< The state it was set to; empty when none was asked for.
  std::uint64_t         sequence_{};   ///< Where that state stands among this run's states, given under the root's lock.
  std::filesystem::path store_;        ///< The root run's own store.
  std::filesystem::path worktree_;     ///< The root's worktree.
};

/// Why a resumed run's worktree could not be advanced.
export enum class advance_failure {
  base_missing,   ///< The repository no longer has the commit the earlier run's worktree started from.
  source_missing, ///< The earlier run's store, or the state or the ref in it, is gone.
  conflict,       ///< The worktree holds changes the state cannot replace: a call of the run is changing it.
  failed          ///< Anything else: the lock, the repository, the store or git.
};

/// A failure of `advance`.
export struct advance_error {
  advance_failure kind_{advance_failure::failed}; ///< What failed.
  std::string     detail_;                        ///< Text for people.
};

/// Brings the root run's worktree to what a resumed run needs, under the root's lock, as a call that runs there does: the
/// same checks of the ids and the repository, and the worktrees folder made private. The worktree is made when it is not
/// there, at @p base, or at the repository's `HEAD` when @p base is empty. When @p source is given, the state and the kept ref
/// it names are copied from the earlier run's store into the root's own, and the state replaces the files of the worktree:
/// the worktree's tracked changes and untracked files become the state's, whatever state the worktree was last set to or
/// recorded in. The repository's own index is never touched and the repository gains no ref. The state is also recorded
/// under `refs/centurion/states/<activity>` in the root's store, as a call's own state is.
/// @param where The calling activity of the call that needs the worktree.
/// @param granted The grant of the call.
/// @param settings Host settings.
/// @param base The commit to cut a new worktree from, or empty for `HEAD`.
/// @param source What to copy and set the worktree to, when a reused call stands for it.
/// @return What the worktree is, or why it could not be advanced.
export [[nodiscard]] auto advance(scope const& where, agent_contract::limits const& granted, options const& settings,
                                  std::string_view base, std::optional<source_state> const& source)
    -> std::expected<advanced, advance_error>;

/// How a take ended when it found work to bring in or nothing to change.
export enum class take_outcome {
  taken,    ///< The kept work is now in the root's worktree.
  unchanged ///< The root's worktree already holds it: a take made again, or work the worktree already had.
};

/// What a take made.
export struct take_result {
  take_outcome          outcome_{take_outcome::taken}; ///< How it ended.
  std::string           kept_commit_;                  ///< The state the isolated call kept.
  std::string           base_commit_;                  ///< The state the isolated call's worktree was set to when it began.
  std::string           state_commit_;  ///< The state the root's worktree is in: the merge, or its own when unchanged.
  std::size_t           files_{};       ///< How many paths the take changed in the root's worktree.
  std::string           worktree_base_; ///< The commit the root's worktree is cut from.
  std::filesystem::path store_;         ///< The root run's own store.
  std::uint64_t         sequence_{};    ///< The place of the state among the root's states.
};

/// Why a take did nothing.
export enum class take_failure_kind {
  nothing_kept,     ///< The id names no kept work of this root: a call that changed nothing, another root's call, or none.
  worktree_busy,    ///< A process of an earlier call of the root may still write the worktree, so it is not recorded or set.
  conflict,         ///< The kept work and the root's worktree changed the same paths in ways that do not merge.
  worktree_changed, ///< The worktree changed, on a path the take changes, after the take recorded it.
  failed            ///< Anything else: the origin, the lock, the repository, the store or git.
};

/// A take that did nothing. The root's worktree, the kept work and the repository are as they were.
export struct take_failure {
  take_failure_kind        kind_{take_failure_kind::failed}; ///< What failed.
  std::string              detail_;                          ///< Text for people, never a path of the worktree.
  std::vector<std::string> conflicts_;                       ///< The paths in conflict, for a conflict.
};

/// Brings the work an isolated call kept into the root run's shared worktree, under the root's lock, in the root's own store and
/// nowhere else: the repository gains no object and no ref, and the kept worktree is not read. The host takes nothing from the
/// caller but the id: the kept state is the commit `refs/centurion/calls/<id>` names in the root's store, and its parent is the
/// state the isolated call began from. The worktree is recorded as a state, merged three ways with the kept state over that base
/// (no attribute file is read, so no merge driver runs), and set to the merge; its own index is never touched. A merge that
/// conflicts changes nothing. The merge commit has the worktree's state and the kept state as parents, with the fixed author and
/// date of every state, and is named by `refs/centurion/states/<this call's activity>` and `refs/centurion/worktree`. Work the
/// worktree already holds is `unchanged`: nothing is written to the worktree, and its own state is the take's. A take that fails
/// changes nothing but the place it took.
/// @param where The take's identity: its root run, which owns the worktree, and its activity.
/// @param repository The granted repository the root's worktree is cut from.
/// @param settings Host settings.
/// @param kept_activity_id The activity id of the isolated call, a UUID.
/// @return What the take made, or why it did nothing.
export [[nodiscard]] auto take(scope const& where, std::filesystem::path const& repository, options const& settings,
                               std::string_view kept_activity_id) -> std::expected<take_result, take_failure>;

/// Reads the version `codex --version` prints.
/// @param text Such as "codex-cli 0.175.0".
/// @return True when it names `codex-cli` and a version at least `agent_contract::minimum_codex_version`.
export [[nodiscard]] auto codex_version_ok(std::string_view text) -> bool;

/// Compares dotted version numbers.
/// @param text A version such as "2.1.339" or "2.1.339 (Claude Code)"; only the leading `N.N.N` is read.
/// @param minimum A `N.N.N` string.
/// @return True when `text` starts with a version at least `minimum`.
export [[nodiscard]] auto version_at_least(std::string_view text, std::string_view minimum) -> bool;

} // namespace centurion::capabilities::agent_run
