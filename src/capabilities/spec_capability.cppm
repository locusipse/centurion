/// @file
/// @brief The `store.document` capability: adapts the engine's call context to the spec version read and
/// the stored comment batch, admits a call by the provenance of its definitions, and validates it against its grant. A
/// `version` call writes the version and its answers to Centurion's store before it completes.
export module centurion.capabilities.spec_capability;

import std;
import centurion.capability;
import centurion.capabilities.agent_run;
import centurion.capabilities.store_capability;

namespace centurion::capabilities::spec_capability {

/// Builds the `store.document` v1 capability. A `version` call reads one file of the worktree of the call's root run and
/// records it in Centurion's store under the root run and the calling run (the conductor), in one transaction with the answers
/// it carries, and completes after the commit; it never creates a worktree. A `batch` call returns a comment batch of the
/// caller's own root and conductor from the store, and reads nothing else. It defaults to `run_again`: the same version again
/// is a no-op, so a retry after the commit is safe, and a spec file that changed since is a `record_conflict`. A call blocks a
/// worker of the capability's own small pool until git and the store end, so the engine's Lua executor is never blocked.
/// @param settings The agent runner's host settings: its worktrees root and `git`, so the capability and `agent.run` name one
///        directory.
/// @param store Where the versions are written and the batches read, and the test probe. The file comes from the host, never
///        from a call's input or grant. An empty file disables the store: a call ends `store_unavailable`.
/// @return The capability.
export [[nodiscard]] auto make(agent_run::options settings = {}, store_capability::options store = {})
    -> std::shared_ptr<capability::declared_capability>;

} // namespace centurion::capabilities::spec_capability
