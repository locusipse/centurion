/// @file
/// @brief Controlled Colours activities in isolated vendor guests.
export module centurion.host.colours_live;

import std;
import centurion.engine.store;
import centurion.host.live_terminal;

namespace centurion::host::colours_live {

/// Native clients currently served by the attested Colours launcher.
export enum class client {
  claude_print,      ///< Claude's headless print profile.
  codex_exec,        ///< Codex headless execution.
  codex_interactive, ///< Codex interactive terminal.
};

/// The operator selects only a local socket, the intact guest's full ID and a new evidence directory.
export struct request {
  std::filesystem::path                     socket_;            ///< Unix socket of the local Docker service.
  std::string                               guest_;             ///< Complete ID of the prepared guest.
  std::filesystem::path                     directory_;         ///< New host-owned evidence directory.
  std::shared_ptr<live_terminal::registry>  terminals_{};       ///< Optional authorized host live registry.
  client                                    client_{};          ///< Select the fixed vendor and mode.
  std::optional<std::array<std::string, 2>> parallel_guests_{}; ///< Count and green guest IDs after the red guest.
  bool                                      all_tasks_{};       ///< Run all three frozen tasks in a Codex profile.
};

/// Runs the selected Colours acceptance in its dedicated guest.
/// @param invocation The local guest and evidence binding.
/// @return The settled run, or a fixed message if the host could not establish it.
export auto run(request const& invocation) -> std::expected<engine::store::workflow_run, std::string>;

} // namespace centurion::host::colours_live
