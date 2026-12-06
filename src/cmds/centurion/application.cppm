/// @file
/// @brief Assembles the `centurion` command tree.
///
/// For now it has one command, `version`. The engine's run, bundle and script commands join it once the engine
/// offers them to consumer binaries; see docs/engine.md.
export module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;

namespace centurion::cmd::centurion {

/// Returns Centurion's release version.
/// @return `major.minor.patch`, from the top-level `project(VERSION)`.
export [[nodiscard]] auto version() -> std::string_view;

/// Builds the command tree.
/// @return The application, or the first registration failure.
export [[nodiscard]] auto make_application() -> std::expected<engine::cli::application, std::string>;

} // namespace centurion::cmd::centurion
