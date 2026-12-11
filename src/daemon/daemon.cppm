/// @file
/// @brief `centuriond`'s composition (ADR-0100): the engine's daemon over Centurion's activities, with Centurion's store
/// migrated before the lock and the direct answer and signal withheld from socket callers.
///
/// One composition serves both `centuriond` and its alias `centurion serve`, so the two report the same `welcome.server`,
/// serve the same contracts and list the same operations. A client of the `centurion` binary that starts a daemon on
/// demand (engine ADR-0026, `--daemon auto`) starts `centuriond` with these defaults and joins it only when both agree.
export module centurion.daemon;

import std;
import centurion.engine.async;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.transport;

namespace centurion::daemon {

/// The daemon's program name, which the `centurion` binary's `--daemon auto` starts (ADR-0100 section 4).
export inline constexpr std::string_view program = "centuriond";

/// The environment variable that names the daemon's program in place of `centuriond` beside the running binary.
export inline constexpr std::string_view program_variable = "CENTURIOND";

/// The cooldown of a daemon a client starts on demand: five minutes, the one Centurion's owner chose (ADR-0026,
/// Consequences; ADR-0100 section 3).
export inline constexpr std::chrono::milliseconds on_demand_idle_exit{std::chrono::minutes{5}};

/// Returns the name and version a Centurion daemon reports in `welcome.server`, and what a client started from the
/// `centurion` binary requires of the daemon it joins.
/// @return `centurion <version>`.
export [[nodiscard]] auto server_name() -> std::string;

/// Returns Centurion's defaults for the engine's global options, the same for `centurion` and `centuriond`: the database
/// `$CENTURION_DATABASE`, else `centurion.db`, as principal `local`; the daemon command `$CENTURIOND`, else `centuriond`
/// (looked up beside the running binary, then on `PATH`); the on-demand cooldown; and `server_name`.
/// @return The defaults.
export [[nodiscard]] auto global_defaults() -> engine::commands::global_defaults;

/// The engine database a command line selects, resolved as the engine resolves it for `bind`: `--database X` or
/// `--database=X` among the words (the last before any `--`), else `$CENTURION_DATABASE` when it is not empty, else
/// `centurion.db`. The runtime options are built before the command line is parsed, so the store's file is derived from
/// this.
/// @param argv The arguments, including the program name.
/// @return The database path as given.
export [[nodiscard]] auto resolve_database(std::span<char const* const> argv) -> std::string;

/// The activities, runtime options and the executor they run on, as one Centurion process composes them: the registry
/// of Centurion's activities (agent, workspace, store, store-read, store-document), the runtime options over that
/// registry for one database, and the process capabilities with the root run's worktree grant (ADR-0087, ADR-0091).
/// Members are destroyed in reverse order, so the executor outlives the registry and every runtime opened from the
/// options.
export struct composition {
  std::unique_ptr<engine::async::thread_executor> executor_;   ///< Where the activities' attempts run.
  std::shared_ptr<engine::extension::registry>    extensions_; ///< Centurion's activities, registered and authorized.
  engine::runtime::runtime_options                options_;    ///< The base every command opens its runtime from.
};

/// Composes Centurion for @p database, the one composition `centurion` and `centuriond` share.
/// @param database The engine database the command line selects (`resolve_database`), or `:memory:`.
/// @return The composition, or the first registration's error.
export [[nodiscard]] auto compose(std::filesystem::path const& database) -> std::expected<composition, std::string>;

/// The operations Centurion serves on its daemon (engine ADR-0098), beside the engine's. None yet: the `centurion.*`
/// operations arrive with ADR-0101 and ADR-0102.
/// @return The operations.
export [[nodiscard]] auto operations() -> std::vector<engine::transport::consumer_operation>;

/// The server options a Centurion daemon serves with before the command line's own: `interaction.answer` and
/// `run.signal` withheld from every socket caller (engine ADR-0099), Centurion's `operations`, and `server_name`.
/// @return The options.
export [[nodiscard]] auto serve_options() -> engine::transport::serve_options;

/// Adds `serve`, `serve status` and `serve stop` over @p base. `serve` migrates Centurion's store, then takes the daemon
/// lock, recovers, and serves `serve_options` until interrupted, stopped with `daemon.stop`, or idle for `--idle-exit`
/// (engine ADR-0026). A store it cannot migrate (written by a newer Centurion, or of another engine database) exits 2
/// before the lock is taken. `serve status` and `serve stop` reach the daemon that serves the database, as the engine's do.
/// @param application The application; declare the global options first, with @p defaults.
/// @param base The composition every invocation starts from.
/// @param defaults The binary's defaults (`global_defaults`).
/// @return Success, or the first registration failure.
export [[nodiscard]] auto add_serve_commands(engine::cli::application& application, engine::runtime::runtime_options const& base,
                                             engine::commands::global_defaults const& defaults)
    -> std::expected<void, std::string>;

/// Builds `centuriond`'s command tree: the global options and the `serve` commands.
/// @param base The composition every invocation starts from.
/// @return The application, or the first registration failure.
export [[nodiscard]] auto make_application(engine::runtime::runtime_options const& base)
    -> std::expected<engine::cli::application, std::string>;

/// Returns `centuriond`'s arguments with `serve` in place: a command line whose first word after its global options is not
/// `serve`, such as the one a client that starts the daemon on demand gives (`centuriond --database X --idle-exit
/// 300000ms`), gets `serve` there. One that already says `serve` (`serve`, `serve status`, `serve stop`) is returned as it is.
/// @param argv The arguments, including the program name.
/// @return The arguments to run.
export [[nodiscard]] auto serve_arguments(std::span<char const* const> argv) -> std::vector<std::string>;

} // namespace centurion::daemon
