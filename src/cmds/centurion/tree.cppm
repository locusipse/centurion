/// @file
/// @brief The `centurion` command tree: a compile-time etcli-cpp constant.
///
/// The tree holds the engine's families (`db`, `bundle`, `script`, `definition`, `interaction`, and `run` with `run watch` and
/// `run metrics` placed in its group), Centurion's `serve` commands (`centurion.daemon`'s, the same `centuriond` runs) and
/// Centurion's own commands. The help of each command is the text it has always had, whole: `capacities.max_text_` is sized
/// for the longest, and `capacities.max_name_` for the longest name or value. `application.cpp` builds the handler table that
/// goes with the tree; `command-surface.txt` is the list of every command path, positional, option and environment variable
/// taken before the move, and a test compares it with this constant.
export module centurion.cmd.centurion.tree;

import std;
import etcli;
import centurion.daemon;
import centurion.engine.commands;

namespace centurion::cmd::centurion {

/// Centurion's capacity profile, sized to the tree: 97 commands (the root, the engine's families and `serve`, `run watch`
/// and `run metrics`, and Centurion's own commands, with the Impulsor session commands `colours run-reviewed`, `colours
/// claude-print`, `colours codex-exec` and `colours codex-interactive`; 93 without them), 27 subcommands of the root, eleven
/// options of `eval` (eight of `script run` and `colours run-reviewed`), the four positionals of `colours run-reviewed`, one
/// alias, and four choices (the `--kind` of `annotate add`). `max_name_` holds the longest name or value, the option
/// `--parallel-green-guest` (22 characters), and `max_text_` holds the longest help text, `eval`'s, whole.
export inline constexpr etcli::capacities capacities{.max_name_          = 22,
                                                     .max_text_          = 288,
                                                     .max_aliases_       = 1,
                                                     .max_candidates_    = 4,
                                                     .max_options_       = 11,
                                                     .max_positionals_   = 4,
                                                     .max_group_members_ = 2,
                                                     .max_constraints_   = 1,
                                                     .max_children_      = 27,
                                                     .max_nodes_         = 101};

/// The declaration helpers of that profile.
export using declare = engine::commands::declare_for<capacities>;

/// Centurion's defaults for the options that sit in the tree: the database `$CENTURION_DATABASE`, as
/// principal `local`, and `--daemon auto`, so a command that acts on a run goes through the `centuriond` that serves the
/// database, or one it starts on demand, and `--daemon never` (or a command's `--local`) acts in this process. The database's
/// own default is the home's `config.toml`, else `<home>/data/centurion.db`, which is read when the command line
/// runs, so the tree declares none: `application::run` gives the runner the database it resolved as the value of
/// `$CENTURION_DATABASE`.
export inline constexpr engine::commands::tree_defaults defaults{.database_variable_ = "CENTURION_DATABASE",
                                                                 .database_file_     = "",
                                                                 .principal_         = "local",
                                                                 .daemon_mode_       = engine::commands::daemon_mode::automatic};

/// @cond implementation
namespace detail {

using option     = etcli::option_node<capacities>;
using positional = etcli::positional_node<capacities>;
using subtree    = etcli::command_tree<capacities>;

// A switch.
consteval auto flag(std::string_view name, std::string_view help) -> option {
  return declare::opt({.long_name_ = name, .description_ = help, .value_ = etcli::value_kind::boolean});
}

// An option that takes text.
consteval auto text(std::string_view name, std::string_view help) -> option {
  return declare::opt({.long_name_ = name, .description_ = help, .value_ = etcli::value_kind::text});
}

// An option that takes text, repeatable.
consteval auto texts(std::string_view name, std::string_view help) -> option {
  return declare::opt(
      {.long_name_ = name, .description_ = help, .value_ = etcli::value_kind::text, .action_ = etcli::option_action::append});
}

// An option that takes a path.
consteval auto path(std::string_view name, std::string_view help) -> option {
  return declare::opt(
      {.long_name_ = name, .description_ = help, .value_ = etcli::value_kind::path, .completion_ = declare::file_completion()});
}

// An option that takes a whole number from zero.
consteval auto number(std::string_view name, std::string_view help, std::string_view fallback = {}) -> option {
  return declare::opt(
      {.long_name_ = name, .description_ = help, .value_ = etcli::value_kind::unsigned_integer, .default_value_ = fallback});
}

// A positional that takes text, required unless @p required is false.
consteval auto word(std::string_view name, std::string_view help, bool required = true) -> positional {
  return declare::pos({.name_ = name, .description_ = help, .value_ = etcli::value_kind::text, .required_ = required});
}

// A positional that takes a path.
consteval auto place(std::string_view name, std::string_view help, bool required = true) -> positional {
  return declare::pos({.name_        = name,
                       .description_ = help,
                       .value_       = etcli::value_kind::path,
                       .required_    = required,
                       .completion_  = declare::file_completion()});
}

// `--local`: act in this process.
consteval auto local() -> option {
  return flag("--local", "act in this process; refused while a daemon serves the database");
}

// `--key`, as the engine's commands have it.
consteval auto key() -> option {
  return engine::commands::key_option<capacities>();
}

// A command that only groups others.
template <typename... Commands>
consteval auto group(std::string_view name, std::string_view summary, Commands... commands) -> subtree {
  return declare::cmd({.name_ = name, .summary_ = summary, .subcommands_ = declare::subcommands(commands...)});
}

// A command with options, no positionals.
template <typename... Options>
consteval auto leaf(std::string_view name, std::string_view summary, Options... options) -> subtree {
  return declare::cmd({.name_ = name, .summary_ = summary, .options_ = declare::options(options...)});
}

// A command with one positional and options.
template <typename... Options>
consteval auto one(std::string_view name, std::string_view summary, positional first, Options... options) -> subtree {
  return declare::cmd({.name_        = name,
                       .summary_     = summary,
                       .options_     = declare::options(options...),
                       .positionals_ = declare::positionals(first)});
}

// A command with two positionals and options.
template <typename... Options>
consteval auto two(std::string_view name, std::string_view summary, positional first, positional second, Options... options)
    -> subtree {
  return declare::cmd({.name_        = name,
                       .summary_     = summary,
                       .options_     = declare::options(options...),
                       .positionals_ = declare::positionals(first, second)});
}

// `run watch` and `run metrics`, which Centurion places in the engine's `run` group.
consteval auto run_watch() -> subtree {
  return one("watch", "watch a run on the local daemon", word("run", "workflow run identifier"));
}

consteval auto run_metrics() -> subtree {
  return one("metrics",
             "show what a run tree's model turns and agent calls came to, by vendor and model, from Centurion's store (--json "
             "for centurion.run_metrics.v1)",
             word("run", "the root run's identifier"));
}

consteval auto terminal() -> subtree {
  return group("terminal", "list active terminals on the local feed and watch one",
               one("list", "list active terminals on the local feed",
                   word("target", "terminal socket or evidence parent directory", false)),
               two("attach", "watch the current terminal screen read-only",
                   word("target", "socket, evidence directory, or session ID"),
                   word("session", "session ID when a target is supplied", false)));
}

// `--profile` of a reviewed Colours run.
consteval auto profile() -> option {
  return declare::opt({.long_name_     = "--profile",
                       .description_   = "codex-interactive (default) or codex-exec",
                       .value_         = etcli::value_kind::choice,
                       .default_value_ = "codex-interactive",
                       .completion_    = declare::choice_completion("codex-interactive", "codex-exec")});
}

// One `colours` command that runs a client in a guest: the parts that differ between the three are the options.
template <typename... Options>
consteval auto colours_run(std::string_view name, std::string_view summary, Options... options) -> subtree {
  return declare::cmd({.name_        = name,
                       .summary_     = summary,
                       .options_     = declare::options(options...),
                       .positionals_ = declare::positionals(place("socket", "absolute Docker Unix socket"),
                                                            word("guest", "full ID of the isolated Colours guest"),
                                                            place("evidence", "new absolute host evidence directory"))});
}

consteval auto colours() -> subtree {
  return declare::cmd(
      {.name_        = "colours",
       .summary_     = "grade, serve and run Colours, the three-task acceptance fixture of agent sessions",
       .subcommands_ = declare::subcommands(
           one("inspect", "serve retained Colours history without executing workflows",
               place("evidence", "absolute path of the private Colours evidence directory")),
           two("preflight", "grade a reviewed Colours submission against positive and negative replay cases",
               place("submission", "reviewed submission JSON file"), place("evidence", "new absolute evidence directory"),
               text("--sha256", "approved SHA-256 of the exact submission file"), profile())
#ifdef CENTURION_IMPULSOR_SESSION
               ,
           declare::cmd(
               {.name_        = "run-reviewed",
                .summary_     = "run approved authored Colours in prepared Codex guests",
                .options_     = declare::options(text("--sha256", "approved SHA-256 of the exact submission file"), profile(),
                                                 number("--estimated-cost-cents", "operator-provided estimate in USD cents"),
                                                 number("--approved-cost-cents", "approved estimate ceiling in USD cents"),
                                                 text("--parallel-count-guest", "full ID of the prepared count guest"),
                                                 text("--parallel-green-guest", "full ID of the prepared green guest"),
                                                 flag("--live-terminals", "serve authorized terminal screens and history")),
                .positionals_ = declare::positionals(place("submission", "reviewed submission JSON file"),
                                                     place("socket", "absolute Docker Unix socket"),
                                                     word("guest", "full ID of the prepared red or ordered guest"),
                                                     place("evidence", "new absolute evidence directory"))}),
           colours_run("claude-print", "run Colours in a prepared disposable Claude print guest",
                       flag("--live-terminals", "serve the local read-only terminal feed")),
           colours_run("codex-exec", "run one Colours task in a qualified Codex guest",
                       flag("--live-terminals", "serve the local read-only terminal feed"),
                       flag("--all-tasks", "run the full frozen three-task Colours workflow")),
           colours_run("codex-interactive", "run Colours in an interactive Codex terminal",
                       flag("--live-terminals", "serve the local read-only terminal feed"),
                       flag("--all-tasks", "run the full frozen three-task Colours workflow"),
                       text("--parallel-count-guest", "full ID of the prepared count guest"),
                       text("--parallel-green-guest", "full ID of the prepared green guest"))
#endif
               )});
}

consteval auto eval() -> subtree {
  return declare::cmd(
      {.name_    = "eval",
       .summary_ = "run every <name>_eval.lua under the packages (default ./...) against recorded model replies, in a runtime, "
                   "database and store of its own in --out, never a daemon's; exit 0 when every case passes, 1 when any fails, "
                   "errors or is skipped, 2 for a usage error or an eval that does not load",
       .options_ = declare::options(
           flag("--live", "call the models for real; a vendor billed in USD needs --max-usd"),
           flag("--update", "with --live, rewrite each eval's recordings from the run's effect log"),
           texts("--model", "with --live, use MODEL for VENDOR in every turn (VENDOR=MODEL; repeatable)"),
           declare::opt({.long_name_   = "--max-usd",
                         .description_ = "with --live, the most the eval may spend, in dollars",
                         .value_       = etcli::value_kind::floating}),
           declare::opt({.long_name_   = "--concurrency",
                         .description_ = "cases run at once, 1 to 64 (default: the eval's, else 4)",
                         .value_       = etcli::value_kind::unsigned_integer}),
           text("--run", "only the evals whose name, or cases whose name:case, match this regular expression"),
           texts("--allow-folder", "let the evals work in PATH and below it, for this command only (repeatable)"),
           texts("--allow-program", "let the evals run the program PATH, for this command only (repeatable)"),
           path("--out", "the output directory, new or empty (default: <home>/evals/<UTC time>)"),
           flag("--verbose", "also list every check and score of every case, the run ids and the report's path"),
           path("--new", "write an eval file beside the bundle in DIR, with an example case and a check to "
                         "replace; runs nothing")),
       .positionals_ = declare::positionals(declare::pos({.name_        = "package",
                                                          .description_ = "a directory, dir/... or an eval file (default ./...)",
                                                          .value_       = etcli::value_kind::text,
                                                          .required_    = false,
                                                          .maximum_count_ = 64,
                                                          .completion_    = declare::file_completion()}))});
}

consteval auto workflow() -> subtree {
  return group(
      "workflow", "the workflows of the folders config.toml lists",
      declare::cmd({.name_    = "list",
                    .summary_ = "list the workflows by prefixed name, with their folders and problems (--json for JSON)"}),
      declare::cmd({.name_        = "install",
                    .summary_     = "install workflows under their prefixed names; with no name, every one that can run",
                    .positionals_ = declare::positionals(declare::pos({.name_          = "name",
                                                                       .description_   = "prefix/name, or prefix/name@version",
                                                                       .value_         = etcli::value_kind::text,
                                                                       .required_      = false,
                                                                       .maximum_count_ = 64}))}),
      one("rehearse", "walk the cases of rehearsal.json with no model or program, and compare with the manifest's lists",
          place("folder", "the bundle's directory"),
          texts("--with", "a bundle, or a folder of bundles, that a child run may name, besides those beside this one")),
      one("convert", "rewrite a bundle.json of the earlier form, filling steps, gates and children from a rehearsal",
          place("folder", "the bundle's directory"),
          texts("--with", "a bundle, or a folder of bundles, that a child run may name, besides those beside this one")),
      one("digest", "print the digests approvals are held by, of the workflows in a folder or of one (--json for JSON)",
          place("folder", "a folder of workflows, or one bundle's directory")),
      declare::cmd({.name_ = "changes", .summary_ = "list what changed in the tools a workflow can use (--json for JSON)"}),
      declare::cmd({.name_    = "check",
                    .summary_ = "read workflows' text against the changes of the tools; runs nothing (--json for JSON)",
                    .options_ = declare::options(flag("--configured", "check the workflows of the folders config.toml lists"),
                                                 flag("--installed", "check the bundles the database holds, without changing it"),
                                                 path("--changes", "read this list of changes in place of the built-in one")),
                    .positionals_ = declare::positionals(declare::pos({.name_          = "folder",
                                                                       .description_   = "workflows, or one bundle's directory",
                                                                       .value_         = etcli::value_kind::text,
                                                                       .required_      = false,
                                                                       .maximum_count_ = 64,
                                                                       .completion_    = declare::file_completion()}))}));
}

consteval auto gate() -> subtree {
  return group(
      "gate", "list and answer the gates a run waits at",
      one("list", "list the gates in a run's tree from the store; an empty list exits 0 (--json for JSON)",
          word("run", "workflow run identifier; with --recorded, a root run's id"),
          flag("--recorded", "read the store alone, with no engine database, daemon or runtime: the gates recorded under the "
                             "root run id, each open (no settlement recorded) or settled, with no interaction ids")),
      one("approve", "approve a gate by interaction id, or by run when exactly one gate is pending",
          word("target", "interaction identifier, or a run"),
          text("--gate", "with a run: the gate's name, to pick one of several"),
          text("--note", "an optional note, sent as the reason"), key(), local()),
      two("answer", "answer a question gate with one of its choices, or with text when it has none",
          word("target", "interaction identifier, or a run"), word("answer", "a choice, or the answer's text"),
          text("--gate", "with a run: the gate's name, to pick one of several"), key(), local()),
      one("reject", "reject a gate with a reason, addressed as approve is", word("target", "interaction identifier, or a run"),
          text("--gate", "with a run: the gate's name, to pick one of several"),
          text("--reason", "why the gate is rejected (required)"), key(), local()));
}

consteval auto grant() -> subtree {
  return group("grant", "the folders and programs a run may be granted on this machine",
               leaf("list", "list what a run may be granted without asking, from config.toml (--json for JSON)"),
               one("remove", "take folders and programs out of the list; open runs keep what they were granted",
                   word("label", "the name grant list shows; none with --workflow", false),
                   text("--workflow", "take out every entry of one workflow: its name, or name@version")),
               leaf("carry", "give the approvals of one folder's workflows to another's of the same name (--json for JSON)",
                    text("--from", "the folder of the workflows as they were"),
                    text("--to", "the folder of the workflows as they are to be")));
}

consteval auto database_backup() -> subtree {
  return leaf("backup",
              "back up the database and store, check the backup, and delete the older backups it replaces (--json for JSON)",
              number("--serve-lock-fd", "a descriptor of <database>.serve.lock that the caller holds locked"),
              number("--work-lock-fd", "a descriptor of <database>.centuriond.lock that the caller holds locked"));
}

consteval auto database_restore() -> subtree {
  return leaf("restore", "put a backup back, after setting aside what stands (--json for JSON)",
              text("--from", "a backup, or a folder that was set aside"),
              flag("--yes", "restore a backup of another version without asking"),
              flag("--check", "say which backups can be put back, and change nothing"),
              flag("--status", "say whether a restore is unfinished, and change nothing"),
              number("--serve-lock-fd", "a descriptor of <database>.serve.lock that the caller holds locked"),
              number("--work-lock-fd", "a descriptor of <database>.centuriond.lock that the caller holds locked"));
}

consteval auto database_rejoin() -> subtree {
  return leaf("rejoin", "make the store belong to the database beside it again, after both were moved (--json for JSON)",
              flag("--check", "say what would be done and which runs are unfinished, and change nothing"),
              number("--serve-lock-fd", "a descriptor of <database>.serve.lock that the caller holds locked"),
              number("--work-lock-fd", "a descriptor of <database>.centuriond.lock that the caller holds locked"));
}

consteval auto steer() -> subtree {
  return two("steer", "record a steering note for a run in the store and signal the run with its id (centurion.steer)",
             word("run", "workflow run identifier"), word("note", "the note"), key(), local());
}

consteval auto actor() -> subtree {
  return group(
      "actor", "manage the actors who act on runs and their action grants",
      leaf("list", "list every actor, what it maps from and its grants (--json for JSON)", local()),
      two("add", "add a person mapped from a principal, or a workflow mapped from a bundle",
          declare::pos({.name_        = "kind",
                        .description_ = "person or workflow",
                        .value_       = etcli::value_kind::choice,
                        .completion_  = declare::choice_completion("person", "workflow")}),
          word("name", "the actor's name: a-z, 0-9, '.', '_', '-'"),
          text("--for-principal", "the principal a person maps from (--principal is the caller's)"),
          text("--bundle", "the bundle name a workflow maps from"),
          text("--acts-for", "delegate a person: the principal whose runs it reaches, to answer questions only"), key(), local()),
      two("grant", "grant an actor actions (needs manage)", word("name", "the actor's name"),
          word("actions", "comma-separated: comment, ready, begin, gate.answer, question.answer, steer, manage, publish"),
          text("--kind", "person or workflow, when a person and a workflow share the name"), key(), local()),
      two("revoke", "revoke actions from an actor (needs manage)", word("name", "the actor's name"),
          word("actions", "comma-separated: comment, ready, begin, gate.answer, question.answer, steer, manage, publish"),
          text("--kind", "person or workflow, when a person and a workflow share the name"), key(), local()));
}

consteval auto annotate() -> subtree {
  return group(
      "annotate", "comment on the lines of a spec a run waits on",
      one("show", "show the latest spec version the run recorded, numbered (--json for JSON)",
          word("run", "workflow run identifier"), text("--conductor", "the run that asked the spec gate, when several did")),
      one("add", "draft a comment on lines of the latest spec version, kept on this machine",
          word("run", "workflow run identifier"), text("--conductor", "the run that asked the spec gate, when several did"),
          text("--lines", "the lines, N or N-M (1-based, inclusive)"),
          declare::opt({.long_name_   = "--kind",
                        .description_ = "delete, insert, replace or remark",
                        .value_       = etcli::value_kind::choice,
                        .completion_  = declare::choice_completion("delete", "insert", "replace", "remark")}),
          text("--text", "the comment (optional for a delete)"), text("--with", "the new text, for insert and replace"),
          text("--requirement", "a requirement the comment is about")),
      one("list", "list the drafts, the batches sent and their answers (--json for JSON)",
          word("run", "workflow run identifier")),
      two("drop", "remove one draft", word("run", "workflow run identifier"), word("id", "the draft's id, such as c1")),
      one("history", "show everything the store holds of the run's spec (--json for centurion.spec.v1)",
          word("run", "the root run's identifier")),
      one("send", "send the drafts as one batch and answer the pending spec gate with revise (centurion.spec.send)",
          word("run", "workflow run identifier"), local()));
}

consteval auto delivery() -> subtree {
  return group(
      "delivery", "start a run that waits for a person",
      one("start", "start a run of an installed bundle with the delivery budget (24 h, 4096 attempts)",
          word("bundle", "name (published version) or name@version"),
          declare::opt(
              {.long_name_ = "--input", .description_ = "input JSON", .value_ = etcli::value_kind::text, .default_value_ = "{}"}),
          key(), flag("--wait", "wait until the run settles or reaches a gate"),
          number("--timeout", "seconds to wait with --wait", "600"),
          flag("--local", "start and evaluate in this process; refused while a daemon serves the database"),
          text("--effects", "what the run's effect log records, as JSON (as run start)"),
          texts("--model",
                "use MODEL for every call of VENDOR (VENDOR=MODEL) or that names the model OLD (OLD=MODEL); repeatable; "
                "MODEL must already be in the bundle's grant"),
          text("--resume", "answer the calls of this run that are unchanged, from its first call to the first one that is new, "
                           "edited or failed, from that run's recorded results")));
}

// `pool run`, placed in the engine's `pool` group.
consteval auto pool_run() -> subtree {
  return leaf("run",
              "run a command line with slots of a pool: pool run [options] -- <command line>. It waits for its turn, and "
              "starts a daemon when none serves. Don't wrap a command that waits for a run whose steps use the pool",
              text("--pool", "the pool (default: heavy)"), number("--slots", "how many of its slots", "1"));
}

} // namespace detail
/// @endcond

/// The command tree of `centurion`: the global options with `defaults`, the engine's families, Centurion's `serve` commands and
/// Centurion's own commands.
export inline constexpr auto tree = declare::cmd(
    {.name_        = "centurion",
     .summary_     = "Agent loops as Lua workflows on centurion-engine",
     .options_     = engine::commands::global_options<defaults, capacities>(),
     .subcommands_ = declare::subcommands(
         engine::commands::db_family<capacities>(detail::database_backup(), detail::database_restore(),
                                                 detail::database_rejoin()),
         engine::commands::bundle_family<capacities>(), engine::commands::script_family<capacities>(),
         engine::commands::definition_family<capacities>(),
         engine::commands::run_family<capacities>(detail::run_watch(), detail::run_metrics()),
         engine::commands::interaction_family<capacities>(), daemon::serve_family<capacities>(),
         engine::commands::pool_family<capacities>(detail::pool_run()), detail::terminal(), detail::colours(), detail::eval(),
         detail::group("recording", "export a run's model turns as recordings for replay",
                       detail::one("export",
                                   "write a run tree's model turns from its effect log as a recordings file, one "
                                   "centurion.recording.v1 line each, sorted and unique; a turn recorded without its payloads is "
                                   "refused by name",
                                   detail::word("run", "the root run's identifier"),
                                   detail::path("--out", "write the file here (default: standard output)"))),
         detail::workflow(), detail::gate(), detail::grant(), detail::steer(), detail::actor(),
         detail::group("plan", "read the plans Centurion has recorded",
                       detail::one("show", "show a recorded plan revision from Centurion's store (--json for centurion.plan.v1)",
                                   detail::word("run", "the root run's identifier"),
                                   detail::number("--revision", "the revision to show (default: the latest)"))),
         detail::group("workspace", "read the workspace snapshots Centurion has recorded",
                       detail::one("history",
                                   "show the snapshots of a run's worktree from Centurion's store (--json for "
                                   "centurion.workspace.v1)",
                                   detail::word("root", "the root run's identifier"),
                                   detail::text("--run", "only the snapshots written by this run"))),
         detail::group("turn", "read the model turns that are running now",
                       detail::one("progress",
                                   "show the model turns of a run tree that are running now, with their text, tool uses and "
                                   "usage so far, from Centurion's store (--json for centurion.turn_progress.v2)",
                                   detail::word("root", "the root run's identifier"))),
         detail::group("pr", "read the pull request text recorded for a run",
                       detail::one("show",
                                   "show the recorded pull request text of a run from Centurion's store (--json for "
                                   "centurion.pull_request.v1)",
                                   detail::word("run", "the root run's identifier"),
                                   detail::text("--writer", "the run that wrote it, when the root has more than one"))),
         detail::group("request", "read the recorded request of a run",
                       detail::one("show",
                                   "show the recorded request of a run (task, specification path, branch, limits) from "
                                   "Centurion's store (--json for centurion.delivery_request.v1)",
                                   detail::word("run", "the root run's identifier"),
                                   detail::text("--writer", "the run that wrote it, when the root has more than one"))),
         detail::group("review", "read the recorded reviews and decisions of a run",
                       detail::one("show",
                                   "show the recorded reviews, findings and decisions of a run from Centurion's store "
                                   "(--json for centurion.review.v1)",
                                   detail::word("run", "the root run's identifier"),
                                   detail::text("--writer", "the run that wrote them, when the root has more than one"),
                                   detail::number("--round", "only this round (default: every round)"))),
         detail::annotate(),
         detail::group(
             "spec", "act on a run's spec versions",
             detail::one("ready",
                         "mark the latest spec version ready (centurion.spec.ready); the spec gate still waits for begin",
                         detail::word("run", "the root run's identifier"),
                         detail::text("--conductor", "the conductor run, when more than one recorded versions"),
                         detail::text("--key", "the request key: a repeat with the same key replays"), detail::local())),
         detail::delivery(), detail::leaf("version", "print the versions this binary was built from"))});

} // namespace centurion::cmd::centurion
