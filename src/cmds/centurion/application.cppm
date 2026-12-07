/// @file
/// @brief Assembles the `centurion` command tree: the engine's command families over Centurion's runtime options,
/// plus `version` and `run watch`.
///
/// The engine's families (`db`, `bundle`, `script`, `run`, `interaction`, `serve`; engine ADR-0025 and its
/// docs/cli.md) run with Centurion's activities registered, so a Lua loop that calls them runs from this binary. The
/// database is `--database`, else `$CENTURION_DATABASE`, else `centurion.db`.
export module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.runtime;

namespace centurion::cmd::centurion {

/// Centurion's defaults for the engine's global options.
export inline engine::commands::global_defaults const defaults{
    .database_variable_ = "CENTURION_DATABASE", .database_file_ = "centurion.db", .principal_ = "local"};

/// Returns Centurion's release version.
/// @return `major.minor.patch`, from the top-level `project(VERSION)`.
export [[nodiscard]] auto version() -> std::string_view;

/// Displays the daemon's run snapshot and ordered events through completion.
/// @param args The run identifier.
/// @param invocation The database, principal and output streams.
/// @return The run outcome or the connection failure.
auto watch(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Builds the command tree.
/// @param base The runtime composition every command starts from: Centurion's activity registry and worker identity
///             (`centurion::host::runtime_options`). `--database` replaces its database.
/// @return The application, or the first registration failure.
export [[nodiscard]] auto make_application(engine::runtime::runtime_options const& base)
    -> std::expected<engine::cli::application, std::string>;

} // namespace centurion::cmd::centurion
