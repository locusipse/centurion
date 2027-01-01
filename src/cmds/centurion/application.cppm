/// @file
/// @brief Runs the `centurion` command tree: the engine's command families over Centurion's runtime options, plus `version`,
/// `run watch`, `run metrics`, `gate`, `steer`, `actor`, `annotate`, `delivery start`, `plan show`, `workspace history`, `pr
/// show`, `review show` and the rest of Centurion's own commands.
///
/// The tree is a compile-time constant (`centurion.cmd.centurion.tree`, re-exported here) and `application` builds the handler
/// table that goes with it. The engine's families (`db`, `bundle`, `script`, `definition`, `run`, `interaction`; the
/// engine's docs/cli.md) run with Centurion's activities registered, so a Lua loop that calls them runs from this
/// binary. `serve`, `serve status` and `serve stop` are `centuriond`'s: `centurion serve` runs the same
/// composition in the foreground. The database is `--database`, else `$CENTURION_DATABASE`, else the home's `config.toml`, else
/// `<home>/data/centurion.db`. A handler reads its command's typed values (`engine::commands::field`), so an integer,
/// a duration, a path or a choice of a wrong kind is a parse error, exit code 2, before any handler runs.
export module centurion.cmd.centurion.application;

export import centurion.cmd.centurion.tree;

import std;
import etcli;
import etcli.run;
import centurion.engine.client;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.daemon;
import centurion.host.recording;
import centurion.store;

