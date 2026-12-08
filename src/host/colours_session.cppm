/// @file
/// @brief The frozen Colours workflow and its four session profile identities.
export module centurion.host.colours_session;

import std;
import centurion.engine.capability;
import centurion.engine.store;
import centurion.host.live_terminal;

namespace centurion::host::colours_session {

/// The four named Colours acceptance profiles.
export enum class profile {
  codex_interactive,  ///< The Codex terminal interface.
  claude_interactive, ///< The Claude Code terminal interface.
  codex_exec,         ///< Codex in exec mode.
  claude_print,       ///< Claude Code in print mode.
};

/// Runs the frozen Colours workflow in a new private directory, using a native session capability.
/// @param directory New absolute directory for workflow evidence and the private database.
/// @param selected The fixed vendor and mode.
/// @param implementation The host's configured session.run capability.
/// @param terminals Optional private registry to expose for the lifetime of the run.
/// @param three_way Use the independent red, count and green fan-out.
/// @param first_task_only Run only the first fixed worker for live qualification.
/// @return The settled run, or why the host could not establish a result.
export [[nodiscard]] auto run(std::filesystem::path const& directory, profile selected,
                              std::shared_ptr<engine::capability::capability> implementation,
                              std::shared_ptr<live_terminal::registry> terminals = {}, bool first_task_only = false,
                              bool three_way = false) -> std::expected<engine::store::workflow_run, std::string>;

} // namespace centurion::host::colours_session
