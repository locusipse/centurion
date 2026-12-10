/// @file
/// @brief Assembles the `centurion` command tree: the engine's command families over Centurion's runtime options,
/// plus `version`, `run watch`, `gate`, `steer`, `delivery start`, `plan show`, `workspace history`, `pr show` and `review show`.
///
/// The engine's families (`db`, `bundle`, `script`, `run`, `interaction`, `serve`; engine ADR-0025 and its
/// docs/cli.md) run with Centurion's activities registered, so a Lua loop that calls them runs from this binary. The
/// database is `--database`, else `$CENTURION_DATABASE`, else `centurion.db`.
export module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.runtime;
import centurion.store;

namespace centurion::cmd::centurion {

/// Centurion's defaults for the engine's global options.
export inline engine::commands::global_defaults const defaults{
    .database_variable_ = "CENTURION_DATABASE", .database_file_ = "centurion.db", .principal_ = "local"};

/// The engine database a command line selects, resolved as the engine resolves it for `bind`: `--database X` or
/// `--database=X` among the words (the last before any `--`), else `$CENTURION_DATABASE` when it is not empty, else
/// `centurion.db`. The store's file is derived from it before the runtime options are built (ADR-0093 section 3), and the
/// options are built before the command line is parsed. A test runs a real handler to check that the two agree.
/// @param argv The command line, including the program name.
/// @return The database path as given, not made absolute.
export [[nodiscard]] auto resolve_database(std::span<char const* const> argv) -> std::string;

/// The first word of a command line that names a command: the first word after the program name that is not an option, a
/// value of `--database` or `--principal`, or the `--` that ends them. `serve` is the command that serves a database.
/// @param argv The command line, including the program name.
/// @return The word, a view into @p argv, or empty when there is none.
export [[nodiscard]] auto command_word(std::span<char const* const> argv) -> std::string_view;

/// Returns Centurion's release version.
/// @return `major.minor.patch`, from the top-level `project(VERSION)`.
export [[nodiscard]] auto version() -> std::string_view;

/// Displays the daemon's run snapshot and ordered events through completion.
/// @param args The run identifier.
/// @param invocation The database, principal and output streams.
/// @return The run outcome or the connection failure.
auto watch(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Escapes control characters in text that came from a run, a daemon or a person before it is written to a terminal.
/// @param text The text.
/// @return The text, with control and non-ASCII characters escaped.
auto display(std::string_view text) -> std::string;

/// The prompt of the engine interaction a gate opens: the fixed reference `centurion gate <key>` to the gate's key in
/// Centurion's store (ADR-0094 section 3). A reader finds a gate by the run and by exact equality with this text, and never
/// parses a prompt.
/// @param key The gate's key, `phase-N.gate-M`.
/// @return The prompt.
auto gate_reference(std::string_view key) -> std::string;

/// Lists the gates of a run's tree as Centurion's store records them, with the engine's pending status, and the other
/// pending interactions (`gate list`, ADR-0094 section 7; `--json` is `centurion.gates.v1`).
/// @param args The run.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto gate_list(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Approves one gate by interaction id, or by run when exactly one gate is pending in its tree (ADR-0089 section 2). It
/// records the answer attempt in Centurion's store, then answers the engine with the decision and the ids of the record
/// (ADR-0094 section 4).
/// @param args The target, `--gate`, `--note` and `--key`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto gate_approve(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Rejects one gate with a reason, addressed as `gate_approve` is.
/// @param args The target, `--gate`, `--reason` and `--key`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto gate_reject(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Records a steering note in Centurion's store and sends the run the `centurion.steer` signal with the note's id, in-process
/// (ADR-0094 section 6).
/// @param args The run, the note and `--key`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto steer(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// The run budget of a delivery run (ADR-0091 section 2): a 24-hour deadline, 4096 attempts, 16 MiB of input, result and
/// evidence, a 256 MiB effect log and 4 live attempts. Only `delivery start` applies it; no runtime default changes.
/// @return The budget, every value set.
export [[nodiscard]] auto delivery_budget() -> engine::runtime::run_budget;

/// Starts a bundle run with the delivery budget, in-process or through the daemon that serves the database (ADR-0091
/// section 2).
/// @param args The bundle, `--input`, `--key`, `--effects`, `--wait`, `--timeout` and `--local`.
/// @param invocation The database, principal and output streams.
/// @return The exit code, as `run start` gives it.
auto delivery_start(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Shows a plan revision recorded in Centurion's store (`plan show`, ADR-0093 section 7). It reads the store alone: no
/// daemon, no engine database.
/// @param args The run, and `--revision` (default: the latest).
/// @param invocation The database (which locates the store), `--json` and the output streams.
/// @return 0, 1 when no store is configured or nothing is recorded, 2 for a bad `--revision` or a store written by a
///         newer Centurion.
auto plan_show(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// What the engine says of a run, for a command that reads the store alone but checks ownership when it can.
enum class run_visibility : std::uint8_t {
  unreachable, ///< No daemon serves the database and no engine database file exists: there is no engine to ask.
  visible,     ///< The engine knows the run and the invocation's principal owns it.
  absent,      ///< The engine does not know the run, or the principal does not own it (the engine treats both alike).
};

/// Asks the engine, through the daemon that serves the database or by opening the engine database in this process, whether
/// the invocation's principal owns @p run. It opens nothing when neither a daemon nor an engine database file exists.
/// @param invocation The database, principal and output streams.
/// @param run The run's identifier.
/// @return What the engine said, or the failure of an engine that is there but could not answer.
auto engine_run_visibility(engine::commands::context& invocation, std::string_view run)
    -> std::expected<run_visibility, std::string>;

/// Lists the workspace snapshots recorded under a root run (`workspace history`, ADR-0095 section 3; `--json` is
/// `centurion.workspace.v1`). It reads Centurion's store, and asks the engine only whether the principal owns the run, when
/// an engine is reachable.
/// @param args The root run, and `--run` (only the snapshots written by that run).
/// @param invocation The database (which locates the store), the principal, `--json` and the output streams.
/// @return 0 when snapshots are recorded, 1 when none are, no store is configured or the run is not the principal's, 2 for
///         a store written by a newer Centurion.
auto workspace_history(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Shows the pull request a delivery run recorded in Centurion's store (`pr show`, ADR-0096 section 3; `--json` is
/// `centurion.pull_request.v1`). It reads the store alone: no daemon, no engine database. When the root run has pull
/// requests from more than one conductor run and `--writer` names none, it lists the writers and fails.
/// @param args The root run, and `--writer` (the conductor run that wrote it).
/// @param invocation The database (which locates the store), `--json` and the output streams.
/// @return 0 when found, 1 when none is recorded or no store is configured, 2 for several writers, a bad option or a store
///         written by a newer Centurion.
auto pr_show(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Shows what a delivery run was asked to do and its limits, as its conductor recorded them first (`request show`, ADR-0096
/// section 4; `--json` is `centurion.delivery_request.v1`). It reads the store alone, and shows the request of a run that ended
/// before it had any other record.
/// @param args The root run, and `--writer` (the conductor run that wrote it).
/// @param invocation The database (which locates the store), `--json` and the output streams.
/// @return 0 when found, 1 when none is recorded or no store is configured, 2 for several writers, a bad option or a store
///         written by a newer Centurion.
auto request_show(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Shows the reviews and decisions a delivery run recorded, by round (`review show`, ADR-0096 section 3; `--json` is
/// `centurion.review.v1`, each round with its review, its findings and its decision). It reads the store alone.
/// @param args The root run, `--writer` and `--round`.
/// @param invocation The database (which locates the store), `--json` and the output streams.
/// @return 0 when found, 1 when nothing is recorded or no store is configured, 2 for several writers, a bad option or a
///         store written by a newer Centurion.
auto review_show(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Opens Centurion's store for writing on behalf of a command (ADR-0094 section 0). The command migrates the store only when
/// no daemon serves the database; otherwise it requires the store to be at this binary's version and fails
/// `migration_required` ("restart centurion serve") when it is not. A store that belongs to another engine database is
/// `store_mismatch`.
/// @param engine_database The engine database the command line selects.
/// @return The connection, or the store's error; `store_unavailable` when no store is configured.
export [[nodiscard]] auto open_store_writer(std::filesystem::path const& engine_database)
    -> std::expected<store::database, store::error>;

/// The exit code a store failure gives a command: 2 for a store the command may not use (written by a newer Centurion, of
/// another engine database, or not migrated under a daemon), 1 otherwise.
/// @param failure The store's error.
/// @return The exit code.
export [[nodiscard]] auto store_exit_code(store::error const& failure) -> engine::commands::exit_code;

/// Builds the command tree.
/// @param base The runtime composition every command starts from: Centurion's activity registry and worker identity
///             (`centurion::host::runtime_options`). `--database` replaces its database.
/// @return The application, or the first registration failure.
export [[nodiscard]] auto make_application(engine::runtime::runtime_options const& base)
    -> std::expected<engine::cli::application, std::string>;

} // namespace centurion::cmd::centurion
