/// @file
/// @brief `centuriond`'s composition: the engine's daemon over Centurion's activities, with Centurion's store
/// migrated before the lock and the direct answer and signal withheld from socket callers.
///
/// One composition serves both `centuriond` and its alias `centurion serve`, so the two report the same `welcome.server`,
/// serve the same contracts and list the same operations. A client of the `centurion` binary that starts a daemon on
/// demand (`--daemon auto`) starts `centuriond` with these defaults and joins it only when both agree.
export module centurion.daemon;

import std;
import etcli;
import etcli.run;
import centurion.engine.async;
import centurion.engine.commands;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.engine.wire;
import centurion.capabilities.codex_cost;
import centurion.capabilities.store_capability;
import centurion.store;

namespace centurion::daemon {

/// The daemon's program name, which the `centurion` binary's `--daemon auto` starts.
export inline constexpr std::string_view program = "centuriond";

/// The environment variable that names the daemon's program in place of `centuriond` beside the running binary.
export inline constexpr std::string_view program_variable = "CENTURIOND";

/// The cooldown of a daemon a client starts on demand when `config.toml` names none: five minutes, the one Centurion's
/// owner chose.
export inline constexpr std::chrono::milliseconds on_demand_idle_exit{std::chrono::minutes{5}};

/// Returns the name and version a Centurion daemon reports in `welcome.server`, and what a client started from the
/// `centurion` binary requires of the daemon it joins.
/// @return `centurion <version>`.
export [[nodiscard]] auto server_name() -> std::string;

/// What Centurion's home directory and its `config.toml` say about the daemon.
export struct settings {
  std::filesystem::path      home_;                  ///< `$CENTURION_HOME`, else `~/.centurion`.
  std::string                database_;              ///< `[daemon] database` against the home, else `<home>/data/centurion.db`.
  bool                       configured_{false};     ///< Whether `database_` came from `config.toml`.
  std::chrono::milliseconds  idle_exit_;             ///< `[daemon] idle_exit`, else `on_demand_idle_exit`.
  std::optional<std::string> anthropic_base_url_{};  ///< `[anthropic] base_url`: the API's own, or a loopback `http://` server.
  std::optional<std::string> anthropic_ca_bundle_{}; ///< `[anthropic] ca_bundle`, against the home: a CA bundle file.
  capabilities::codex_cost::settings codex_{};       ///< `[codex] billing` and each `[codex_price."MODEL"]`.
  /// `[pools]`, a capacity for each name, and `heavy` with capacity 1 when it is not named. `serve` and a command that
  /// runs work in this process set them on the database; a command that only reads does not.
  std::vector<engine::store::pool_definition> pools_{};
};

/// Reads the home's `config.toml` (a missing file is an empty one).
/// @return The settings, or an error that names the file and the line of what the reader cannot read, or of a
///         `[daemon]` value of the wrong kind (`database` and `idle_exit` are strings, `idle_exit` a duration such as `5m`),
///         or of an `[anthropic]` value that is not allowed (`base_url` is `https://api.anthropic.com` or a loopback
///         `http://` server, `ca_bundle` a non-empty path), or of a `[codex]` or `[codex_price."MODEL"]` value that is not
///         allowed (`billing` is `api` or `subscription`; `input`, `cached_input` and `output` are non-negative numbers
///         in US dollars per million tokens and `as_of` a string), or of a `[pools]` value that is not allowed (a name of
///         `a-z`, `0-9`, `_` and `-`, at most 64, and a capacity from 1 to 1000000).
export [[nodiscard]] auto load_settings() -> std::expected<settings, std::string>;

/// Where the engine database of a command line came from, in the order of the rule.
export enum class database_source : std::uint8_t {
  flag,        ///< `--database`.
  environment, ///< `$CENTURION_DATABASE`.
  step,        ///< For a `pool` command inside a run's step: `$CENTURION_POOL_DATABASE`.
  config,      ///< `[daemon] database` in `config.toml`.
  standard,    ///< `<home>/data/centurion.db`.
};

/// The engine database a command line selects, and where it came from.
export struct database_choice {
  std::string     path_;   ///< The path as given, or against the home.
  database_source source_; ///< The step of the rule that chose it.
};

/// What the command line of `centurion` and `centuriond` takes from Centurion's home and its environment before it is parsed:
/// the same for both binaries.
export struct process_defaults {
  std::string               database_variable_; ///< The variable that names the database: `CENTURION_DATABASE`.
  std::string               database_file_;     ///< The database when that variable is unset or empty and no flag names one.
  std::vector<std::string>  daemon_command_;    ///< The program `--daemon auto` starts: `$CENTURIOND`, else `centuriond`.
  std::chrono::milliseconds daemon_idle_exit_;  ///< The cooldown of a daemon started on demand.
  std::string               server_;            ///< `server_name()`.
};

/// Returns Centurion's defaults, the same for `centurion` and `centuriond`: the database `$CENTURION_DATABASE`, else
/// `[daemon] database` of the home's `config.toml`, else `<home>/data/centurion.db`; the daemon command `$CENTURIOND`, else
/// `centuriond` (looked up beside the running binary, then on `PATH`); the on-demand cooldown, `[daemon] idle_exit` else five
/// minutes; and `server_name`. A `config.toml` that cannot be read counts as absent here: `select_database` is where it is
/// reported.
/// @return The defaults.
export [[nodiscard]] auto global_defaults() -> process_defaults;

/// The part of Centurion's defaults a `session` of the engine's commands takes: the daemon `--daemon auto` starts, its cooldown
/// and the name and version it reports.
/// @return The daemon defaults (`global_defaults`'s `daemon_command_`, `daemon_idle_exit_` and `server_`).
export [[nodiscard]] auto daemon_defaults() -> engine::commands::daemon_defaults;

/// The pools a process that runs work sets on its database: those of `config.toml`, or `heavy` with capacity 1. A
/// `config.toml` that cannot be read counts as absent: `select_database` is where it is reported.
/// @return The pools.
export [[nodiscard]] auto configured_pools() -> std::vector<engine::store::pool_definition>;

/// The environment a command line of either binary is parsed against: the process's, and, where it names no database, the one
/// the command line selects as the value of `CENTURION_DATABASE`. The database's default is the home's `config.toml` or the
/// home's own file, which are read when the command line runs, so the tree declares none and the runner finds it here, below the
/// flag and the variable.
export class environment {
public:
  /// Makes the environment for one command line.
  /// @param argv The command line, including the program name.
  explicit environment(std::span<char const* const> argv);

