/// @file
/// @brief Resuming a run from an earlier run's calls: a wrapper around `agent.run`, `turn.call` and `workspace.take` that answers a call from the
/// earlier run's recorded result when the call is unchanged.
///
/// A start that names a run to resume from (`delivery start --resume RUN`) stores it with its other choices; the wrapper reads
/// it for the call's root run. For each call it applies the start's models, runs the capability's admission and grant checks
/// first, then looks for a call of RUN's tree at the same position (the calling activity's command key and the call's place in
/// its attempt, prefixed up the run tree by each group's command key and the item key of the child) whose canonical input
/// digest is the same, which finished `completed` with a recorded output that is the value the activity got. The first call
/// that finds none ends the prefix: every later position runs live, except the other items of the group the miss is in. A reused
/// call returns the recorded result and writes a `model_calls` row with `implementation = reuse`, cost 0 and the source run and
/// activity. A take (`workspace.take`) answered from the earlier run writes no `model_calls` row: the worktree state it set,
/// which names the call that answered it, is its record. A take that changed nothing left its worktree's own state and is
/// answered the same way. Why a call was not reused is written as a resume note.
///
/// The resumed root's worktree is made from the state RUN's store holds after the last reused call, when the first live agent
/// call needs it.
export module centurion.host.resume;

import std;
import centurion.engine.capability;
import centurion.engine.runtime;
import centurion.capabilities.agent_run;

namespace centurion::host::resume {

/// What the wrapper reads and where it writes.
export struct configuration {
  std::filesystem::path                engine_database_; ///< The engine database the host serves.
  std::optional<std::filesystem::path> store_file_;      ///< Centurion's store; none when the host has none.
  std::string                          identity_;        ///< The engine database's identity, as `store::identity_of` names it.
  capabilities::agent_run::options     agent_;           ///< The agent runner's settings: where the worktrees are, and `git`.
};

/// Wraps the `agent.run`, `turn.call` and `workspace.take` capabilities of @p options so that a run's start choices apply: the
/// models it chose replace its script's, and a run it resumes from answers the calls that are unchanged. Other capabilities are
/// left as they are, and so is a call of a run that chose neither.
/// @param options The runtime options whose capabilities are wrapped.
/// @param settings Where the engine database, the store and the worktrees are.
/// @return Nothing, or the refusal that names a capability to wrap which declares no admission.
export auto install(engine::runtime::runtime_options& options, configuration settings) -> std::expected<void, std::string>;

} // namespace centurion::host::resume
