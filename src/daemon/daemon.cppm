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
import centurion.engine.wire;
import centurion.store;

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

/// The read operation that answers the caller's own actor and its grants (ADR-0101 section 3): `{}` to `{"actor": ...}`.
export inline constexpr std::string_view actor_grants_operation = "centurion.actor.grants";
/// The read operation that lists every actor and its grants (ADR-0101 section 5): `{}` to `{"actors": [...]}`.
export inline constexpr std::string_view actor_list_operation = "centurion.actor.list";
/// The mutation that adds an actor (ADR-0101 section 5): `{kind, name, principal | bundle, request_key}` to
/// `{"actor": ..., "added": bool}`.
export inline constexpr std::string_view actor_add_operation = "centurion.actor.add";
/// The mutation that grants actions (ADR-0101 section 5): `{name, kind?, actions, request_key}` to
/// `{"actor": ..., "granted": [...]}`.
export inline constexpr std::string_view actor_grant_operation = "centurion.actor.grant";
/// The mutation that revokes actions (ADR-0101 section 5): `{name, kind?, actions, request_key}` to
/// `{"actor": ..., "revoked": [...]}`.
export inline constexpr std::string_view actor_revoke_operation = "centurion.actor.revoke";

/// Whether @p operation reads only: `centurion.actor.grants` and `centurion.actor.list`.
/// @param operation The operation's name.
/// @return Whether it is a read.
export [[nodiscard]] auto actor_operation_reads(std::string_view operation) -> bool;

/// Runs one of Centurion's actor operations over an open store, as @p principal (ADR-0101 section 5): the handler
/// `centuriond` serves, and the one the `centurion actor` commands run in this process with `--local`.
///
/// The caller is resolved by its principal to a person; a principal with no person is refused every operation
/// (`not_found`). `centurion.actor.grants` and `centurion.actor.list` need no grant. Adding an actor and granting or revoking
/// actions need `manage`; a person without it is refused `invalid` with `not_granted` in the message and
/// `details.reason`, and nothing is written. A workflow never manages actors: a socket caller is always a person.
/// Args are closed: an unknown key is `invalid`. `request_key` is accepted and not used, since each change is idempotent.
/// @param target An open connection to Centurion's store (a writer for a mutation).
/// @param principal The caller's principal.
/// @param operation One of the `actor_*_operation` names.
/// @param args_json The args, a JSON object.
/// @return The result JSON, or a failure with one of the protocol's codes.
export [[nodiscard]] auto actor_operation(store::database& target, std::string_view principal, std::string_view operation,
                                          std::string_view args_json) -> std::expected<std::string, engine::wire::failure>;

/// The operations Centurion serves on its daemon (engine ADR-0098), beside the engine's: the actor operations
/// (ADR-0101). Each opens Centurion's store for @p database for the call: a read with a reader, which changes nothing; a
/// mutation with a writer that never migrates, since `serve` migrated the store before it took the lock.
/// @param database The engine database the daemon serves.
/// @return The operations.
export [[nodiscard]] auto operations(std::filesystem::path const& database) -> std::vector<engine::transport::consumer_operation>;

/// The server options a Centurion daemon serves with before the command line's own: `interaction.answer` and
/// `run.signal` withheld from every socket caller (engine ADR-0099), Centurion's `operations` for @p database, and
/// `server_name`.
/// @param database The engine database the daemon serves.
/// @return The options.
export [[nodiscard]] auto serve_options(std::filesystem::path const& database) -> engine::transport::serve_options;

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