  /// Looks a variable up as the runner does.
  /// @param name The variable's name.
  /// @return Its value, or none.
  [[nodiscard]] auto operator()(std::string_view name) const -> std::optional<std::string_view>;

private:
  std::string                           _database;
  engine::commands::process_environment _process{};
};

/// The engine database a command line selects: `--database X` or
/// `--database=X` among the words (the last before any `--`), else `$CENTURION_DATABASE` when it is not empty, else
/// the home's `config.toml`, else `<home>/data/centurion.db`. The runtime options are built before the command line is
/// parsed, so the store's file is derived from this.
/// @param argv The arguments, including the program name.
/// @return The database and the step that chose it.
export [[nodiscard]] auto choose_database(std::span<char const* const> argv) -> database_choice;

/// The engine database a command line selects, as `choose_database` gives it.
/// @param argv The arguments, including the program name.
/// @return The database path as given.
export [[nodiscard]] auto resolve_database(std::span<char const* const> argv) -> std::string;

/// What the command that runs names its database with, to put in a command for a person to paste.
/// @return `--database <path> `, or empty when neither its command line nor its step named one.
export [[nodiscard]] auto named_option() -> std::string;

/// Why the command @p command cannot run beside an unfinished restore of the database the command line selects. Only
/// `db restore`, `version`, `serve status` and `serve stop` may, and help.
/// @param argv The command line.
/// @param command The command's path as parsed, such as `db restore`; empty when none was named.
/// @return The message to write, or nothing when the command may run.
export [[nodiscard]] auto refusal_of(std::span<char const* const> argv, std::string_view command) -> std::optional<std::string>;

/// The words of the command @p argv selects in @p Tree; nothing for a request for help.
/// @tparam Tree The command tree.
/// @param argv The command line.
/// @return The words.
export template <auto const& Tree> [[nodiscard]] auto command_of(std::span<char const* const> argv) -> std::string {
  auto const parsed  = etcli::parse<Tree>(etcli::borrowed_arguments::from_process(static_cast<int>(argv.size()), argv.data()));
  auto       command = std::string{};
  if (parsed.help_requested()) {
    return command;
  }
  auto const& path = parsed.selection().path();
  // The path begins with the program's own name.
  for (auto at = std::size_t{1}; at < path.size(); ++at) {
    if (!command.empty()) {
      command += ' ';
    }
    command += path[at].view();
  }
  return command;
}

/// `refusal_of` for a command line of @p Tree, parsed as the command itself will parse it, so that an option's value is never
/// taken for a word of the command and the place of an option changes nothing.
/// @tparam Tree The command tree.
/// @param argv The command line.
/// @return The message to write, or nothing when the command may run.
export template <auto const& Tree>
[[nodiscard]] auto refused_beside_restore(std::span<char const* const> argv) -> std::optional<std::string> {
  auto const command = command_of<Tree>(argv);
  return refusal_of(argv, command);
}

/// What a command does with the engine database.
export enum class database_use {
  writes, ///< Opens it to write: it records its version first.
  reads,  ///< Opens it through a runtime only to read: refused while that would migrate it.
  serves, ///< Is the daemon, which records its version itself, under its lock.
  none,   ///< Opens it not at all, or only the backups: it writes nothing.
};

/// What a command does with the runs of the engine database.
export enum class run_use {
  leaves,  ///< Starts, answers, moves and holds none: it reads, cancels or keeps what is beside them.
  changes, ///< Starts, answers, moves or pauses runs, or says who may.
};

/// One command and what it does with the engine database.
export struct command_use {
  std::string_view command_; ///< Its words.
  database_use     use_;     ///< What it does.
  run_use          runs_;    ///< What it does with the runs.

  /// Every command says all of it: a new one cannot be built without an answer.
  /// @param command Its words.
  /// @param use What it does with the database.
  /// @param runs What it does with the runs.
  constexpr command_use(std::string_view command, database_use use, run_use runs) : command_(command), use_(use), runs_(runs) {
  }
};

/// Every command of `centurion`. One that is not here records nothing, so a test requires each command of the tree.
/// @return Them.
export [[nodiscard]] auto command_uses() -> std::span<command_use const>;

/// Why a command may not touch the runs beside the store that is there.
export struct store_refusal {
  std::string words_;   ///< What to print.
  bool        usage_{}; ///< Whether it is the caller's to mend, and exits 2, as a daemon does.
};

/// Refuses, as a daemon does, a command that changes runs (`run_use::changes`) in its own process where the store it would
/// use belongs to another engine database, was written by a newer Centurion or cannot be read: its scheduler takes every
/// run of the database that is due, and the same runs may go on elsewhere. Nothing is written.
/// @param argv The command line.
/// @param command Its words, as `refusal_of` takes them.
/// @return Why the command must not run.
export [[nodiscard]] auto other_store_refusal(std::span<char const* const> argv, std::string_view command)
    -> std::optional<store_refusal>;

/// Writes this version into Centurion's store before a command that writes the engine database, or makes it, opens it.
/// A command that only reads writes nothing, and is refused while opening the database would migrate it. While a daemon
/// serves the database and answers, nothing is written: that daemon recorded its own.
/// @param argv The command line.
/// @param command Its words, as `refusal_of` takes them.
/// @return Why the command must not run.
export [[nodiscard]] auto record_of(std::span<char const* const> argv, std::string_view command) -> std::optional<std::string>;

/// Says, for as long as it lives, whether the command that runs only reads, as `command_uses` has it.
export class reading_scope {
public:
  /// @param argv The command line.
  /// @param command The command's words, as `refusal_of` takes them.
  reading_scope(std::span<char const* const> argv, std::string_view command);
  ~reading_scope();
  reading_scope(reading_scope const&)                    = delete;
  auto operator=(reading_scope const&) -> reading_scope& = delete;
  reading_scope(reading_scope&&)                         = delete;
  auto operator=(reading_scope&&) -> reading_scope&      = delete;
};

/// How every command opens the engine database: for one that only reads, read only, so that the opening can neither
/// write nor migrate, whatever was asked before. For any other command, @p options as they are.
/// @param options The options the command has.
/// @return Those to open with.
export [[nodiscard]] auto opening(engine::runtime::runtime_options options) -> engine::runtime::runtime_options;

/// What a command that only reads says after its opening failed because the database is that of an earlier Centurion.
/// @param database The database file.
/// @return The words, or none when that is not so.
export [[nodiscard]] auto older_refusal(std::filesystem::path const& database) -> std::optional<std::string>;

/// Opens a runtime with `opening`'s options, saying of an older database what `older_refusal` says.
/// @param options The options the command has.
/// @return The runtime, or the engine's error.
export [[nodiscard]] auto open_runtime(engine::runtime::runtime_options const& options)
    -> std::expected<engine::runtime::runtime, engine::runtime::error>;

/// Takes, for a command that opens the engine database, the lock that keeps a restore from coming between what the
/// command asks first and its opening; `refused_beside_restore` and `record_of` are asked while it is held. Refuses a
/// database named as a `file:` URI, which none of them can guard.
/// @param argv The command line.
/// @param command Its words, as `refusal_of` takes them.
/// @return What to keep while the command runs, or why it may not run.
export [[nodiscard]] auto hold_database(std::span<char const* const> argv, std::string_view command)
    -> std::expected<std::shared_ptr<void>, std::string>;

/// Whether the database the command line selects is a file that is not there yet.
/// @param argv The command line.
/// @return Whether it is absent.
export [[nodiscard]] auto database_absent(std::span<char const* const> argv) -> bool;

/// Writes this version into the store after a command that made the database, unless it uses none.
/// @param argv The command line.
/// @param command Its words, as `refusal_of` takes them.
/// @return Why it could not be written.
export [[nodiscard]] auto record_made(std::span<char const* const> argv, std::string_view command) -> std::optional<std::string>;

/// What each binary's `main` does first: reads the home's `config.toml`, resolves the database and, when it came from
/// `config.toml` or is the default, creates its directory. A directory that cannot be created is not
/// an error here: opening the database reports it.
/// @param argv The arguments, including the program name.
/// @return The database path as given, or the `config.toml` error that names the file and line.
export [[nodiscard]] auto select_database(std::span<char const* const> argv) -> std::expected<std::string, std::string>;

/// The activities, runtime options and the executor they run on, as one Centurion process composes them: the registry
/// of Centurion's activities (agent, workspace, store, store-read, store-document), the runtime options over that
/// registry for one database, and the process capabilities with the root run's worktree grant.
/// Members are destroyed in reverse order, so the executor outlives the registry and every runtime opened from the
/// options.
export struct composition {
  std::unique_ptr<engine::async::thread_executor> executor_;   ///< Where the activities' attempts run.
  std::shared_ptr<engine::extension::registry>    extensions_; ///< Centurion's activities, registered and authorized.
  engine::runtime::runtime_options                options_;    ///< The base every command opens its runtime from.
};

/// Composes Centurion for @p database, the one composition `centurion` and `centuriond` share. `ANTHROPIC_API_KEY` is
/// read from the environment here, once, for the `anthropic` vendor of `turn.call`.
/// @param database The engine database the command line selects (`resolve_database`), or `:memory:`.
/// @return The composition, or the first registration's error.
export [[nodiscard]] auto compose(std::filesystem::path const& database) -> std::expected<composition, std::string>;

/// The right to run one database's work: an exclusive `flock` on `<database>.centuriond.lock`, which `serve` takes
/// before anything else and an in-process start that waits takes before it starts its run, and holds until it returns.
/// A runtime that runs work claims any run's activities, not only its own, and stops the calls it claimed when it
/// stops: two at once on one database would each run some of the other's calls, and the first to stop would kill
/// those. The lock file names its holder (`pid N (what)`), so the one refused can say who runs the work. The kernel
/// releases it when the process exits by any means; it is close-on-exec, so no process an activity starts keeps it.
export class work_lock {
  int _descriptor{-1};