namespace centurion::cmd::centurion {

/// @cond implementation
// What each command reads from its command line: typed, as the tree declares it. A text value borrows from the arguments, which
// outlive the command; an option that was not given is absent.

/// A command whose only value is a run.
struct run_argument {
  std::string_view run_; ///< The run identifier.
};

/// A command whose only value is a root run.
struct root_argument {
  std::string_view root_; ///< The root run's identifier.
};

/// `gate list`.
struct gate_list_arguments {
  std::string_view run_;        ///< The run, or with `--recorded` a root run's id.
  bool             recorded_{}; ///< `--recorded`.
};

/// `gate approve`, `gate reject` and `gate answer`.
struct gate_answer_arguments {
  std::string_view                target_;   ///< An interaction identifier, or a run.
  std::optional<std::string_view> gate_;     ///< `--gate`.
  std::optional<std::string_view> reason_;   ///< `--note` of an approval, `--reason` of a rejection.
  std::optional<std::string_view> key_;      ///< `--key`.
  bool                            local_{};  ///< `--local`.
  std::string_view                answer_{}; ///< `gate answer`'s answer.
};

/// `steer`.
struct steer_arguments {
  std::string_view                run_;     ///< The run.
  std::string_view                note_;    ///< The note.
  std::optional<std::string_view> key_;     ///< `--key`.
  bool                            local_{}; ///< `--local`.
};

/// `actor list`.
struct actor_list_arguments {
  bool local_{}; ///< `--local`.
};

/// `actor add`.
struct actor_add_arguments {
  std::string_view                kind_;          ///< `person` or `workflow`.
  std::string_view                name_;          ///< The actor's name.
  std::optional<std::string_view> for_principal_; ///< `--for-principal`.
  std::optional<std::string_view> acts_for_{};    ///< `--acts-for`.
  std::optional<std::string_view> bundle_;        ///< `--bundle`.
  std::optional<std::string_view> key_;           ///< `--key`.
  bool                            local_{};       ///< `--local`.
};

/// `actor grant` and `actor revoke`.
struct actor_change_arguments {
  std::string_view                name_;    ///< The actor's name.
  std::string_view                actions_; ///< The actions, comma-separated.
  std::optional<std::string_view> kind_;    ///< `--kind`.
  std::optional<std::string_view> key_;     ///< `--key`.
  bool                            local_{}; ///< `--local`.
};

/// `annotate show`.
struct annotate_show_arguments {
  std::string_view                run_;       ///< The run.
  std::optional<std::string_view> conductor_; ///< `--conductor`.
};

/// `annotate add`.
struct annotate_add_arguments {
  std::string_view                run_;         ///< The run.
  std::optional<std::string_view> conductor_;   ///< `--conductor`.
  std::string_view                kind_;        ///< `--kind`: `delete`, `insert`, `replace` or `remark`; empty when not given.
  std::string_view                lines_;       ///< `--lines`, empty when not given.
  std::string_view                text_;        ///< `--text`, empty when not given.
  std::optional<std::string_view> with_;        ///< `--with`.
  std::optional<std::string_view> requirement_; ///< `--requirement`.
};

/// `annotate drop`.
struct annotate_drop_arguments {
  std::string_view run_; ///< The run.
  std::string_view id_;  ///< The draft's id.
};

/// `annotate send`.
struct annotate_send_arguments {
  std::string_view run_;     ///< The run.
  bool             local_{}; ///< `--local`.
};

/// `spec ready`.
struct spec_ready_arguments {
  std::string_view                run_;       ///< The root run.
  std::optional<std::string_view> conductor_; ///< `--conductor`.
  std::optional<std::string_view> key_;       ///< `--key`.
  bool                            local_{};   ///< `--local`.
};

/// `delivery start`.
struct delivery_start_arguments {
  std::string_view                bundle_;            ///< The bundle: `name` or `name@version`.
  std::string_view                input_;             ///< `--input`, `{}` unless given.
  std::optional<std::string_view> key_;               ///< `--key`.
  bool                            wait_{};            ///< `--wait`.
  std::uint64_t                   timeout_seconds_{}; ///< `--timeout`.
  bool                            local_{};           ///< `--local`.
  std::optional<std::string_view> effects_;           ///< `--effects`.
  std::vector<std::string_view>   models_;            ///< Each `--model`.
  std::optional<std::string_view> resume_;            ///< `--resume`.
};

/// `plan show`.
struct plan_show_arguments {
  std::string_view             run_;      ///< The root run.
  std::optional<std::uint64_t> revision_; ///< `--revision`.
};

/// `workspace history`.
struct workspace_history_arguments {
  std::string_view                root_; ///< The root run.
  std::optional<std::string_view> run_;  ///< `--run`.
};

/// `recording export`.
struct recording_export_arguments {
  std::string_view                run_; ///< The root run.
  std::optional<std::string_view> out_; ///< `--out`.
};

/// `grant remove`.
struct grant_remove_arguments {
  std::optional<std::string_view> label_;    ///< One entry's label.
  std::optional<std::string_view> workflow_; ///< `--workflow`.
};

/// `eval`.
struct eval_arguments {
  bool                            live_{};         ///< `--live`.
  bool                            update_{};       ///< `--update`.
  std::vector<std::string_view>   models_;         ///< Each `--model`.
  std::optional<double>           max_usd_;        ///< `--max-usd`.
  std::optional<std::uint64_t>    concurrency_;    ///< `--concurrency`.
  std::optional<std::string_view> run_;            ///< `--run`.
  std::optional<std::string_view> out_;            ///< `--out`.
  bool                            verbose_{};      ///< `--verbose`.
  std::optional<std::string_view> new_;            ///< `--new`: the bundle's directory.
  std::vector<std::string_view>   packages_;       ///< The packages.
  std::vector<std::string_view>   allow_folders_;  ///< Each `--allow-folder`.
  std::vector<std::string_view>   allow_programs_; ///< Each `--allow-program`.
};

/// `pr show` and `request show`.
struct writer_arguments {
  std::string_view                run_;    ///< The root run.
  std::optional<std::string_view> writer_; ///< `--writer`.
};

/// `review show`.
struct review_show_arguments {
  std::string_view                run_;    ///< The root run.
  std::optional<std::string_view> writer_; ///< `--writer`.
  std::optional<std::uint64_t>    round_;  ///< `--round`.
};

/// `pool run`.
struct pool_run_arguments {
  std::optional<std::string_view> pool_;    ///< `--pool`.
  std::uint64_t                   slots_{}; ///< `--slots`.
  /// The words after `--`, which the tree never sees: a command line has any number of them, and options of its own.
  std::vector<std::string> const* command_{};
  int*                            status_{}; ///< Where the command leaves the status the process ends with.
};

/// Warns, before a command waits for a run, that it holds slots of pools on the run's database: a step of the run that
/// uses such a pool waits for them, and they are not given back before the run ends.
/// @param invocation The context.
auto warn_waiting_in_holder(engine::commands::context& invocation) -> void;

/// `terminal list`.
struct terminal_list_arguments {
  std::optional<std::string_view> target_; ///< The socket or the directory of evidence.
};

/// `terminal attach`.
struct terminal_attach_arguments {
  std::string_view                target_;  ///< A socket, an evidence directory or a session ID.
  std::optional<std::string_view> session_; ///< The session ID when a target is supplied.
};

/// `colours inspect`.
struct colours_inspect_arguments {
  std::string_view evidence_; ///< The private evidence directory.
};

/// `colours preflight`.
struct colours_preflight_arguments {
  std::string_view                submission_; ///< The reviewed submission file.
  std::string_view                evidence_;   ///< The new evidence directory.
  std::optional<std::string_view> sha256_;     ///< `--sha256`.
  std::string_view                profile_;    ///< `--profile`: `codex-interactive` or `codex-exec`.
};

/// `colours run-reviewed`.
struct colours_run_reviewed_arguments {
  std::string_view                submission_;       ///< The reviewed submission file.
  std::string_view                socket_;           ///< The Docker Unix socket.
  std::string_view                guest_;            ///< The prepared guest.
  std::string_view                evidence_;         ///< The new evidence directory.
  std::optional<std::string_view> sha256_;           ///< `--sha256`.
  std::string_view                profile_;          ///< `--profile`.
  std::optional<std::uint64_t>    estimated_cents_;  ///< `--estimated-cost-cents`.
  std::optional<std::uint64_t>    approved_cents_;   ///< `--approved-cost-cents`.
  std::optional<std::string_view> count_guest_;      ///< `--parallel-count-guest`.
  std::optional<std::string_view> green_guest_;      ///< `--parallel-green-guest`.
  bool                            live_terminals_{}; ///< `--live-terminals`.
};

/// `colours claude-print`, `colours codex-exec` and `colours codex-interactive`.
struct colours_run_arguments {
  std::string_view                socket_;           ///< The Docker Unix socket.
  std::string_view                guest_;            ///< The isolated guest.
  std::string_view                evidence_;         ///< The new evidence directory.
  bool                            live_terminals_{}; ///< `--live-terminals`.
  bool                            all_tasks_{};      ///< `--all-tasks`.
  std::optional<std::string_view> count_guest_;      ///< `--parallel-count-guest`.
  std::optional<std::string_view> green_guest_;      ///< `--parallel-green-guest`.
};
/// @endcond

/// The engine database a command line selects: `--database X` or
/// `--database=X` among the words (the last before any `--`), else `$CENTURION_DATABASE` when it is not empty, else
/// `[daemon] database` of the home's `config.toml`, else `<home>/data/centurion.db`. The store's file is derived
/// from it before the runtime options are built, and the options are built before the command line is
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
/// @param invocation The database, principal and output streams.
/// @param args The run identifier.
/// @return The run outcome or the connection failure.
auto watch(engine::commands::context& invocation, run_argument const& args) -> engine::commands::exit_code;

/// Escapes control characters in text that came from a run, a daemon or a person before it is written to a terminal.
/// @param text The text.
/// @return The text, with control and non-ASCII characters escaped.
auto display(std::string_view text) -> std::string;

/// The prompt of the engine interaction a gate opens: the fixed reference `centurion gate <key>` to the gate's key in
/// Centurion's store. A reader finds a gate by the run and by exact equality with this text, and never
/// parses a prompt.
/// @param key The gate's key, `phase-N.gate-M`.
/// @return The prompt.
auto gate_reference(std::string_view key) -> std::string;

/// Lists the gates of a run's tree as Centurion's store records them, with the engine's pending status, and the other
/// pending interactions (`gate list`; `--json` is `centurion.gates.v1`).
/// @param invocation The database, principal and output streams.
/// @param args The run.
/// @return The exit code.
auto gate_list(engine::commands::context& invocation, gate_list_arguments const& args) -> engine::commands::exit_code;

/// Approves one gate by interaction id, or by run when exactly one gate is pending in its tree, through
/// `centuriond`'s `centurion.gate.answer`, or with `--local` the same handler in this process: the actor's grant,
/// the answer attempt and its action record in Centurion's store, then the engine's answer with the decision and the ids of
/// the record.
/// @param invocation The database, principal and output streams.
/// @param args The target, `--gate`, `--note`, `--key` and `--local`.
/// @return The exit code.
auto gate_approve(engine::commands::context& invocation, gate_answer_arguments const& args) -> engine::commands::exit_code;

/// How `gate approve` of a held start asks: given where to write and the question, what the person typed, or none when
/// nobody can be asked.
export using approval_prompt_type = std::function<std::optional<std::string>(std::ostream&, std::string_view)>;

/// Says on standard error, for each of the principal's runs that waits at its start for an approval, what to type.
/// Says nothing when the pending interactions cannot be read: the command before it has already answered.
/// @param invocation The database, principal and streams.
export auto say_held_starts(engine::commands::context& invocation) -> void;

/// Sets how `gate approve` of a held start and `eval` ask, or the terminal when empty. For tests only; not thread-safe.
/// @param prompt The prompt.
export auto set_approval_prompt(approval_prompt_type prompt) -> void;

/// Lists the folders and programs a run may be granted on this machine, from `config.toml` (`--json` for JSON).
/// @param invocation The output streams.
/// @return The exit code.
auto grant_list(engine::commands::context& invocation) -> engine::commands::exit_code;

/// Takes one folder or program out of that list. Open runs keep what they were granted.
/// @param invocation The output streams.
/// @param args The entry's label.
/// @return The exit code.
auto grant_remove(engine::commands::context& invocation, grant_remove_arguments const& args) -> engine::commands::exit_code;

/// `db backup`.
struct database_backup_arguments {
  std::optional<std::uint64_t> serve_{}; ///< `--serve-lock-fd`.
  std::optional<std::uint64_t> work_{};  ///< `--work-lock-fd`.
};

/// Backs up the database and Centurion's store into a new folder beside the database, and checks it (`db backup`).
/// Neither is opened through the engine, so no migration is applied.
/// @param invocation The database and output streams; `--json` is `centurion.db-backup.v1`.
/// @param args Any locks the caller holds.
/// @return 0; 1 when refused or failed.
auto database_backup(engine::commands::context& invocation, database_backup_arguments const& args) -> engine::commands::exit_code;

/// `db restore`.
struct database_restore_arguments {
  std::string_view             from_;     ///< `--from`.
  bool                         yes_{};    ///< `--yes`.
  bool                         check_{};  ///< `--check`.
  bool                         status_{}; ///< `--status`.
  std::optional<std::uint64_t> serve_{};  ///< `--serve-lock-fd`.
  std::optional<std::uint64_t> work_{};   ///< `--work-lock-fd`.
};

/// What a person types when asked; nothing when nobody can be asked.
export using restore_prompt_type = std::function<std::optional<std::string>(std::string_view question)>;

/// Replaces the question at the terminal, for tests.
/// @param prompt The replacement, or nothing to ask at the terminal again.
export auto set_restore_prompt(restore_prompt_type prompt) -> void;

/// Puts a backup back after setting aside what stands (`db restore`), says which can be (`--check`), or whether a restore
/// is unfinished (`--status`). A backup of another version than this program's is asked about first.
/// @param invocation The database and output streams; `--json` is `centurion.db-restore.v1`.
/// @param args What is asked.
/// @return 0; 1 when refused or failed; 2 when the options do not go together.
auto database_restore(engine::commands::context& invocation, database_restore_arguments const& args)
    -> engine::commands::exit_code;

/// `db rejoin`.
struct database_rejoin_arguments {
  bool                         check_{}; ///< `--check`.
  std::optional<std::uint64_t> serve_{}; ///< `--serve-lock-fd`.
  std::optional<std::uint64_t> work_{};  ///< `--work-lock-fd`.
};

/// Makes Centurion's store belong to the engine database beside it, after both were moved or copied (`db rejoin`), or says
/// what that would do and which runs are unfinished (`--check`).
/// @param invocation The database and output streams; `--json` is `centurion.db-rejoin.v1`.
/// @param args What is asked.
/// @return 0; 1 when refused or failed.
auto database_rejoin(engine::commands::context& invocation, database_rejoin_arguments const& args) -> engine::commands::exit_code;

/// `grant carry`.
struct grant_carry_arguments {
  std::string_view from_; ///< `--from`.
  std::string_view to_;   ///< `--to`.
};

/// Gives the approvals of the workflows in one folder to those of the same name in another, which a listed folder must
/// hold (`grant carry`). Entries are only added; a workflow that cannot be carried is named with the reason.
/// @param invocation The output streams; `--json` is `centurion.grant-carry.v1`.
/// @param args The two folders.
/// @return 0, also when some or all were not carried; 1 when a folder or the list cannot be read or the list cannot be
/// written; 2 without both folders.
auto grant_carry(engine::commands::context& invocation, grant_carry_arguments const& args) -> engine::commands::exit_code;

/// Rejects one gate with a reason, addressed as `gate_approve` is.
/// @param invocation The database, principal and output streams.
/// @param args The target, `--gate`, `--reason`, `--key` and `--local`.
/// @return The exit code.
auto gate_reject(engine::commands::context& invocation, gate_answer_arguments const& args) -> engine::commands::exit_code;

/// Answers a question gate, addressed as `gate_approve` is.
/// @param invocation The database, principal and output streams.
/// @param args The target, the answer, `--gate`, `--key` and `--local`.
/// @return The exit code.
auto gate_answer(engine::commands::context& invocation, gate_answer_arguments const& args) -> engine::commands::exit_code;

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

/// The engine a write operation reaches with `--local`, for a command that answers through @p answers: the runtime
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

/// Steers a run through `centuriond`'s `centurion.steer`, or with `--local` the same handler in this process:
/// the actor's `steer` grant, the note and its action record in Centurion's store, then the `centurion.steer` signal with
/// the note's id only.
/// @param invocation The database, principal and output streams.
/// @param args The run, the note, `--key` and `--local`.
/// @return The exit code.
auto steer(engine::commands::context& invocation, steer_arguments const& args) -> engine::commands::exit_code;

/// Lists every actor, its kind, what it maps from and its grants (`actor list`; `--json` is the
/// `centurion.actor.list` result).
/// @param invocation The database, principal and output streams.
/// @param args `--local`.
/// @return The exit code.
auto actor_list(engine::commands::context& invocation, actor_list_arguments const& args) -> engine::commands::exit_code;

/// Adds a person mapped from a principal, or a workflow mapped from a bundle name, with no grants (`actor add`).
/// @param invocation The database, principal and output streams.
/// @param args The kind, the name, `--for-principal` or `--bundle`, `--key` and `--local`.
/// @return The exit code.
auto actor_add(engine::commands::context& invocation, actor_add_arguments const& args) -> engine::commands::exit_code;

/// Grants an actor actions (`actor grant`); only a person holding `manage` may.
/// @param invocation The database, principal and output streams.
/// @param args The name, the actions (comma-separated), `--kind`, `--key` and `--local`.
/// @return The exit code.
auto actor_grant(engine::commands::context& invocation, actor_change_arguments const& args) -> engine::commands::exit_code;

/// Revokes actions from an actor (`actor revoke`); only a person holding `manage` may.
/// @param invocation The database, principal and output streams.
/// @param args The name, the actions (comma-separated), `--kind`, `--key` and `--local`.
/// @return The exit code.
auto actor_revoke(engine::commands::context& invocation, actor_change_arguments const& args) -> engine::commands::exit_code;

/// Shows the latest spec version a run recorded in Centurion's store, numbered (`annotate show`).
/// @param invocation The database, principal and output streams.
/// @param args The run and `--conductor`.
/// @return The exit code.
auto annotate_show(engine::commands::context& invocation, annotate_show_arguments const& args) -> engine::commands::exit_code;

/// Drafts one comment on the latest spec version in the store, kept on this machine (`annotate add`).
/// @param invocation The database, principal and output streams.
/// @param args The run, `--conductor`, `--lines`, `--kind`, `--text`, `--with` and `--requirement`.
/// @return The exit code.
auto annotate_add(engine::commands::context& invocation, annotate_add_arguments const& args) -> engine::commands::exit_code;

/// Lists the drafts, then the batches sent and the answers recorded (`annotate list`).
/// @param invocation The database, principal and output streams.
/// @param args The run.
/// @return The exit code.
auto annotate_list(engine::commands::context& invocation, run_argument const& args) -> engine::commands::exit_code;

/// Removes one draft (`annotate drop`).
/// @param invocation The database, principal and output streams.
/// @param args The run and the draft's id.
/// @return The exit code.
auto annotate_drop(engine::commands::context& invocation, annotate_drop_arguments const& args) -> engine::commands::exit_code;

/// Sends the drafts as one batch and answers the pending revise gate (`annotate send`).
/// @param invocation The database, principal and output streams.
/// @param args The run.
/// @return The exit code.
auto annotate_send(engine::commands::context& invocation, annotate_send_arguments const& args) -> engine::commands::exit_code;

/// Shows everything Centurion's store holds of a run's spec: versions, comment batches and answers (`annotate history`), as
/// the contract `centurion.spec.v1` with `--json`. It reads the store without migrating and needs no daemon.
/// @param invocation The database, principal and output streams.
/// @param args The run.
/// @return The exit code: 0 also when nothing is recorded, 1 when no store is configured, 2 for a store it cannot read.
auto annotate_history(engine::commands::context& invocation, run_argument const& args) -> engine::commands::exit_code;

/// Marks the latest spec version of a run's conductor ready through `centuriond`'s `centurion.spec.ready`, or
/// with `--local` the same handler in this process: the verdict is recorded in the store and, for the current version,
/// the conductor is signalled `spec.ready`. The spec gate keeps waiting for approve or reject.
/// @param invocation The database, principal and output streams.
/// @param args `run`, optional `--conductor`, `--key` and `--local`.
/// @return The exit code.
auto spec_ready(engine::commands::context& invocation, spec_ready_arguments const& args) -> engine::commands::exit_code;

/// The run budget `delivery start` gives a run: a 24-hour deadline, 4096 attempts, 16 MiB of input, result and
/// evidence, a 256 MiB effect log and 4 live attempts. Only `delivery start` applies it; no runtime default changes.
/// @return The budget, every value set.
export [[nodiscard]] auto delivery_budget() -> engine::runtime::run_budget;

/// `workflow list`.
struct workflow_list_arguments {};

/// `workflow install`.
struct workflow_install_arguments {
  std::vector<std::string_view> names_; ///< The prefixed names; none installs every one that can run.
};

/// Lists the workflows of the folders `config.toml` names (`workflow list`; `--json` is `centurion.workflows.v1`), with
/// each folder and what is wrong. It reads the folders and runs nothing.
/// @param invocation The output streams.
/// @param args Nothing.
/// @return 0, also when a folder or a workflow has a problem; 1 when `config.toml` or the setting is wrong.
auto workflow_list(engine::commands::context& invocation, workflow_list_arguments const& args) -> engine::commands::exit_code;

/// Installs workflows of the listed folders under their prefixed names (`workflow install`).
/// @param invocation The database and output streams.
/// @param args The names; none installs every workflow that can run.
/// @return 0, or 1 when a name is not found or cannot be installed.
auto workflow_install(engine::commands::context& invocation, workflow_install_arguments const& args)
    -> engine::commands::exit_code;

/// `workflow rehearse` and `workflow convert`.
struct workflow_folder_arguments {
  std::string_view              folder_; ///< The bundle's directory.
  std::vector<std::string_view> with_;   ///< More bundles a child run may name.
};

/// `workflow digest`.
struct workflow_digest_arguments {
  std::string_view folder_; ///< A folder of workflows, or one bundle's directory.
};

/// `workflow changes`.
struct workflow_changes_arguments {};

/// `workflow check`.
struct workflow_check_arguments {
  std::vector<std::string_view>   folders_;    ///< Folders of workflows, or bundles' directories.
  bool                            configured_; ///< Those of `config.toml` in place of folders.
  bool                            installed_;  ///< Also, or only, the bundles the database holds.
  std::optional<std::string_view> changes_;    ///< A list of changes in place of the built-in one.
};

/// Prints the list of changes of the tools this program was built with (`workflow changes`).
/// @param invocation The output streams; `--json` gives `centurion.workflow-changes.v1`.
/// @param args Nothing.
/// @return 0.
auto workflow_changes(engine::commands::context& invocation, workflow_changes_arguments const& args)
    -> engine::commands::exit_code;

/// Reads workflows' manifests and Lua files against the list of changes (`workflow check`). It runs nothing. With
/// `--installed` it also reads what `bundle install` left in the database, from a private copy: the database is neither
/// written nor migrated.
/// @param invocation The output streams; `--json` gives `centurion.workflow-check.v1`.
/// @param args The folders, and the list.
/// @return 0; 1 when a workflow no longer works with this program or a folder cannot be read; 2 for folders and
/// `--configured` both or neither.
auto workflow_check(engine::commands::context& invocation, workflow_check_arguments const& args) -> engine::commands::exit_code;

/// Prints what approvals are held by: each workflow's name, version and digests (`workflow digest`). It reads the folder
/// alone, and opens no database and no `config.toml`.
/// @param invocation The output streams; `--json` gives `centurion.workflow-digests.v1`.
/// @param args The folder.
/// @return 0, or 1 when the folder holds no workflow that can be read.
auto workflow_digest(engine::commands::context& invocation, workflow_digest_arguments const& args) -> engine::commands::exit_code;

/// Checks @p file as a step when the `bundle.json` of a folder above it names it as an activity of the bundle's own: it
/// only has to parse, since a step calls the run's capabilities.
/// @param invocation The command.
/// @param file The file `script check` was given.
/// @return How the command ended, or nothing when the file is no step, so that the engine's check reads it.
auto check_step_file(engine::commands::context& invocation, std::string_view file) -> std::optional<engine::commands::exit_code>;

/// Walks the cases of a bundle's `rehearsal.json` with every activity answered from the file, so that no model is called and
/// no program started, and compares what they took with the manifest's `steps`, `gates` and `children` (`workflow rehearse`).
/// @param invocation The output streams.
/// @param args The bundle.
/// @return 0, or 1 when a case took a step, a gate or a child that is not listed, or did not end as the file says.
auto workflow_rehearse(engine::commands::context& invocation, workflow_folder_arguments const& args)
    -> engine::commands::exit_code;

/// Rewrites a `bundle.json` of the earlier form in place (`workflow convert`).
/// @param invocation The output streams.
/// @param args The bundle.
/// @return 0, or 1 when it cannot be converted.
auto workflow_convert(engine::commands::context& invocation, workflow_folder_arguments const& args)
    -> engine::commands::exit_code;

/// What a command that starts a bundle does first with its reference. For a prefixed name that a listed folder holds, it
/// installs that workflow as the folder has it now, and the others of its folder so that its children resolve by name; a
/// sibling that cannot be installed is a warning. A reference without `/`, a name no folder holds and a version the folder
/// does not hold are left to the installed bundles.
/// @param invocation The database and output streams.
/// @param reference `name` or `name@version`, as given.
/// @return None to go on with the start, or the exit code of a start that is refused.
auto load_named_workflow(engine::commands::context& invocation, std::string_view reference)
    -> std::optional<engine::commands::exit_code>;

/// Starts a bundle run with the delivery budget, in-process or through the daemon that serves the database.
/// @param invocation The database, principal and output streams.
/// @param args The bundle, `--input`, `--key`, `--effects`, `--wait`, `--timeout`, `--local`, `--model` and `--resume`. The
///        models are checked against the bundle's grants and, with the run to resume from, written to Centurion's store under
///        the start's principal and request key before the run starts.
/// @return The exit code, as `run start` gives it; 2 for a model that is not granted or a malformed `--model`.
auto delivery_start(engine::commands::context& invocation, delivery_start_arguments const& args) -> engine::commands::exit_code;

/// Shows a plan revision recorded in Centurion's store (`plan show`). It reads the store alone: no
/// daemon, no engine database.
/// @param invocation The database (which locates the store), `--json` and the output streams.
/// @param args The run, and `--revision` (default: the latest).
/// @return 0, 1 when no store is configured or nothing is recorded, 2 for a bad `--revision` or a store written by a
///         newer Centurion.
auto plan_show(engine::commands::context& invocation, plan_show_arguments const& args) -> engine::commands::exit_code;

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

/// Lists the workspace snapshots recorded under a root run (`workspace history`; `--json` is
/// `centurion.workspace.v1`). It reads Centurion's store, and asks the engine only whether the principal owns the run, when
/// an engine is reachable.
/// @param invocation The database (which locates the store), the principal, `--json` and the output streams.
/// @param args The root run, and `--run` (only the snapshots written by that run).
/// @return 0 when snapshots are recorded, 1 when none are, no store is configured or the run is not the principal's, 2 for
///         a store written by a newer Centurion.
auto workspace_history(engine::commands::context& invocation, workspace_history_arguments const& args)
    -> engine::commands::exit_code;

/// Lists the anthropic turns of a run tree that are streaming now (`turn progress`; `--json` is
/// `centurion.turn_progress.v1`): the store's progress rows, which hold ids, the model, the output tokens so far, the block
/// being written and two times. It asks the engine only whether the principal owns the run, when an engine is reachable.
/// @param invocation The database (which locates the store), the principal, `--json` and the output streams.
/// @param args The root run.
/// @return 0 with the list, empty when no turn is streaming; 1 when no store is configured or the run is not the
///         principal's; 2 for a store written by a newer Centurion.
auto turn_progress(engine::commands::context& invocation, root_argument const& args) -> engine::commands::exit_code;

/// Reports what a run tree's model turns and agent calls came to (`run metrics`; `--json` is
/// `centurion.run_metrics.v1`): the store's `model_calls` rows summed by vendor and model, with calls, outcomes, tokens, cost
/// (and the calls that had none), and p50 and p95 latency; replayed calls are counted apart and add no cost. It reads the store
/// without migrating it, and asks the engine only whether the principal owns the run, when an engine is reachable.
/// @param invocation The database (which locates the store), the principal, `--json` and the output streams.
/// @param args The root run.
/// @return 0 with the report, which says so when nothing is recorded (a run from before the table, or one with no call); 1
///         when no store is configured or the run is not the principal's; 2 for a store written by a newer Centurion.
auto run_metrics(engine::commands::context& invocation, run_argument const& args) -> engine::commands::exit_code;

/// Writes a run tree's model turns, from its effect log, as a recordings file (`recording export`): one
/// `centurion.recording.v1` line per finished `turn.call`, sorted by the SHA-256 of its canonical input and unique. It reads the
/// engine, through the daemon that serves the database or in this process, and only for the root's owner. A turn recorded
/// without its payloads (`capture: metadata`, a pruned call, a call past the effect log's ceiling) is refused by name. The
/// text goes to standard output, or to `--out`.
/// @param invocation The database, principal and output streams.
/// @param args The root run, and `--out`.
/// @return 0 with the recordings; 1 when the run is not the principal's, the engine cannot be read or a turn cannot be
///         exported.
auto recording_export(engine::commands::context& invocation, recording_export_arguments const& args)
    -> engine::commands::exit_code;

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

/// Runs the evals beside the code (`eval`; `--json` is `centurion.eval.v1`): each `<name>_eval.lua` found
/// under the packages, in a runtime, database and store of its own in `--out` (never the database a daemon serves), against
/// recorded model replies, or live with `--live`. The report is also written to `--out`. A repeated `--model` is an option of its
/// own, and the packages are the command's variadic positional. The text report has one line for each case and a line for
/// each check or score that did not go as expected; `--verbose` adds every check and the run ids. `--new DIR` runs nothing:
/// it writes an eval file beside the bundle in `DIR`, with an example case and an example check that fails until replaced, and
/// refuses to overwrite a file or a folder with no bundle.
/// @param invocation The principal, `--json` and the output streams; its database is not used.
/// @param args `packages`, `--live`, `--update`, `--model`, `--max-usd`, `--concurrency`, `--run`, `--out`, `--verbose` and
///        `--new`.
/// @return 0 when every case passes (or the template is written), 1 when any fails, errors or is skipped, 2 for a usage
///         error or an eval that does not load.
auto eval(engine::commands::context& invocation, eval_arguments const& args) -> engine::commands::exit_code;

/// Shows the pull request text recorded for a run in Centurion's store (`pr show`; `--json` is
/// `centurion.pull_request.v1`). It reads the store alone: no daemon, no engine database. When the root run has pull
/// requests from more than one writer run and `--writer` names none, it lists the writers and fails.
/// @param invocation The database (which locates the store), `--json` and the output streams.
/// @param args The root run, and `--writer` (the run that wrote it).
/// @return 0 when found, 1 when none is recorded or no store is configured, 2 for several writers, a bad option or a store
///         written by a newer Centurion.
auto pr_show(engine::commands::context& invocation, writer_arguments const& args) -> engine::commands::exit_code;

/// Shows the recorded request of a run and its limits (`request show`; `--json`
/// is `centurion.delivery_request.v1`). It reads the store alone, and shows the request of a run that ended
/// before it had any other record.
/// @param invocation The database (which locates the store), `--json` and the output streams.
/// @param args The root run, and `--writer` (the run that wrote it).
/// @return 0 when found, 1 when none is recorded or no store is configured, 2 for several writers, a bad option or a store
///         written by a newer Centurion.
auto request_show(engine::commands::context& invocation, writer_arguments const& args) -> engine::commands::exit_code;

/// Shows the recorded reviews and decisions of a run, by round (`review show`; `--json` is
/// `centurion.review.v1`, each round with its review, its findings and its decision). It reads the store alone.
/// @param invocation The database (which locates the store), `--json` and the output streams.
/// @param args The root run, `--writer` and `--round`.
/// @return 0 when found, 1 when nothing is recorded or no store is configured, 2 for several writers, a bad option or a
///         store written by a newer Centurion.
auto review_show(engine::commands::context& invocation, review_show_arguments const& args) -> engine::commands::exit_code;

/// What a command writes to Centurion's store, which decides whether it may write while a daemon serves the database.
export enum class store_write : std::uint8_t {
  record, ///< A record no operation of `centuriond` writes: allowed under a daemon at this binary's store version.
  action, ///< An action on a run or on an actor: a gate answer, a steering note, a spec batch, a ready verdict or an actor
          ///< change. While a daemon serves the database only its operations write these.
};

/// Opens Centurion's store for writing on behalf of a command. The command migrates the store only when
/// no daemon serves the database. Otherwise it refuses an @p writes of `action` as `daemon_serves` (the write goes through
/// the daemon's operation), and for a `record` requires the store to be at this binary's version and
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

/// The `centurion` command line over a runtime composition: the handler table of `tree`, bound to a session for each run.
export class application {
public:
  /// Makes the application.
  /// @param base The runtime composition every command starts from: Centurion's activity registry and worker identity
  ///             (`centurion::host::runtime_options`). `--database` replaces its database.
  /// @param mode The `--daemon` default: `auto` for the binary; an embedding that must never start a
  ///             daemon on demand, such as a test, passes `join`. A command line that gives `--daemon` itself overrides it.
  application(engine::runtime::runtime_options base, engine::commands::daemon_mode mode);

