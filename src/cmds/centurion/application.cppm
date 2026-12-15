/// @file
/// @brief Assembles the `centurion` command tree: the engine's command families over Centurion's runtime options,
/// plus `version`, `run watch`, `gate`, `steer`, `actor`, `annotate`, `delivery start`, `plan show`, `workspace history`, `pr
/// show` and `review show`.
///
/// The engine's families (`db`, `bundle`, `script`, `definition`, `run`, `interaction`; engine ADR-0025 and its
/// docs/cli.md) run with Centurion's activities registered, so a Lua loop that calls them runs from this binary. `serve`,
/// `serve status` and `serve stop` are `centuriond`'s (ADR-0100 section 5): `centurion serve` runs the same composition in
/// the foreground. The database is `--database`, else `$CENTURION_DATABASE`, else the home's `config.toml`, else
/// `<home>/data/centurion.db` (ADR-0114).
export module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.daemon;
import centurion.host.recording;
import centurion.store;

namespace centurion::cmd::centurion {

/// The CLI's defaults for the engine's global options for a `--daemon` default: `centuriond`'s (`daemon::global_defaults`),
/// so a daemon started on demand is `centuriond` (or `$CENTURIOND`, read when this is called), with a five-minute cooldown,
/// and @p mode as the `--daemon` default.
/// @param mode The `--daemon` default.
/// @return The defaults.
export [[nodiscard]] auto cli_defaults(engine::commands::daemon_mode mode = engine::commands::daemon_mode::automatic)
    -> engine::commands::global_defaults;

/// Centurion's defaults for the engine's global options: `--daemon auto` (ADR-0100 section 4, ADR-0102 section 6), so a
/// command that acts on a run goes through the `centuriond` that serves the database, or one it starts on demand, and
/// `--daemon never` (or a command's `--local`) acts in this process.
export inline engine::commands::global_defaults const defaults = cli_defaults();

/// The engine database a command line selects, resolved as the engine resolves it for `bind`: `--database X` or
/// `--database=X` among the words (the last before any `--`), else `$CENTURION_DATABASE` when it is not empty, else
/// `[daemon] database` of the home's `config.toml`, else `<home>/data/centurion.db` (ADR-0114). The store's file is derived
/// from it before the runtime options are built (ADR-0093 section 3), and the options are built before the command line is
/// parsed. A test runs a real handler to check that the two agree.
/// @param argv The command line, including the program name.
/// @return The database path as given, not made absolute.
export [[nodiscard]] auto resolve_database(std::span<char const* const> argv) -> std::string;

/// What `main` calls first: `resolve_database`, after reading the home's `config.toml`, and with the database's
/// directory created when the path came from `config.toml` or is the default.
/// @param argv The command line, including the program name.
/// @return The database path as given, or the error of a `config.toml` that cannot be read, naming its file and line.
export [[nodiscard]] auto select_database(std::span<char const* const> argv) -> std::expected<std::string, std::string>;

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

/// Approves one gate by interaction id, or by run when exactly one gate is pending in its tree (ADR-0089 section 2), through
/// `centuriond`'s `centurion.gate.answer` (ADR-0102), or with `--local` the same handler in this process: the actor's grant,
/// the answer attempt and its action record in Centurion's store, then the engine's answer with the decision and the ids of
/// the record (ADR-0094 section 4).
/// @param args The target, `--gate`, `--note`, `--key` and `--local`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto gate_approve(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Rejects one gate with a reason, addressed as `gate_approve` is.
/// @param args The target, `--gate`, `--reason`, `--key` and `--local`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto gate_reject(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// @cond implementation
/// One pending question in a run's tree, as the annotate commands read it.
export struct tree_question {
  std::string id_;     ///< The interaction.
  std::string run_id_; ///< The run it belongs to.
  std::string prompt_; ///< Its prompt.
};

/// What answering an interaction did.
export struct answer_outcome {
  std::string run_id_;     ///< The run the interaction belongs to.
  bool        replayed_{}; ///< The request key had been used: the first outcome came back.
  bool        achieved_{}; ///< The same answer was already there: this request settled nothing.
  bool        released_{}; ///< The run became runnable.
};

/// Why an answer failed.
export struct answer_failure {
  std::string message_; ///< What the engine or the daemon said.
  bool settled_{};      ///< The engine refused it as `conflict` or `invalid_state`: another answer settled the interaction, or it
                        ///< expired or was cancelled.
};

/// What the annotate commands read of a run and settle: the daemon that serves the database over its socket, or the runtime
/// in this process, as the gate commands do. Every call is as the invocation's principal, and a run it does not own is absent.
export class run_access {
public:
  virtual ~run_access() = default;
  /// Whether the principal owns the run.
  /// @param run The run identifier.
  /// @return Whether it exists for the principal, or a message.
  virtual auto owns(std::string_view run) -> std::expected<bool, std::string> = 0;
  /// The pending questions in the run's tree: the run itself and every descendant.
  /// @param run The run identifier.
  /// @return The questions, or a message.
  virtual auto questions(std::string_view run) -> std::expected<std::vector<tree_question>, std::string> = 0;
  /// Answers one interaction by its id.
  /// @param interaction The interaction identifier.
  /// @param text The answer text.
  /// @param key The request key: a repeat with the same key and text replays the first outcome.
  /// @return What the answer did, or a message.
  virtual auto answer(std::string_view interaction, std::string_view text, std::string_view key)
      -> std::expected<answer_outcome, answer_failure> = 0;
};

/// Opens the run access the invocation reaches: the daemon that serves its database, else this process.
/// @param invocation The database, principal and output streams.
/// @return The access, or a message.
auto open_run_access(engine::commands::context& invocation) -> std::expected<std::unique_ptr<run_access>, std::string>;

/// The engine a write operation (ADR-0102) reaches with `--local`, for a command that answers through @p answers: the runtime
/// of this process as the invocation's principal for what the operation reads and signals, and @p answers for the answer.
/// @param invocation The database, options and principal.
/// @param answers The command's run access; must outlive the result.
/// @return The engine, or a message.
auto local_engine(engine::commands::context& invocation, run_access& answers)
    -> std::expected<std::unique_ptr<daemon::run_engine>, std::string>;

/// What wraps the access `open_run_access` opens. A seam for tests, which use it to settle a gate between two calls of a command.
export using run_access_wrapper = std::function<std::unique_ptr<run_access>(std::unique_ptr<run_access>)>;

/// Sets the wrapper `open_run_access` applies to the access it opens, or none when empty. For tests only; not thread-safe.
/// @param wrapper The wrapper.
export auto set_run_access_wrapper(run_access_wrapper wrapper) -> void;
/// @endcond

/// Steers a run through `centuriond`'s `centurion.steer` (ADR-0102), or with `--local` the same handler in this process:
/// the actor's `steer` grant, the note and its action record in Centurion's store, then the `centurion.steer` signal with
/// the note's id only (ADR-0094 section 6).
/// @param args The run, the note, `--key` and `--local`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto steer(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Lists every actor, its kind, what it maps from and its grants (`actor list`, ADR-0101 section 5; `--json` is the
/// `centurion.actor.list` result).
/// @param args `--local`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto actor_list(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Adds a person mapped from a principal, or a workflow mapped from a bundle name, with no grants (`actor add`).
/// @param args The kind, the name, `--for-principal` or `--bundle`, `--key` and `--local`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto actor_add(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Grants an actor actions (`actor grant`); only a person holding `manage` may.
/// @param args The name, the actions (comma-separated), `--kind`, `--key` and `--local`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto actor_grant(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Revokes actions from an actor (`actor revoke`); only a person holding `manage` may.
/// @param args The name, the actions (comma-separated), `--kind`, `--key` and `--local`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto actor_revoke(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Shows the latest spec version a run recorded in Centurion's store, numbered (`annotate show`, ADR-0092 section 6).
/// @param args The run and `--conductor`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto annotate_show(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Drafts one comment on the latest spec version in the store, kept on this machine (`annotate add`).
/// @param args The run, `--conductor`, `--lines`, `--kind`, `--text`, `--with` and `--requirement`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto annotate_add(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Lists the drafts, then the batches sent and the answers recorded (`annotate list`).
/// @param args The run.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto annotate_list(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Removes one draft (`annotate drop`).
/// @param args The run and the draft's id.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto annotate_drop(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Sends the drafts as one batch and answers the pending revise gate (`annotate send`).
/// @param args The run.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto annotate_send(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Shows everything Centurion's store holds of a run's spec: versions, comment batches and answers (`annotate history`), as
/// the contract `centurion.spec.v1` with `--json`. It reads the store without migrating and needs no daemon.
/// @param args The run.
/// @param invocation The database, principal and output streams.
/// @return The exit code: 0 also when nothing is recorded, 1 when no store is configured, 2 for a store it cannot read.
auto annotate_history(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Marks the latest spec version of a run's conductor ready through `centuriond`'s `centurion.spec.ready` (ADR-0102 section
/// 3), or with `--local` the same handler in this process: the verdict is recorded in the store and, for the current version,
/// the conductor is signalled `spec.ready`. The spec gate keeps waiting for approve or reject.
/// @param args `run`, optional `--conductor`, `--key` and `--local`.
/// @param invocation The database, principal and output streams.
/// @return The exit code.
auto spec_ready(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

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

/// What `centurion delivery install` writes into the delivery bundles' manifests.
export struct delivery_placeholders {
  std::string              repository_;     ///< The repository's real path: `/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH`.
  std::string              git_;            ///< The absolute path of `git`: `/REPLACE/WITH/ABSOLUTE/PATH/TO/git`.
  std::vector<std::string> check_programs_; ///< Absolute paths: the one entry `"/REPLACE/WITH/ABSOLUTE/PATH/TO/CHECK_PROGRAM"`.
};

/// Fills the three placeholders of a delivery bundle's `bundle.json`. A value is escaped as the inside of a JSON string, and
/// the check programs replace their quoted placeholder with one JSON string each.
/// @param text A manifest's text.
/// @param fill The values.
/// @return The manifest with every occurrence replaced.
export [[nodiscard]] auto fill_delivery_placeholders(std::string_view text, delivery_placeholders const& fill) -> std::string;

/// The plugin an install carries: `../share/centurion/plugins/centurion` from the real path of this executable
/// (ADR-0115 section 3).
/// @return The directory, or none when the executable's own path is unknown. It may not exist.
export [[nodiscard]] auto plugin_beside_executable() -> std::optional<std::filesystem::path>;

/// Installs the delivery chain's seven stage bundles and `centurion-agent-call@2` into the database, with the placeholders
/// filled in (`delivery install`, ADR-0115 section 3), through the engine call `bundle install` makes. It never starts a run.
/// @param args `--repository`, and `--git`, `--check` (comma-separated programs; the command line joins a repeated option),
///        `--from`.
/// @param invocation The database, principal and output streams.
/// @return 0, a usage code for a missing or unusable option, or the engine's code for an install that failed, such as a
///         conflict with an installed bundle of another repository.
auto delivery_install(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Runs @p application on @p argv, after joining a repeated `--check` of `delivery install`, and the repeated `--model` and the
/// packages of `eval`, into one value each (the engine's options hold one value each).
/// @param application The command tree.
/// @param argv The command line, including the program name.
/// @param out Standard output.
/// @param err Standard error.
/// @return The command's exit code.
export auto run_command_line(engine::cli::application const& application, std::span<char const* const> argv, std::ostream& out,
                             std::ostream& err) -> int;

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

/// Lists the anthropic turns of a run tree that are streaming now (`turn progress`, ADR-0116 section 10; `--json` is
/// `centurion.turn_progress.v1`): the store's progress rows, which hold ids, the model, the output tokens so far, the block
/// being written and two times. It asks the engine only whether the principal owns the run, when an engine is reachable.
/// @param args The root run.
/// @param invocation The database (which locates the store), the principal, `--json` and the output streams.
/// @return 0 with the list, empty when no turn is streaming; 1 when no store is configured or the run is not the
///         principal's; 2 for a store written by a newer Centurion.
auto turn_progress(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Reports what a run tree's model turns and agent calls came to (`run metrics`, ADR-0126 section 2; `--json` is
/// `centurion.run_metrics.v1`): the store's `model_calls` rows summed by vendor and model, with calls, outcomes, tokens, cost
/// (and the calls that had none), and p50 and p95 latency; replayed calls are counted apart and add no cost. It reads the store
/// without migrating it, and asks the engine only whether the principal owns the run, when an engine is reachable.
/// @param args The root run.
/// @param invocation The database (which locates the store), the principal, `--json` and the output streams.
/// @return 0 with the report, which says so when nothing is recorded (a run from before the table, or one with no call); 1
///         when no store is configured or the run is not the principal's; 2 for a store written by a newer Centurion.
auto run_metrics(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// Writes a run tree's model turns, from its effect log, as a recordings file (`recording export`, ADR-0124 section 6): one
/// `centurion.recording.v1` line per finished `turn.call`, sorted by the SHA-256 of its canonical input and unique. It reads the
/// engine, through the daemon that serves the database or in this process, and only for the root's owner. A turn recorded
/// without its payloads (`capture: metadata`, a pruned call, a call past the effect log's ceiling) is refused by name. The
/// text goes to standard output, or to `--out`.
/// @param args The root run, and `--out`.
/// @param invocation The database, principal and output streams.
/// @return 0 with the recordings; 1 when the run is not the principal's, the engine cannot be read or a turn cannot be
///         exported.
auto recording_export(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

/// The finished `turn.call` rows of every run in a root's tree, from the effect logs of a runtime open in this process (an eval's
/// own). The rows are not exported yet: `host::recording::export_turns` does that.
/// @param host The runtime.
/// @param principal The root's owner.
/// @param root The root run.
/// @return The turns, or what the engine said.
auto local_turns(engine::runtime::runtime& host, std::string_view principal, std::string_view root)
    -> std::expected<std::vector<host::recording::logged_turn>, std::string>;

/// Writes one `model_calls` sum as the members of an object `run metrics` and `eval` reports share: calls, replayed calls,
/// outcomes, tokens, cost, unpriced calls and latency.
/// @param out A writer inside an object.
/// @param totals The sum.
void write_model_call_totals(engine::json::writer& out, store::model_call_totals const& totals);

/// Runs the evals beside the code (`eval`, ADR-0125 section 4; `--json` is `centurion.eval.v1`): each `<name>_eval.lua` found
/// under the packages, in a runtime, database and store of its own in `--out` (never the database a daemon serves), against
/// recorded model replies, or live with `--live`. The report is also written to `--out`. `run_command_line` joins repeated
/// packages and repeated `--model`.
/// @param args `packages`, `--live`, `--update`, `--model`, `--max-usd`, `--concurrency`, `--run` and `--out`.
/// @param invocation The principal, `--json` and the output streams; its database is not used.
/// @return 0 when every case passes, 1 when any fails, errors or is skipped, 2 for a usage error or an eval that does not
///         load.
auto eval(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code;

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

/// What a command writes to Centurion's store, which decides whether it may write while a daemon serves the database.
export enum class store_write : std::uint8_t {
  record, ///< A record no operation of `centuriond` writes: allowed under a daemon at this binary's store version.
  action, ///< An action on a run or on an actor: a gate answer, a steering note, a spec batch, a ready verdict or an actor
          ///< change. While a daemon serves the database only its operations write these (ADR-0102 section 6).
};

/// Opens Centurion's store for writing on behalf of a command (ADR-0094 section 0). The command migrates the store only when
/// no daemon serves the database. Otherwise it refuses an @p writes of `action` as `daemon_serves` (the write goes through
/// the daemon's operation, ADR-0102 section 6), and for a `record` requires the store to be at this binary's version and
/// fails `migration_required` ("restart centurion serve") when it is not. A store that belongs to another engine database
/// is `store_mismatch`.
/// @param engine_database The engine database the command line selects.
/// @param writes What the command writes.
/// @return The connection, or the store's error; `store_unavailable` when no store is configured.
export [[nodiscard]] auto open_store_writer(std::filesystem::path const& engine_database,
                                            store_write                  writes = store_write::record)
    -> std::expected<store::database, store::error>;

/// The exit code a store failure gives a command: 2 for a store the command may not use (written by a newer Centurion, of
/// another engine database, or not migrated under a daemon), 1 otherwise.
/// @param failure The store's error.
/// @return The exit code.
export [[nodiscard]] auto store_exit_code(store::error const& failure) -> engine::commands::exit_code;

/// Builds the command tree.
/// @param base The runtime composition every command starts from: Centurion's activity registry and worker identity
///             (`centurion::host::runtime_options`). `--database` replaces its database.
/// @param mode The `--daemon` default: `auto` for the binary (ADR-0100 section 4); an embedding that must never start a
///             daemon on demand, such as a test, passes `join`.
/// @return The application, or the first registration failure.
export [[nodiscard]] auto make_application(engine::runtime::runtime_options const& base,
                                           engine::commands::daemon_mode mode = engine::commands::daemon_mode::automatic)
    -> std::expected<engine::cli::application, std::string>;

} // namespace centurion::cmd::centurion