  explicit work_lock(int descriptor) noexcept;

public:
  work_lock(work_lock const&)                    = delete;
  auto operator=(work_lock const&) -> work_lock& = delete;
  /// Moves a lock.
  /// @param other The lock to move from; it holds nothing after.
  work_lock(work_lock&& other) noexcept;
  auto operator=(work_lock&&) -> work_lock& = delete;
  /// Releases the lock.
  ~work_lock();

  /// Takes the lock for @p database, without waiting, and writes @p holder into it.
  /// @param database The engine database.
  /// @param holder What holds it, such as `centuriond` or `centurion delivery start --wait, in-process`.
  /// @return The lock, or the message: `conflict: ...` naming the holder when another process holds it.
  [[nodiscard]] static auto take(std::filesystem::path const& database, std::string_view holder)
      -> std::expected<work_lock, std::string>;

  /// The holder another process wrote into @p database's lock file, as `pid N (what)`, or none.
  /// @param database The engine database.
  /// @return The holder, or none when the file is missing or names none.
  [[nodiscard]] static auto holder(std::filesystem::path const& database) -> std::optional<std::string>;
};

/// How an eval's own runtime differs from `centuriond`'s.
export struct eval_runtime {
  bool                  replay_{true}; ///< A replay runtime answers turns from `recordings_` and calls no model; otherwise live.
  std::filesystem::path recordings_;   ///< A replay runtime's recordings file; a file that is not there holds no recording.
  std::filesystem::path store_file_;   ///< Centurion's store of this eval, whatever `CENTURION_STORE` says.
  /// A live runtime's model for each vendor, in place of the one a turn asks for (`--model`).
  std::map<std::string, std::string, std::less<>> models_;
  /// Where the store capability finds each case's own run; the caller binds it once its runtime is open.
  std::shared_ptr<capabilities::store_capability::child_runs> children_;
};

/// Composes Centurion for an eval's own database, as `compose` does for the daemon's, except for `turn.call`: a replay runtime
/// has the replay substitute and no CLI or API key, and `agent.run` and `session.run` fail `not_replayable`; a live
/// runtime has the real capability, with the `--model` overrides in front of it. The runtime is never `centuriond`'s: the
/// caller names a database nothing else serves, and the store is its own file.
/// @param database The eval's engine database.
/// @param eval How it differs.
/// @return The composition, or the first registration's error, or the recordings' error.
export [[nodiscard]] auto compose_eval(std::filesystem::path const& database, eval_runtime const& eval)
    -> std::expected<composition, std::string>;

/// The read operation that answers the caller's own actor and its grants: `{}` to `{"actor": ...}`.
export inline constexpr std::string_view actor_grants_operation = "centurion.actor.grants";
/// The read operation that lists every actor and its grants: `{}` to `{"actors": [...]}`.
export inline constexpr std::string_view actor_list_operation = "centurion.actor.list";
/// The mutation that adds an actor: `{kind, name, principal | bundle, acts_for?, request_key}` (`acts_for` makes a person
/// delegated, speaking for the person of that principal) to
/// `{"actor": ..., "added": bool}`.
export inline constexpr std::string_view actor_add_operation = "centurion.actor.add";
/// The mutation that grants actions: `{name, kind?, actions, request_key}` to
/// `{"actor": ..., "granted": [...]}`.
export inline constexpr std::string_view actor_grant_operation = "centurion.actor.grant";
/// The mutation that revokes actions: `{name, kind?, actions, request_key}` to
/// `{"actor": ..., "revoked": [...]}`.
export inline constexpr std::string_view actor_revoke_operation = "centurion.actor.revoke";

/// Whether @p operation reads only: `centurion.actor.grants` and `centurion.actor.list`.
/// @param operation The operation's name.
/// @return Whether it is a read.
export [[nodiscard]] auto actor_operation_reads(std::string_view operation) -> bool;

/// Runs one of Centurion's actor operations over an open store, as @p principal: the handler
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

/// The mutation that answers a gate: `{target, gate?, decision | answer, reason?, request_key}` to the answer. An
/// approval gate takes `decision` and a person who is not delegated; a question gate takes `answer` and the grant
/// `question.answer`.
export inline constexpr std::string_view gate_answer_operation = "centurion.gate.answer";
/// The mutation that steers a run: `{run_id, note, request_key}` to the note and the signal.
export inline constexpr std::string_view steer_operation = "centurion.steer";
/// The mutation that sends one batch of comments on a spec version and answers the spec gate `revise` with it:
/// `{run_id, conductor_run_id?, blob, comments, request_key}` to the batch and the answer.
export inline constexpr std::string_view spec_send_operation = "centurion.spec.send";
/// The mutation that marks a spec version ready: `{run_id, conductor_run_id?, blob, request_key}` to the
/// verdict and, for the current version, the signal.
export inline constexpr std::string_view spec_ready_operation = "centurion.spec.ready";
/// The signal a ready verdict travels in to the conductor, `{verdict_id, blob}`, which `wf.ready()` drains;
/// `lua/workflow.lua` exports the same name as `wf.READY_SIGNAL`.
export inline constexpr std::string_view ready_signal = "spec.ready";
/// The signal a steering note's id travels in, which `wf.steering()` drains; `lua/workflow.lua`
/// exports the same name as `wf.STEER_SIGNAL`.
export inline constexpr std::string_view steer_signal = "centurion.steer";

/// The read that gives a run by its id: `{run_id}` to `centurion.run.v1`, its status, step, result and pending gates.
export inline constexpr std::string_view run_get_operation = "centurion.run.get";

/// One interaction pending for the caller, as a write operation reads it to find a gate.
export struct pending_interaction {
  std::string id_;     ///< The interaction.
  std::string run_id_; ///< The run that asked it.
  std::string type_;   ///< `question`, `approval` or `choice`.
  std::string prompt_; ///< The prompt, compared whole with a gate's reference and never parsed.
};

/// What binds a serving runtime to something that acts through it, for as long as this lives: `bind_review` and
/// `bind_starts` return one. A runtime that serves nothing to bind gets an empty one. Release it before the runtime is
/// destroyed, after it stopped.
export class review_binding {
  std::function<void()> _release;

public:
  review_binding() = default;
  /// Takes the action that releases the binding.
  /// @param release Called once, when the binding is released.
  explicit review_binding(std::function<void()> release) : _release(std::move(release)) {
  }
  review_binding(review_binding const&)                    = delete;
  auto operator=(review_binding const&) -> review_binding& = delete;
  /// Moves the binding.
  /// @param other The binding to move from; it then releases nothing.
  review_binding(review_binding&& other) noexcept : _release(std::exchange(other._release, {})) {
  }
  /// Releases this binding, then takes over @p other's.
  /// @param other The binding to move from; it then releases nothing.
  /// @return This binding.
  auto operator=(review_binding&& other) noexcept -> review_binding& {
    if (this != &other) {
      reset();
      _release = std::exchange(other._release, {});
    }
    return *this;
  }
  ~review_binding() {
    reset();
  }
  /// Releases the binding now.
  auto reset() -> void {
    if (auto release = std::exchange(_release, {})) {
      release();
    }
  }
};

/// A run whose start waits, or waited, for a person.
export struct held_run {
  std::string                                  interaction_;      ///< The question.
  bool                                         waiting_{};        ///< It is not answered yet.
  std::vector<engine::store::capability_grant> grants_;           ///< What the run holds once admitted.
  std::string                                  bundle_name_{};    ///< The run's bundle.
  std::uint64_t                                bundle_version_{}; ///< Its version.
  engine::runtime::bundle_content              content_{};        ///< Its digests now, read while it waits.
};

/// The engine as a write operation's caller reaches it: what the caller may read of its runs, and
/// the answer and the signal it sends as itself. `centuriond` implements it over the consumer operation's context;
/// the CLI's `--local` over the runtime in its own process. Every failure carries the protocol's codes.
export class run_engine {
public:
  virtual ~run_engine() = default;

