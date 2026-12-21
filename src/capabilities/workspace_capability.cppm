/// @file
/// @brief The `workspace.changes` capability: adapts the engine's call context to the snapshot
/// reader, admits a call by the provenance of its definitions, and validates it against its grant. It reads the worktree and
/// writes nothing in it; a successful snapshot is recorded in Centurion's store, and that row is the record.
export module centurion.capabilities.workspace_capability;

import std;
import centurion.capability;
import centurion.capabilities.agent_run;
import centurion.capabilities.store_capability;

namespace centurion::capabilities::workspace_capability {

/// Builds the `workspace.changes` v1 capability. A call reads the worktree of the call's root run; it never creates one.
/// It defaults to `run_again`, because a read repeats safely. It blocks a worker of the capability's own small pool until
/// git ends, so the engine's Lua executor is never blocked.
///
/// A snapshot call (`{label, key}`) is recorded in Centurion's store under the root run, the calling run and the key, and
/// only when the snapshot succeeded: `no_worktree`, `git_failed` and a branch probe write nothing. The first write wins:
/// a call under a key that holds a snapshot returns that snapshot and reads no git. The result is the snapshot itself; the
/// effect log records a reference, `{record, key, sha256}`, and the store is the record. A store that cannot be opened or
/// written fails the call `store_unavailable`, and one that belongs to another engine database `store_mismatch`.
/// @param settings The agent runner's host settings: its worktrees root and `git`, so both name one directory.
/// @param store The store's file, the engine database's identity and the test probe, as `store.put` takes them.
/// @return The capability.
export [[nodiscard]] auto make(agent_run::options settings = {}, store_capability::options store = {})
    -> std::shared_ptr<capability::declared_capability>;

} // namespace centurion::capabilities::workspace_capability
