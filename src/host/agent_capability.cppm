/// @file
/// @brief The `agent.run` capability (ADR-0085 sections 3, 5 and 9): adapts the engine's call context to the agent
/// runner's scope, admits a call by the provenance of its definitions, validates it against its grant, and returns the
/// bounded result as both the value and the record.
export module centurion.host.agent_capability;

import std;
import centurion.engine.capability;
import centurion.host.agent_run;
import centurion.host.store_capability;

namespace centurion::host::agent_capability {

/// Builds the `agent.run` capability, contract version 2: it serves `centurion.agent@1` and `centurion.agent@2`, telling
/// them apart by the `contract` key the version 2 activity adds (ADR-0106 section 1). Its calls default to `once`, so a retry
/// returns the recorded call and an unclear one is never launched again. A call blocks a worker of the capability's own small
/// pool until the vendor's call ends, so the engine's Lua executor is never blocked.
///
/// A Codex call is recorded in Centurion's store (ADR-0106 section 6): a row when it launches and its tokens when it ends,
/// keyed by root run, calling run, activity and attempt. When the grant sets `max_run_tokens.codex`, the tokens of the
/// root run tree's finished Codex calls are summed before each Codex launch and the call is refused
/// (`agent_input_refused`) once the sum has reached the ceiling; a grant with a ceiling and no store is refused the same
/// way, since the ceiling could not be kept. Without a ceiling and without a store a Codex call runs unrecorded.
/// @param settings Host settings for the runner: the `claude` and `codex` paths and the worktrees and evidence roots.
/// @param store Centurion's store file and identity; empty when the host has none.
/// @return The capability.
export [[nodiscard]] auto make(agent_run::options settings = {}, store_capability::options store = {})
    -> std::shared_ptr<engine::capability::capability>;

} // namespace centurion::host::agent_capability