  /// The interactions pending in the runs the caller owns.
  /// @return The interactions, or a failure.
  [[nodiscard]] virtual auto pending() -> std::expected<std::vector<pending_interaction>, engine::wire::failure> = 0;

  /// The parent of a run the caller owns.
  /// @param run_id The run.
  /// @return The parent's id, empty for a root; none when the run does not exist or the caller does not own it.
  [[nodiscard]] virtual auto parent(std::string_view run_id)
      -> std::expected<std::optional<std::string>, engine::wire::failure> = 0;

  /// Answers an interaction as the caller: `interaction.answer`, with the engine's ownership check and request ledger.
  /// @param interaction_id The interaction.
  /// @param answer_json The answer, a JSON value.
  /// @param request_key The request key, under the caller's principal.
  /// @return `interaction.answer`'s result JSON, or its failure.
  [[nodiscard]] virtual auto answer(std::string_view interaction_id, std::string_view answer_json, std::string_view request_key)
      -> std::expected<std::string, engine::wire::failure> = 0;

  /// Signals a run as the caller: `run.signal`.
  /// @param run_id The run.
  /// @param name The signal's name.
  /// @param payload_json The payload, a JSON value.
  /// @param request_key The request key, under the caller's principal.
  /// @return `run.signal`'s result JSON, or its failure.
  [[nodiscard]] virtual auto signal(std::string_view run_id, std::string_view name, std::string_view payload_json,
                                    std::string_view request_key) -> std::expected<std::string, engine::wire::failure> = 0;

  /// The engine as another principal reaches it, for a delegated actor acting for that person.
  /// @param principal The person's principal.
  /// @return The engine, or null when this one cannot reach it.
  [[nodiscard]] virtual auto acting_for([[maybe_unused]] std::string_view principal) -> std::unique_ptr<run_engine> {
    return nullptr;
  }

  /// The hold of a run the caller owns.
  /// @param run_id The run.
  /// @return The hold; none when the run's start was never held or the caller does not own it.
  [[nodiscard]] virtual auto held_start([[maybe_unused]] std::string_view run_id)
      -> std::expected<std::optional<held_run>, engine::wire::failure> {
    return std::optional<held_run>{};
  }

  /// Admits or refuses a held start: the only answer the engine takes for its question.
  /// @param run_id The run.
  /// @param admit Whether the run may start.
  /// @param request_key The request key, under the caller's principal.
  /// @return Success, or the engine's refusal.
  [[nodiscard]] virtual auto settle_start([[maybe_unused]] std::string_view run_id, [[maybe_unused]] bool admit,
                                          [[maybe_unused]] std::string_view request_key)
      -> std::expected<void, engine::wire::failure> {
    return std::unexpected(engine::wire::failure{.code_         = engine::wire::status::unsupported,
                                                 .message_      = "this process cannot answer a held start",
                                                 .details_json_ = "{}"});
  }

