/// @file
/// @brief The `workspace.take` capability: brings the work an isolated agent call kept into the root run's shared worktree.
///
/// A call is admitted by the provenance of its definitions (an installed bundle only) and validated against its grant. The
/// host takes the id of the isolated call and nothing else: the kept work and the base it began from are what the root's own
/// store names, and the merge is made there (`agent_run::take`). A merge that conflicts changes nothing and fails the call
/// `take_conflict`, with the paths in its message.
export module centurion.capabilities.workspace_take;

import std;
import centurion.capability;
import centurion.capabilities.agent_run;
import centurion.capabilities.store_capability;

namespace centurion::capabilities::workspace_take {

/// The capability a bundle is granted to call `centurion.take@1`.
export inline constexpr std::string_view capability_name = "workspace.take";
/// The implementation label recorded with every call.
export inline constexpr std::string_view implementation = "workspace.take/git@1";
/// Bytes of a conflict's message, at most.
export inline constexpr std::size_t max_message_bytes = 2'048;

/// The canonical (minified) input schema of `centurion.take@1`. Its SHA-256 is the descriptor's input digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto input_schema_json() -> std::string_view;
/// The canonical result schema.
/// @return The schema's canonical text.
export [[nodiscard]] auto result_schema_json() -> std::string_view;
/// The lowercase SHA-256 of `input_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto input_schema_sha256() -> std::string;
/// The lowercase SHA-256 of `result_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto result_schema_sha256() -> std::string;

/// Validates one call's input: exactly `{activity_id}`, the lowercase UUID of the isolated call whose kept work is taken.
/// @param input_json The activity's input object.
/// @return The id, or a fixed reason that never repeats the caller's text.
export [[nodiscard]] auto validate_input(std::string_view input_json) -> std::expected<std::string, std::string>;

/// The text of a conflict's refusal: the call, how many paths conflict and as many of them as fit in
/// `max_message_bytes`, cut with `...`. A path with bytes that are not UTF-8 or that are control characters is shown with a
/// replacement character or `?`.
/// @param kept_activity_id The isolated call's id.
/// @param paths The conflicting paths, as git named them.
/// @return The message, at most `max_message_bytes` long.
export [[nodiscard]] auto conflict_message(std::string_view kept_activity_id, std::vector<std::string> const& paths)
    -> std::string;

/// Builds the `workspace.take` v1 capability. A call merges the kept work of one isolated call of its root run into the root's
/// shared worktree, under the root's lock, and returns `{outcome, kept_commit, base_commit, state_commit, files}`, `outcome`
/// being `taken` or `unchanged` (the worktree already holds the work). It records the take as a state of the worktree in
/// Centurion's store, as a shared agent call does. It defaults to `run_again`: the same take again finds the work there. It
/// blocks a worker of the capability's own small pool until git ends, so the engine's Lua executor is never blocked.
///
/// A take that cannot be made fails the call and changes nothing: `take_admission_refused`, `invalid_input`,
/// `take_nothing_kept`, `take_worktree_busy`, `take_conflict`, `take_worktree_changed` or `take_failed`.
/// @param settings The agent runner's host settings: its worktrees root, its states root and `git`, so the take and the agent
///        runner name one directory.
/// @param store The store's file and the engine database's identity, as `store.put` takes them.
/// @return The capability.
export [[nodiscard]] auto make(agent_run::options settings = {}, store_capability::options store = {})
    -> std::shared_ptr<capability::declared_capability>;

} // namespace centurion::capabilities::workspace_take
