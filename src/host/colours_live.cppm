/// @file
/// @brief Controlled headless Colours activities in isolated vendor guests.
export module centurion.host.colours_live;

import std;
import centurion.engine.store;
import centurion.host.live_terminal;

namespace centurion::host::colours_live {

/// The operator selects only a local socket, the intact guest's full ID and a new evidence directory.
export struct request {
  std::filesystem::path                    socket_;            ///< Unix socket of the local Docker service.
  std::string                              guest_;             ///< Complete ID of the prepared guest.
  std::filesystem::path                    directory_;         ///< New host-owned evidence directory.
  std::shared_ptr<live_terminal::registry> terminals_{};       ///< Optional authorized host live registry.
  bool                                     codex_exec_{};      ///< Select the Codex exec guest and profile.
  bool                                     codex_all_tasks_{}; ///< Run all three frozen tasks in the Codex exec profile.
};

/// Runs the selected headless Colours acceptance in its dedicated guest.
/// @param invocation The local guest and evidence binding.
/// @return The settled run, or a fixed message if the host could not establish it.
export auto run(request const& invocation) -> std::expected<engine::store::workflow_run, std::string>;

} // namespace centurion::host::colours_live