  /// How long an approval through this engine waits for another writer of `config.toml`.
  /// @return The longest wait.
  [[nodiscard]] virtual auto list_wait() const -> std::chrono::milliseconds {
    return std::chrono::milliseconds{60'000};
  }

  /// How an interaction of a run the caller owns ended.
  /// @param interaction_id The interaction.
  /// @return `answered`, `cancelled` or `expired`; none when it is pending, unknown or another's.
  [[nodiscard]] virtual auto closed([[maybe_unused]] std::string_view interaction_id) -> std::optional<std::string> {
    return std::nullopt;
  }
};

/// Lets the write operations served for @p database answer held starts through @p host, for as long as the result
/// lives. Release it before the runtime is destroyed.
/// @param host The serving runtime.
/// @param database The database its operations are served for.
/// @return The binding.
export [[nodiscard]] auto bind_starts(engine::runtime::runtime& host, std::filesystem::path const& database) -> review_binding;

/// The engine of this process as @p principal reaches it: the runtime's own repositories, answer and signal, with the
/// results and failures `centuriond` gives. The route `--local` takes.
/// @param host The runtime; must outlive the result.
/// @param principal The caller's principal.
/// @return The engine.
export [[nodiscard]] auto in_process_engine(engine::runtime::runtime& host, std::string principal) -> std::unique_ptr<run_engine>;

/// Runs one of Centurion's write operations as @p principal: the handler `centuriond` serves, and
/// the one the CLI runs in this process with `--local`.
///
/// Each resolves the principal to a person (none: `not_found`), checks the run through @p on (a run the caller does not
/// own: `not_found`), checks the grant (`begin` for the `spec` gate, `gate.answer` for the others, `steer`; missing:
/// `invalid` with `details.reason = "not_granted"`), writes the store row and its action record in state `pending` in one
/// transaction keyed by the request key, acts on the run through @p on with a decision and ids only, and sets the record
/// `delivered`, or `failed` with the engine's code. A refusal before the write writes nothing. A retry under the same
/// request key and content finds its rows and acts again, which the engine replays; other content under the key is
/// `conflict`. `centurion.gate.answer` accepts only `approve` and `reject` (another decision: `invalid` with
/// `details.reason = "decision"`). Args are closed.
/// @param target An open writer of Centurion's store.
/// @param principal The caller's principal.
/// @param on The engine, as the caller.
/// `centurion.spec.send` takes `comment`, applies `annotate send`'s refusals (`no_revise_gate`, `ambiguous_gate`,
/// `too_many_comments`, `batch_too_large`, `no_version`, `stale_version`) and refuses a version a delivered ready verdict
/// closed (`conflict`, `version_ready`); it writes the batch, its `revise` attempt and its action record in one
/// transaction and answers the gate with the decision and the ids. `centurion.spec.ready` takes `ready`, records the
/// verdict and, for the conductor's current version only, signals the conductor `ready_signal` with `{verdict_id, blob}`;
/// a superseded version's verdict is recorded and sends nothing. Neither answers the spec gate with a ready.
/// @param operation `gate_answer_operation`, `steer_operation`, `spec_send_operation` or `spec_ready_operation`.
/// @param args_json The args, a JSON object with `request_key`.
/// @return The result JSON, or a failure with one of the protocol's codes.
export [[nodiscard]] auto write_operation(store::database& target, std::string_view principal, run_engine& on,
                                          std::string_view operation, std::string_view args_json)
    -> std::expected<std::string, engine::wire::failure>;

/// Who calls a write operation: a person, by the principal a socket caller sent or
/// the CLI runs as; or a workflow, by the bundle of the calling run, which only the capability `spec.review` names, from the
/// capability call context and never from an input or a scope.
export struct write_caller {
  /// The principal the engine is reached as: the person's own, or for a workflow the principal that owns the calling run's
  /// root, so the engine's ownership check applies to the run acted on.
  std::string principal_;
  /// The calling run's bundle, for a workflow; none for a person.
  std::optional<std::string> bundle_;
  /// Where the call came from, recorded with the action: `daemon`, `local` or `workflow`.
  std::string source_{"local"};
};

/// Runs one of Centurion's write operations as @p who: the same handlers, grant checks, store rows and action records as the
/// overload that takes a principal, which is this one for a person. For a workflow the actor is the workflow its bundle maps
/// to (none: `not_found`), the action record names no principal, the batch's `by_claimed` is the bundle, and the ids derived
/// from the request key (an answer attempt's, a verdict's) are keyed by the bundle instead of a principal.
/// @param target An open writer of Centurion's store.
/// @param who The caller.
/// @param on The engine, as `who.principal_`.
/// @param operation `gate_answer_operation`, `steer_operation`, `spec_send_operation` or `spec_ready_operation`.
/// @param args_json The args, a JSON object with `request_key`.
/// @return The result JSON, or a failure with one of the protocol's codes.
export [[nodiscard]] auto write_operation(store::database& target, write_caller const& who, run_engine& on,
                                          std::string_view operation, std::string_view args_json)
    -> std::expected<std::string, engine::wire::failure>;

/// The capability a reviewer workflow acts through, behind the Lua activity `centurion.review@1`.
export inline constexpr std::string_view review_capability_name = "spec.review";

/// Registers and authorizes the activity `centurion.review@1` in @p registry, a Lua activity over the capability
/// `spec.review`, and adds that capability to @p options, with a grant policy that refuses a `spec.review` grant with any
/// limit, on top of the policy @p options already holds.
///
/// A call's input is closed: `{"op":"send", run_id, conductor_run_id?, blob, comments}`, `{"op":"ready", run_id,
/// conductor_run_id?, blob}` or `{"op":"answer", target, gate?, decision, reason?}`, run as `centurion.spec.send`,
/// `centurion.spec.ready` and `centurion.gate.answer` by the same handlers, as the workflow actor the calling run's bundle
/// maps to. The call is admitted only when the run's code and whoever fixed its grants were installed from a file. The
/// engine is reached as the principal that owns the calling run's root, so a run that principal does not own is
/// `not_found`. The request key derives from the activity and the call's position, so a retried activity replays its
/// action. A call returns the operation's result, or `{"error": code, "reason": reason, "message": text}` for a refusal;
/// `unavailable` fails the call retryable. The capability acts only through a runtime `bind_review` bound: a call in a
/// process with none fails `review_unavailable`.
/// @param registry The registry the runtime serves.
/// @param options The runtime options to add the capability to; their database names Centurion's store.
/// @return Success, or the registration's error.
export [[nodiscard]] auto add_review(engine::extension::registry& registry, engine::runtime::runtime_options& options)
    -> std::expected<void, std::string>;

/// Binds the `spec.review` capability of @p host to it (see `review_binding`).
/// @param host The runtime; must outlive the binding.
/// @return The binding, or an error when the capability is already bound, to this runtime or another.
export [[nodiscard]] auto bind_review(engine::runtime::runtime& host) -> std::expected<review_binding, std::string>;

/// The read that lists a run's workspace: `{run_id, at?}` to its file set, live or at a spec version.
export inline constexpr std::string_view workspace_tree_operation = "centurion.workspace.tree";
/// The read that answers one file of a run's workspace: `{run_id, path, at?}` to its contents and
/// state.
export inline constexpr std::string_view workspace_file_operation = "centurion.workspace.file";
/// The largest file `centurion.workspace.file` answers: 1 MiB; a larger one is refused `too_large`.
export inline constexpr std::uint64_t workspace_max_file_bytes = 1'048'576;
/// The most entries `centurion.workspace.tree` lists, in byte order, before it says `truncated`.
export inline constexpr std::size_t workspace_max_entries = 10'000;
/// The most bytes of a path a workspace operation takes or lists; a longer listed one is cut.
export inline constexpr std::size_t workspace_max_path_bytes = 1'024;

/// What a workspace read reaches, as the caller: the run tree it may see, Centurion's store and the worktrees.
export struct workspace_reach {
  /// The root run of a run the caller owns: `owned_run(run_id)`, then `owned_run` of its root. A run
  /// the caller does not own, or whose root it does not own, is `not_found`.
  std::function<std::expected<std::string, engine::wire::failure>(std::string_view run_id)> root_of_;
  /// Opens Centurion's store to read, only for a read at a spec version; none when the store does not exist yet.
  std::function<std::expected<std::optional<store::database>, engine::wire::failure>()> open_store_;
  /// The worktrees' root; empty: `CENTURION_WORKTREES`, else `$HOME/.local/state/centurion/worktrees`.
  std::filesystem::path worktrees_root_{};
  /// Absolute `git`; empty: `/usr/bin/git`.
  std::filesystem::path git_{};
  /// The repository the root run's worktree is cut from, as its grants name it: asked of the run, never of the worktree. A
  /// root with none has no readable worktree.
  std::function<std::optional<std::filesystem::path>(std::string_view root_run_id)> repository_of_{};
};

/// Runs `centurion.workspace.tree` or `centurion.workspace.file`: the handler `centuriond`
/// serves, on its read pool and on a read-only socket too. It writes nothing: no store row, no history event, no effect.
///
/// The run is resolved to its root through @p reach, whose worktree is `<worktrees root>/<root_run_id>`. Live, the file set
/// is `git ls-files --cached --others --exclude-standard` in the worktree with the snapshot's hardened git: tracked files
/// and untracked files that are not ignored, never `.git`. `tree` answers `{root_run_id, state, files, truncated}`, `state`
/// `live` or `no_worktree`, each entry `{path, size, kind, tracked}` (`kind` `file`, `symlink` or `missing`; a path over
/// 1,024 bytes cut and marked `path_truncated`). `file` refuses a path `invalid` (`path_refused`) when it is empty,
/// absolute, over 1,024 bytes, holds a NUL or a `.` or `..` segment; answers `not_found` for a path outside the file set;
/// refuses `outside_worktree` when its real path leaves the worktree, `target_refused` when that real path is under `.git`
/// or not itself in the file set, `not_a_file` unless it opens with `O_NOFOLLOW` as a regular file, and `too_large` over
/// 1 MiB; else answers `{path, state: "live", bytes, sha256, encoding, text?}`.
///
/// With `at = {revision, conductor_run_id?}` both answer as at that spec version: the spec file from
/// `spec_versions.text` (`exact`, source `spec_version`); other files from the latest snapshot under the root recorded at or
/// before the version and git (`exact`, source `git`), else `diff_only` with the snapshot's hunk, `not_recorded` or
/// `no_snapshot`. A version that is not recorded is `not_found`; `at` without a conductor where several recorded versions is
/// `invalid` (`conductor_required`). Args are closed.
/// @param reach The caller's reach.
/// @param operation `workspace_tree_operation` or `workspace_file_operation`.
/// @param args_json The args, a JSON object.
/// @return The result JSON, or a failure with one of the protocol's codes.
export [[nodiscard]] auto workspace_operation(workspace_reach const& reach, std::string_view operation,
                                              std::string_view args_json) -> std::expected<std::string, engine::wire::failure>;

/// The stream that follows a run's workspace: `{run_id}` to a `tree` event, then one `added`, `changed`
/// or `removed` event per change.
export inline constexpr std::string_view workspace_watch_operation = "centurion.workspace.watch";
/// How often a watched root's file set is listed and `lstat`ed: once a second.
export inline constexpr std::chrono::milliseconds workspace_watch_interval{std::chrono::seconds{1}};
/// The most change events kept for one watched root, shared by its watches; a watch that falls further behind is sent the
/// whole `tree` again.
export inline constexpr std::size_t workspace_watch_backlog = 1'024;
/// The most change events one poll of a watch sends; past it the watch is sent the whole `tree` instead, so a poll never
/// outruns the daemon's follow queue.
export inline constexpr std::size_t workspace_watch_batch = 256;

/// One poll of an open watch: the events to send now, in order, each a JSON object; none when nothing changed.
export using workspace_watch_poll = std::function<std::expected<std::vector<std::string>, engine::wire::failure>()>;

/// Opens `centurion.workspace.watch`: the handler `centuriond` serves as a stream, polled on its read
/// pool. It writes nothing.
///
/// The run is resolved to its root through @p reach, as `workspace_operation` resolves it; a run the caller cannot see is
/// `not_found`, and args other than `run_id` are `invalid`. Every watch of one root shares one poller, which lists the file
/// set and `lstat`s each entry when a watch polls and three quarters of @p interval have passed since its last listing
/// ended, so a watch the daemon polls once an interval sees each listing; there is no thread of its own, and the poller is
/// gone when the last watch of its root is. An entry is keyed by (path, size, mtime, kind, tracked); a regular
/// file of at most 1 MiB whose size or mtime moved is hashed, and reported only when its SHA-256 differs.
///
/// The first poll sends `{type: "tree", state, files, truncated}` (`state` `live` or `no_worktree`, `files` as
/// `centurion.workspace.tree` lists them). Each later poll sends the changes since the watch's last poll: `{type: "added"
/// | "changed", path, size, kind, tracked, sha256?}` and `{type: "removed", path}`. When the worktree appears or goes, when
/// the watch fell behind the root's backlog, or when more than `workspace_watch_batch` changes wait, it sends a `tree`
/// again. A git listing that fails is skipped until the next poll.
/// @param reach The caller's reach: its run resolution is used during this call only; the poller keeps its git and its
///        worktrees root.
/// @param args_json The args, a JSON object.
/// @param interval How often the root's poller lists the worktree; the first watch of a root sets it.
/// @return The watch's poll, or a failure with one of the protocol's codes.
export [[nodiscard]] auto open_workspace_watch(workspace_reach const& reach, std::string_view args_json,
                                               std::chrono::milliseconds interval = workspace_watch_interval)
    -> std::expected<workspace_watch_poll, engine::wire::failure>;

/// Returns how many roots a watch polls now in this process.
/// @return The number of live pollers.
export [[nodiscard]] auto workspace_pollers() -> std::size_t;

/// The operations Centurion serves on its daemon, beside the engine's: the actor operations,
/// the write operations `centurion.gate.answer`, `centurion.steer`, `centurion.spec.send` and
/// `centurion.spec.ready`, the workspace reads `centurion.workspace.tree` and `centurion.workspace.file` and the
/// stream `centurion.workspace.watch`. Each opens Centurion's
/// store for @p database for the call: a read with a reader, which changes nothing; a mutation with a writer that never
/// migrates, since `serve` migrated the store before it took the lock.
/// @param database The engine database the daemon serves.
/// @return The operations.
export [[nodiscard]] auto operations(std::filesystem::path const& database) -> std::vector<engine::transport::consumer_operation>;

/// Opens Centurion's store for one `centurion.*` operation call: the file `store::environment_location` names for
/// @p database (`CENTURION_STORE`, or the engine file's stem plus `-store.db`). The store is Centurion's own file, not
/// the engine database the daemon serves, so each call opens it for itself, as little as the call needs. A read opens a
/// reader, which changes nothing and does not create the file; a mutation opens a writer that never migrates
/// (`migration_mode::require`), since `serve` migrated the store before it took the lock. Module-internal.
/// @param database The engine database the daemon serves.
/// @param reads Whether the call only reads.
/// @return The connection; `unavailable` with reason `store_unavailable` when no store is configured or, for a read, the
///         file does not exist yet; or the store's failure as the protocol's code for it.
[[nodiscard]] auto open_call_store(std::filesystem::path const& database, bool reads)
    -> std::expected<store::database, engine::wire::failure>;

/// The write operations that `operations` serves, over the consumer operation's context. Module-internal.
/// @param database The engine database the daemon serves.
/// @return The operations.
[[nodiscard]] auto write_operations(std::filesystem::path const& database) -> std::vector<engine::transport::consumer_operation>;

/// The read `centurion.run.get` that `operations` serves. Module-internal.
/// @param database The engine database the daemon serves.
/// @return The operations.
[[nodiscard]] auto run_operations(std::filesystem::path const& database) -> std::vector<engine::transport::consumer_operation>;

/// The workspace reads and the watch that `operations` serves, over the consumer operation's context.
/// Module-internal.
/// @param database The engine database the daemon serves.
/// @return The operations.
[[nodiscard]] auto workspace_operations(std::filesystem::path const& database)
    -> std::vector<engine::transport::consumer_operation>;

/// The span every `centurion.*` operation gets on `centuriond`.
export inline constexpr std::string_view operation_span = "centurion.operation";

/// Runs one `centurion.*` operation call through @p body and observes it: a
/// `centurion.operation` span with the operation, the actor's kind and id, the grant, the run and the outcome
/// (`accepted`, or the refusal's code and reason), in the run's trace when the call names a run; the histogram
/// `centurion.operation.duration` by operation and outcome; and a `centurion.operation` log record, info when accepted and
/// warn when refused, carrying the same fields and the span's trace and span ids. Workspace operations carry the SHA-256
/// of a path, never the path. Nothing of the arguments or the result is copied but ids, names and counts.
/// @param operation The operation's name.
/// @param args_json The call's arguments, read only for the run and a path's digest.
/// @param body The handler.
/// @return What @p body returned.
export auto observed_call(std::string_view operation, std::string_view args_json,
                          std::function<std::expected<std::string, engine::wire::failure>()> const& body)
    -> std::expected<std::string, engine::wire::failure>;

/// Wraps each of @p served with `observed_call`, a stream's opening included. Module-internal.
/// @param served The operations.
/// @return The same operations, observed.
[[nodiscard]] auto observe_operations(std::vector<engine::transport::consumer_operation> served)
    -> std::vector<engine::transport::consumer_operation>;

/// Notes, for the operation call running on this thread, the actor it resolved to. Module-internal.
/// @param who The actor.
auto note_actor(store::actor const& who) -> void;

/// Notes, for the operation call running on this thread, the grant it checked. Module-internal.
/// @param grant The action.
auto note_grant(std::string_view grant) -> void;

/// Notes, for the operation call running on this thread, the run it acts on and that run's root. Module-internal.
/// @param run The run.
/// @param root Its root run.
auto note_run(std::string_view run, std::string_view root) -> void;

/// Notes, for the operation call running on this thread, when the gate it answers was opened. Module-internal.
/// @param opened_at_ms When the gate was first recorded, in milliseconds since the epoch.
auto note_gate_opened(std::int64_t opened_at_ms) -> void;

/// Counts one daemon start, `on_demand` or `long_running`, in `centurion.daemon.starts`.
/// @param mode How the daemon was started.
export auto count_daemon_start(std::string_view mode) -> void;

/// Counts one daemon retirement in `centurion.daemon.retirements`.
/// @param reason `idle`, `stop`, `signal` or `error`.
export auto count_daemon_retirement(std::string_view reason) -> void;

/// Logs that the daemon is retiring, with the reason from the same closed set as the counter.
/// @param reason `idle`, `stop`, `signal` or `error`; anything else is logged as `other`.
export auto log_daemon_retiring(std::string_view reason) -> void;

/// Logs what an accepted write operation did: a gate answered, steering sent, a spec batch sent, a
/// ready verdict recorded, with ids only. Module-internal.
/// @param operation The write operation.
/// @param result_json Its result.
auto log_write(std::string_view operation, std::string_view result_json) -> void;

/// The server options a Centurion daemon serves with before the command line's own: `interaction.answer` and
/// `run.signal` withheld from every socket caller, Centurion's `operations` for @p database, and
/// `server_name`.
/// @param database The engine database the daemon serves.
/// @return The options.
export [[nodiscard]] auto serve_options(std::filesystem::path const& database) -> engine::transport::serve_options;

/// The values of `serve`, read from its command line.
struct serve_values {
  std::optional<std::string_view>          socket_;            ///< `--socket`, when given.
  std::uint64_t                            max_frame_bytes_{}; ///< `--max-frame-bytes`.
  std::optional<std::chrono::milliseconds> idle_exit_;         ///< `--idle-exit`, when given.
};

/// The values of `serve stop`.
struct serve_stop_values {
  std::uint64_t timeout_{}; ///< `--timeout`, in seconds.
};

/// Runs `serve`: takes the start lock (`<database>.centuriond.lock`, held until it exits; another `centuriond` starting or
/// serving the database makes it exit 1 with `conflict` at once), migrates Centurion's store, then takes the daemon lock,
/// recovers, and serves `serve_options` until interrupted, stopped with `daemon.stop`, or idle for `--idle-exit`.
/// A store it cannot migrate (written by a newer Centurion, or of another engine database) exits 2 before the
/// daemon lock is taken.
/// @param invocation The context.
/// @param values The command's values.
/// @return The command's exit code.
auto serve(engine::commands::context& invocation, serve_values const& values) -> engine::commands::exit_code;

/// Runs `serve status`: reaches the daemon that serves the database, as the engine's does.
/// @param invocation The context.
/// @return The command's exit code.
auto serve_status(engine::commands::context& invocation) -> engine::commands::exit_code;

/// Runs `serve stop`: stops the daemon that serves the database and waits for it to exit, as the engine's does.
/// @param invocation The context.
/// @param values The command's values.
/// @return The command's exit code.
auto serve_stop(engine::commands::context& invocation, serve_stop_values const& values) -> engine::commands::exit_code;

/// `serve`, `serve status` and `serve stop`, for a tree's root, in the capacity profile @p Caps: the commands of `centuriond`
/// and, as an alias, of `centurion`. Their handlers are `serve_handlers`.
/// @tparam Caps The capacity profile of the tree; its `max_text_` holds `serve`'s help, 192 characters, and its `max_name_`
/// the longest name or value, `CENTURION_DATABASE` (18 characters).
/// @return The subtree.
export template <etcli::capacities Caps> [[nodiscard]] consteval auto serve_family() -> etcli::command_tree<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::cmd(
      {.name_    = "serve",
       .summary_ = "migrate Centurion's store, take the daemon lock, recover, then run workflows and serve the socket, with "
                   "interaction.answer and run.signal withheld, until interrupted or, with --idle-exit, idle",
       .options_ = profile::options(
           profile::opt({.long_name_   = "--socket",
                         .description_ = "socket path (default: <database>.sock)",
                         .value_       = etcli::value_kind::path,
                         .validator_   = engine::commands::non_empty}),
           profile::opt({.long_name_     = "--max-frame-bytes",
                         .description_   = "largest protocol frame, at most 64 MiB",
                         .value_         = etcli::value_kind::unsigned_integer,
                         .default_value_ = "8388608"}),
           profile::opt({.long_name_ = "--idle-exit",
                         .description_ =
                             "retire once idle for this long, such as 0, 500ms, 60s or 5m (default: never, a long-running "
                             "daemon)",
                         .value_ = etcli::value_kind::duration})),
       .subcommands_ = profile::subcommands(
           profile::cmd({.name_    = "status",
                         .summary_ = "show the daemon serving the database: its mode, why it is still up, and its holds"}),
           profile::cmd({.name_    = "stop",
                         .summary_ = "stop the daemon serving the database, held or busy, and wait for it to exit",
                         .options_ = profile::options(profile::opt({.long_name_     = "--timeout",
                                                                    .description_   = "seconds to wait for it to exit",
                                                                    .value_         = etcli::value_kind::unsigned_integer,
                                                                    .default_value_ = "30"}))}))});
}

/// The handlers of the `serve` commands, bound to @p host, for `engine::commands::handlers_of`. The tree must declare
/// `serve_family()` under its root.
/// @param host The session.
/// @return The entries.
export [[nodiscard]] inline auto serve_handlers(engine::commands::session& host) {
  namespace cmd = engine::commands;
  return std::tuple{
      etcli::on<"serve">(cmd::handle(
          host, &serve,
          [](auto const& call) {
            return serve_values{
                .socket_          = cmd::given<"--socket">(call) ? std::optional{cmd::field<"--socket">(call)} : std::nullopt,
                .max_frame_bytes_ = cmd::field<"--max-frame-bytes">(call),
                .idle_exit_ =
                    cmd::given<"--idle-exit">(call)
                        ? std::optional{std::chrono::duration_cast<std::chrono::milliseconds>(cmd::field<"--idle-exit">(call))}
                        : std::nullopt};
          })),
      etcli::on<"serve status">(cmd::handle(host, &serve_status)),
      etcli::on<"serve stop">(
          cmd::handle(host, &serve_stop, [](auto const& call) { return serve_stop_values{cmd::field<"--timeout">(call)}; })),
  };
}

/// `centuriond`'s capacity profile: the root, `serve`, `serve status` and `serve stop`, with `serve`'s help whole in
/// `max_text_`. `max_name_` holds the longest name or value, the variable `CENTURION_DATABASE` (18 characters).
export inline constexpr etcli::capacities command_capacities{.max_name_          = 18,
                                                             .max_text_          = 200,
                                                             .max_aliases_       = 1,
                                                             .max_candidates_    = 3,
                                                             .max_options_       = 5,
                                                             .max_positionals_   = 1,
                                                             .max_group_members_ = 2,
                                                             .max_constraints_   = 1,
                                                             .max_children_      = 2,
                                                             .max_nodes_         = 4};

/// The declaration helpers of that profile.
export using command_declare = engine::commands::declare_for<command_capacities>;

/// `centuriond`'s defaults for the options in its tree: the database `$CENTURION_DATABASE` (its own default is read when the
/// command line runs; see `environment`), as principal `local`, and `--daemon join`, which a `serve` command never reads.
export inline constexpr engine::commands::tree_defaults command_defaults{.database_variable_ = "CENTURION_DATABASE",
                                                                         .database_file_     = "",
                                                                         .principal_         = "local",
                                                                         .daemon_mode_ = engine::commands::daemon_mode::join};

/// The command tree of `centuriond`: the global options and the `serve` commands. A constant, so a test can list its commands
/// and options.
export inline constexpr auto command_tree =
    command_declare::cmd({.name_        = "centuriond",
                          .summary_     = "Centurion's daemon: the engine's daemon over Centurion",
                          .options_     = engine::commands::global_options<command_defaults, command_capacities>(),
                          .subcommands_ = command_declare::subcommands(serve_family<command_capacities>())});

/// A command line of `centuriond` over a runtime composition, to run.
export class application {
public:
  /// Makes the application over @p base.
  /// @param base The composition every invocation starts from (`compose`'s `options_`).
  explicit application(engine::runtime::runtime_options base);

  /// Runs the command line @p argv selects.
  /// @param argv The program name, then its arguments (`serve_arguments` puts `serve` in place of an absent command).
  /// @param out Standard output.
  /// @param err Standard error.
  /// @return The command's exit code (the engine's docs/cli.md, "Exit codes").
  [[nodiscard]] auto run(std::span<char const* const> argv, std::ostream& out, std::ostream& err) const -> int;

private:
  engine::runtime::runtime_options _base;
};

/// Builds `centuriond`'s application.
/// @param base The composition every invocation starts from.
/// @return The application.
export [[nodiscard]] auto make_application(engine::runtime::runtime_options const& base)
    -> std::expected<application, std::string>;

/// Returns `centuriond`'s arguments with `serve` in place: a command line whose first word after its global options is not
/// `serve`, such as the one a client that starts the daemon on demand gives (`centuriond --database X --idle-exit
/// 300000ms`), gets `serve` there. One that already says `serve` (`serve`, `serve status`, `serve stop`) is returned as it is.
/// @param argv The arguments, including the program name.
/// @return The arguments to run.
export [[nodiscard]] auto serve_arguments(std::span<char const* const> argv) -> std::vector<std::string>;

} // namespace centurion::daemon
