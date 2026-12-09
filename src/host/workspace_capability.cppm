/// @file
/// @brief The `workspace.changes` capability (ADR-0089 section 7): adapts the engine's call context to the snapshot reader,
/// admits a call by the provenance of its definitions, and validates it against its grant. Read-only.
export module centurion.host.workspace_capability;

import std;
import centurion.engine.capability;
import centurion.host.agent_run;

namespace centurion::host::workspace_capability {

/// Builds the `workspace.changes` v1 capability. A call reads the worktree of the call's root run; it never creates one.
/// It defaults to `run_again`, because a read repeats safely. It blocks a worker of the capability's own small pool until
/// git ends, so the engine's Lua executor is never blocked.
/// @param settings The agent runner's host settings: its worktrees root and `git`, so both name one directory.
/// @return The capability.
export [[nodiscard]] auto make(agent_run::options settings = {}) -> std::shared_ptr<engine::capability::capability>;

} // namespace centurion::host::workspace_capability