  /// Runs the command line @p argv selects.
  /// @param argv The program name, then its arguments.
  /// @param out Standard output.
  /// @param err Standard error.
  /// @return The command's exit code (engine docs/cli.md, "Exit codes").
  [[nodiscard]] auto run(std::span<char const* const> argv, std::ostream& out, std::ostream& err) const -> int;

private:
  engine::runtime::runtime_options _base;
  engine::commands::daemon_mode    _mode;
};

/// Makes the application over @p base.
/// @param base The runtime composition every command starts from.
/// @param mode The `--daemon` default (see `application`).
/// @return The application.
export [[nodiscard]] auto make_application(engine::runtime::runtime_options const& base,
                                           engine::commands::daemon_mode mode = engine::commands::daemon_mode::automatic)
    -> std::expected<application, std::string>;

/// Connects to the daemon that serves a database and checks, before anything is asked of it, that it serves this
/// program's schema.
/// @param database The database.
/// @param connect The scope, the client's name and the handshake's timeout.
/// @return The connection; `conflict`, saying how to stop the daemon, for one of another schema; or a connection error.
auto open_daemon(std::filesystem::path const& database, engine::client::connect_options const& connect)
    -> std::expected<engine::client::connection, engine::client::error>;

/// Joins the daemon that serves a database, starting one when none does, with the same check of its schema.
/// @param options The database, the daemon command and the rest; the schema to require is set here.
/// @return The connection, or why there is none.
auto start_daemon(engine::client::start_options options) -> std::expected<engine::client::connection, engine::client::error>;

/// Asks for a typed approval: at the terminal, or as `set_approval_prompt` set.
/// @param out Where the question is written.
/// @param question The question.
/// @return What was typed, or none when nobody can be asked.
auto typed_approval(std::ostream& out, std::string_view question) -> std::optional<std::string>;

} // namespace centurion::cmd::centurion
