/// @file
/// @brief The `centurion` commands.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.runtime;
import centurion.engine.version;
import centurion.daemon;
#ifdef CENTURION_IMPULSOR_SESSION
import centurion.engine.store;
import centurion.host.colours_live;
import centurion.host.live_terminal;
import centurion.host.session_run;
#endif

namespace centurion::cmd::centurion {

/// @cond implementation
auto terminal_list(engine::cli::arguments const& args, engine::cli::streams& io) -> int;
auto terminal_attach(engine::cli::arguments const& args, engine::cli::streams& io) -> int;
auto colours_inspect(engine::cli::arguments const& args, engine::cli::streams& io) -> int;
auto colours_preflight(engine::cli::arguments const& args, engine::cli::streams& io) -> int;
#ifdef CENTURION_IMPULSOR_SESSION
auto colours_run_reviewed(engine::cli::arguments const& args, engine::cli::streams& io) -> int;
#endif
/// @endcond

auto resolve_database(std::span<char const* const> argv) -> std::string {
  return daemon::resolve_database(argv);
}

auto select_database(std::span<char const* const> argv) -> std::expected<std::string, std::string> {
  return daemon::select_database(argv);
}

namespace {

// The options of `eval` that take a value, and the engine's global options that do: the words after them are not packages.
auto takes_value(std::string_view word) -> bool {
  for (auto const name : {"--model", "--max-usd", "--concurrency", "--run", "--out", "--database", "--principal", "--daemon",
                          "--timeout", "--socket"}) {
    if (word == name) {
      return true;
    }
  }
  return false;
}

// `eval`'s command line with each repeated `--model` joined by commas and the packages by one separator character.
auto join_eval_words(std::span<char const* const> argv, std::size_t command) -> std::vector<std::string> {
  auto words    = std::vector<std::string>{};
  auto models   = std::optional<std::size_t>{};
  auto packages = std::optional<std::size_t>{};
  for (std::size_t index = 0; index < argv.size(); ++index) {
    auto const word = std::string_view{argv[index]};
    if (index <= command) {
      words.emplace_back(word);
      continue;
    }
    if (word == "--") {
      for (++index; index < argv.size(); ++index) {
        auto const package = std::string{argv[index]};
        if (packages) {
          words[*packages] += '\x1f' + package;
        } else {
          packages = words.size();
          words.emplace_back("--packages=" + package);
        }
      }
      break;
    }
    auto const equal = word.starts_with("--model=");
    if ((word == "--model" && index + 1 < argv.size()) || equal) {
      auto const value = equal ? std::string{word.substr(8)} : std::string{argv[++index]};
      if (models) {
        words[*models] += "," + value;
      } else {
        models = words.size();
        words.emplace_back("--model=" + value);
      }
      continue;
    }
    if (word.starts_with("-") && word.size() > 1) {
      words.emplace_back(word);
      if (takes_value(word) && index + 1 < argv.size()) {
        words.emplace_back(argv[++index]);
      }
      continue;
    }
    if (packages) {
      words[*packages] += '\x1f' + std::string{word};
    } else {
      packages = words.size();
      words.emplace_back("--packages=" + std::string{word});
    }
  }
  return words;
}

} // namespace

auto run_command_line(engine::cli::application const& application, std::span<char const* const> argv, std::ostream& out,
                      std::ostream& err) -> int {
  // `delivery install --check A --check B` is `--check A,B`: the engine's options keep one value each. So are the repeated
  // `--model` and the packages of `eval`.
  auto installs = false;
  auto evals    = std::optional<std::size_t>{};
  for (std::size_t index = 1; index + 1 < argv.size(); ++index) {
    installs = installs || (std::string_view{argv[index]} == "delivery" && std::string_view{argv[index + 1]} == "install");
  }
  for (std::size_t index = 1; index < argv.size() && !evals; ++index) {
    auto const word = std::string_view{argv[index]};
    if (word == "eval") {
      evals = index;
    } else if (word.starts_with("-")) {
      index += takes_value(word) && index + 1 < argv.size() ? 1 : 0;
    } else {
      break;
    }
  }
  if (evals) {
    auto words    = join_eval_words(argv, *evals);
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    return application.run(pointers, out, err);
  }
  if (!installs) {
    return application.run(argv, out, err);
  }
  auto words  = std::vector<std::string>{};
  auto joined = std::optional<std::size_t>{};
  for (std::size_t index = 0; index < argv.size(); ++index) {
    auto const word  = std::string_view{argv[index]};
    auto const equal = word.starts_with("--check=");
    if (index > 0 && (word == "--check" || equal) && (equal || index + 1 < argv.size())) {
      auto const value = equal ? std::string{word.substr(8)} : std::string{argv[++index]};
      if (joined) {
        words[*joined] += "," + value;
      } else {
        joined = words.size();
        words.emplace_back("--check=" + value);
      }
      continue;
    }
    words.emplace_back(word);
  }
  auto pointers = std::vector<char const*>{};
  for (auto const& word : words) {
    pointers.push_back(word.c_str());
  }
  return application.run(pointers, out, err);
}

auto version() -> std::string_view {
  return CENTURION_VERSION;
}

auto cli_defaults(engine::commands::daemon_mode mode) -> engine::commands::global_defaults {
  auto chosen         = daemon::global_defaults();
  chosen.daemon_mode_ = mode;
  return chosen;
}

auto make_application(engine::runtime::runtime_options const& base, engine::commands::daemon_mode mode)
    -> std::expected<engine::cli::application, std::string> {
  auto const globals     = cli_defaults(mode);
  auto       application = engine::cli::application("centurion", "Agent loops as Lua workflows on centurion-engine");
  if (auto added = engine::commands::add_globals(application, globals); !added) {
    return std::unexpected(std::move(added.error()));
  }
  // Every engine family but `serve`, which is `centuriond`'s composition (ADR-0100 section 5).
  constexpr auto families =
      std::array{engine::commands::family::db,         engine::commands::family::bundle, engine::commands::family::script,
                 engine::commands::family::definition, engine::commands::family::run,    engine::commands::family::interaction};
  if (auto added = engine::commands::add_commands(application, base, globals, families); !added) {
    return std::unexpected(std::move(added.error()));
  }
  if (auto added = daemon::add_serve_commands(application, base, globals); !added) {
    return std::unexpected(std::move(added.error()));
  }
  for (auto command :
       {engine::cli::command{
            .path_        = {"terminal", "list"},
            .help_        = "list active terminals on the local feed",
            .positionals_ = {{.name_ = "target", .help_ = "terminal socket or evidence parent directory", .required_ = false}},
            .handler_     = terminal_list},
        engine::cli::command{
            .path_        = {"terminal", "attach"},
            .help_        = "watch the current terminal screen read-only",
            .positionals_ = {{.name_ = "target", .help_ = "socket, evidence directory, or session ID"},
                             {.name_ = "session", .help_ = "session ID when a target is supplied", .required_ = false}},
            .handler_     = terminal_attach}}) {
    if (auto added = application.add(std::move(command)); !added) {
      return std::unexpected(std::move(added.error()));
    }
  }
  if (auto added = application.add(engine::cli::command{
          .path_        = {"colours", "inspect"},
          .help_        = "serve retained Colours history without executing workflows",
          .positionals_ = {{.name_ = "evidence", .help_ = "absolute path of the private Colours evidence directory"}},
          .handler_     = colours_inspect});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  if (auto added = application.add(
          engine::cli::command{.path_        = {"colours", "preflight"},
                               .help_        = "grade a reviewed Colours submission against positive and negative replay cases",
                               .positionals_ = {{.name_ = "submission", .help_ = "reviewed submission JSON file"},
                                                {.name_ = "evidence", .help_ = "new absolute evidence directory"}},
                               .options_     = {{.name_ = "sha256", .help_ = "approved SHA-256 of the exact submission file"},
                                                {.name_ = "profile", .help_ = "codex-interactive (default) or codex-exec"}},
                               .handler_     = colours_preflight});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
#ifdef CENTURION_IMPULSOR_SESSION
  if (auto added = application.add(engine::cli::command{
          .path_        = {"colours", "run-reviewed"},
          .help_        = "run approved authored Colours in prepared Codex guests",
          .positionals_ = {{.name_ = "submission", .help_ = "reviewed submission JSON file"},
                           {.name_ = "socket", .help_ = "absolute Docker Unix socket"},
                           {.name_ = "guest", .help_ = "full ID of the prepared red or ordered guest"},
                           {.name_ = "evidence", .help_ = "new absolute evidence directory"}},
          .options_     = {{.name_ = "sha256", .help_ = "approved SHA-256 of the exact submission file"},
                           {.name_ = "profile", .help_ = "codex-interactive (default) or codex-exec"},
                           {.name_ = "estimated-cost-cents", .help_ = "operator-provided estimate in USD cents"},
                           {.name_ = "approved-cost-cents", .help_ = "approved estimate ceiling in USD cents"},
                           {.name_ = "parallel-count-guest", .help_ = "full ID of the prepared count guest"},
                           {.name_ = "parallel-green-guest", .help_ = "full ID of the prepared green guest"},
                           {.name_ = "live-terminals", .help_ = "serve authorized terminal screens and history", .flag_ = true}},
          .handler_     = colours_run_reviewed});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  using colours_client = host::colours_live::client;
  for (auto selected : {colours_client::claude_print, colours_client::codex_exec, colours_client::codex_interactive}) {
    auto const interactive = selected == colours_client::codex_interactive;
    auto const codex       = selected != colours_client::claude_print;
    auto       options     = std::vector<engine::cli::option_spec>{
        {.name_ = "live-terminals", .help_ = "serve the local read-only terminal feed", .flag_ = true}};
    if (codex) {
      options.push_back({.name_ = "all-tasks", .help_ = "run the full frozen three-task Colours workflow", .flag_ = true});
    }
    if (interactive) {
      options.push_back({.name_ = "parallel-count-guest", .help_ = "full ID of the prepared count guest"});
      options.push_back({.name_ = "parallel-green-guest", .help_ = "full ID of the prepared green guest"});
    }
    if (auto added =
            application.add(
                engine::cli::command{
                    .path_        = {"colours", interactive ? "codex-interactive"
                                                : codex     ? "codex-exec"
                                                            : "claude-print"},
                    .help_        = interactive ? "run Colours in an interactive Codex terminal"
                                    : codex     ? "run one Colours task in a qualified Codex guest"
                                                : "run Colours in a prepared disposable Claude print guest",
                    .positionals_ = {{.name_ = "socket", .help_ = "absolute Docker Unix socket"},
                                     {.name_ = "guest", .help_ = "full ID of the isolated Colours guest"},
                                     {.name_ = "evidence", .help_ = "new absolute host evidence directory"}},
                    .options_     = std::move(options),
                    .handler_ =
                        [selected, codex, interactive](engine::cli::arguments const& args, engine::cli::streams& io) {
                          auto terminals = std::shared_ptr<host::live_terminal::registry>{};
                          if (args.flag("live-terminals")) {
                            // This runtime owns the guest and all runs that can enter its dedicated registry.
                            terminals = std::make_shared<host::live_terminal::registry>([interactive](std::string_view principal,
                                                                                                      std::string_view) {
                              if (principal != host::session_run::principal_name) {
                                return host::live_terminal::access::denied;
                              }
                              return interactive ? host::live_terminal::access::screen : host::live_terminal::access::metadata;
                            });
                          }
                          auto parallel = std::optional<std::array<std::string, 2>>{};
                          if (interactive) {
                            auto count = args.value("parallel-count-guest");
                            auto green = args.value("parallel-green-guest");
                            if (count.has_value() != green.has_value()) {
                              io.err_ << "Supply both the count and green guest IDs for the three-way fan-out\n";
                              return 2;
                            }
                            if (count) {
                              parallel = std::array{std::string{*count}, std::string{*green}};
                            }
                          }
                          auto result = host::colours_live::run({.socket_          = args.value("socket").value(),
                                                                 .guest_           = args.value("guest").value(),
                                                                 .directory_       = args.value("evidence").value(),
                                                                 .terminals_       = std::move(terminals),
                                                                 .client_          = selected,
                                                                 .parallel_guests_ = std::move(parallel),
                                                                 .all_tasks_       = codex && args.flag("all-tasks")});
                          if (!result) {
                            io.err_ << result.error() << '\n';
                            return 1;
                          }
                          auto const completed = result->status_ == engine::store::run_status::completed;
                          io.out_ << std::format("Colours run {} {}\n", result->id_,
                                                 completed ? "completed" : "did not complete");
                          return completed ? 0 : 1;
                        }});
        !added) {
      return std::unexpected(std::move(added.error()));
    }
  }
#endif
  if (auto added = application.add(engine::cli::command{.path_        = {"run", "watch"},
                                                        .help_        = "watch a run on the local daemon",
                                                        .positionals_ = {{.name_ = "run", .help_ = "workflow run identifier"}},
                                                        .handler_     = engine::commands::bind(base, globals, watch)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  if (auto added = application.add(engine::cli::command{
          .path_        = {"run", "metrics"},
          .help_        = "show what a run tree's model turns and agent calls came to, by vendor and model, from Centurion's "
                          "store (--json for centurion.run_metrics.v1)",
          .positionals_ = {{.name_ = "run", .help_ = "the root run's identifier"}},
          .handler_     = engine::commands::bind(base, globals, run_metrics)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  application.describe({"eval"}, "run the evals beside the code (ADR-0125)");
  if (auto added = application.add(engine::cli::command{
          .path_ = {"eval"},
          .help_ = "run every <name>_eval.lua under the packages (default ./...) against recorded model replies, in a "
                   "runtime, database and store of its own in --out, never a daemon's; exit 0 when every case passes, "
                   "1 when any fails, errors or is skipped, 2 for a usage error or an eval that does not load",
          .positionals_ =
              {{.name_ = "package", .help_ = "a directory, dir/... or an eval file (default ./...)", .required_ = false}},
          .options_ =
              {{.name_ = "live", .help_ = "call the models for real; a vendor billed in USD needs --max-usd", .flag_ = true},
               {.name_ = "update",
                .help_ = "with --live, rewrite each eval's recordings from the run's effect log",
                .flag_ = true},
               {.name_ = "model", .help_ = "with --live, use MODEL for VENDOR in every turn (VENDOR=MODEL; repeatable)"},
               {.name_ = "max-usd", .help_ = "with --live, the most the eval may spend, in dollars"},
               {.name_ = "concurrency", .help_ = "cases run at once, 1 to 64 (default: the eval's, else 4)"},
               {.name_ = "run", .help_ = "only the evals whose name, or cases whose name:case, match this regular expression"},
               {.name_ = "out", .help_ = "the output directory, new or empty (default: <home>/evals/<UTC time>)"},
               {.name_ = "packages", .help_ = "(set by the command line: the packages, joined)"}},
          .handler_ = engine::commands::bind(base, globals, eval)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  application.describe({"recording"}, "export a run's model turns as recordings for replay (ADR-0124)");
  if (auto added = application.add(engine::cli::command{
          .path_        = {"recording", "export"},
          .help_        = "write a run tree's model turns from its effect log as a recordings file, one centurion.recording.v1 "
                          "line each, sorted and unique; a turn recorded without its payloads is refused by name",
          .positionals_ = {{.name_ = "run", .help_ = "the root run's identifier"}},
          .options_     = {{.name_ = "out", .help_ = "write the file here (default: standard output)"}},
          .handler_     = engine::commands::bind(base, globals, recording_export)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  application.describe({"gate"}, "list and answer the gates a run waits at (ADR-0089)");
  auto const key         = engine::cli::option_spec{.name_ = "key", .help_ = "idempotency key (default: a new one)"};
  auto const act_locally = engine::cli::option_spec{
      .name_ = "local", .help_ = "act in this process; refused while a daemon serves the database", .flag_ = true};
  auto const gate_option =
      engine::cli::option_spec{.name_ = "gate", .help_ = "with a run: the gate's name, to pick one of several"};
  for (auto command :
       {engine::cli::command{
            .path_        = {"gate", "list"},
            .help_        = "list the gates in a run's tree from the store; an empty list exits 0 (--json for JSON)",
            .positionals_ = {{.name_ = "run", .help_ = "workflow run identifier; with --recorded, a root run's id"}},
            .options_     = {{.name_ = "recorded",
                              .help_ = "read the store alone, with no engine database, daemon or runtime: the gates "
                                       "recorded under the root run id, each open (no settlement recorded) or "
                                       "settled, with no interaction ids",
                              .flag_ = true}},
            .handler_     = engine::commands::bind(base, globals, gate_list)},
        engine::cli::command{
            .path_        = {"gate", "approve"},
            .help_        = "approve a gate by interaction id, or by run when exactly one gate is pending",
            .positionals_ = {{.name_ = "target", .help_ = "interaction identifier, or a run"}},
            .options_     = {gate_option, {.name_ = "note", .help_ = "an optional note, sent as the reason"}, key, act_locally},
            .handler_     = engine::commands::bind(base, globals, gate_approve)},
        engine::cli::command{
            .path_        = {"gate", "reject"},
            .help_        = "reject a gate with a reason, addressed as approve is",
            .positionals_ = {{.name_ = "target", .help_ = "interaction identifier, or a run"}},
            .options_     = {gate_option, {.name_ = "reason", .help_ = "why the gate is rejected (required)"}, key, act_locally},
            .handler_     = engine::commands::bind(base, globals, gate_reject)},
        engine::cli::command{
            .path_        = {"steer"},
            .help_        = "record a steering note for a run in the store and signal the run with its id (centurion.steer)",
            .positionals_ = {{.name_ = "run", .help_ = "workflow run identifier"}, {.name_ = "note", .help_ = "the note"}},
            .options_     = {key, act_locally},
            .handler_     = engine::commands::bind(base, globals, steer)}}) {
    if (auto added = application.add(std::move(command)); !added) {
      return std::unexpected(std::move(added.error()));
    }
  }
  application.describe({"actor"}, "manage the actors who act on runs and their action grants (ADR-0101)");
  {
    auto const local = engine::cli::option_spec{
        .name_ = "local", .help_ = "act in this process; refused while a daemon serves the database", .flag_ = true};
    auto const kind_option =
        engine::cli::option_spec{.name_ = "kind", .help_ = "person or workflow, when a person and a workflow share the name"};
    auto const actions = engine::cli::positional_spec{
        .name_ = "actions", .help_ = "comma-separated: comment, ready, begin, gate.answer, steer, manage"};
    for (auto& command : std::to_array<engine::cli::command>(
             {engine::cli::command{.path_    = {"actor", "list"},
                                   .help_    = "list every actor, what it maps from and its grants (--json for JSON)",
                                   .options_ = {local},
                                   .handler_ = engine::commands::bind(base, globals, actor_list)},
              engine::cli::command{.path_        = {"actor", "add"},
                                   .help_        = "add a person mapped from a principal, or a workflow mapped from a bundle",
                                   .positionals_ = {{.name_ = "kind", .help_ = "person or workflow"},
                                                    {.name_ = "name", .help_ = "the actor's name: a-z, 0-9, '.', '_', '-'"}},
                                   .options_     = {{.name_ = "for-principal",
                                                     .help_ = "the principal a person maps from (--principal is the caller's)"},
                                                    {.name_ = "bundle", .help_ = "the bundle name a workflow maps from"},
                                                    key,
                                                    local},
                                   .handler_     = engine::commands::bind(base, globals, actor_add)},
              engine::cli::command{.path_        = {"actor", "grant"},
                                   .help_        = "grant an actor actions (needs manage)",
                                   .positionals_ = {{.name_ = "name", .help_ = "the actor's name"}, actions},
                                   .options_     = {kind_option, key, local},
                                   .handler_     = engine::commands::bind(base, globals, actor_grant)},
              engine::cli::command{.path_        = {"actor", "revoke"},
                                   .help_        = "revoke actions from an actor (needs manage)",
                                   .positionals_ = {{.name_ = "name", .help_ = "the actor's name"}, actions},
                                   .options_     = {kind_option, key, local},
                                   .handler_     = engine::commands::bind(base, globals, actor_revoke)}})) {
      if (auto added = application.add(std::move(command)); !added) {
        return std::unexpected(std::move(added.error()));
      }
    }
  }
  application.describe({"plan"}, "read the plans Centurion has recorded (ADR-0093)");
  if (auto added = application.add(
          engine::cli::command{.path_ = {"plan", "show"},
                               .help_ = "show a recorded plan revision from Centurion's store (--json for centurion.plan.v1)",
                               .positionals_ = {{.name_ = "run", .help_ = "the root run's identifier"}},
                               .options_     = {{.name_ = "revision", .help_ = "the revision to show (default: the latest)"}},
                               .handler_     = engine::commands::bind(base, globals, plan_show)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  application.describe({"workspace"}, "read the workspace snapshots Centurion has recorded (ADR-0095)");
  if (auto added = application.add(engine::cli::command{
          .path_        = {"workspace", "history"},
          .help_        = "show the snapshots of a run's worktree from Centurion's store (--json for centurion.workspace.v1)",
          .positionals_ = {{.name_ = "root", .help_ = "the root run's identifier"}},
          .options_     = {{.name_ = "run", .help_ = "only the snapshots written by this run"}},
          .handler_     = engine::commands::bind(base, globals, workspace_history)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  application.describe({"turn"}, "read the model turns that are running now (ADR-0116, ADR-0123)");
  if (auto added = application.add(engine::cli::command{
          .path_        = {"turn", "progress"},
          .help_        = "show the model turns of a run tree that are running now, with their text, tool uses and usage so "
                          "far, from Centurion's store (--json for centurion.turn_progress.v2)",
          .positionals_ = {{.name_ = "root", .help_ = "the root run's identifier"}},
          .handler_     = engine::commands::bind(base, globals, turn_progress)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  application.describe({"pr"}, "read the pull request a delivery run recorded (ADR-0096)");
  if (auto added = application.add(engine::cli::command{
          .path_        = {"pr", "show"},
          .help_        = "show the recorded pull request text of a delivery run from Centurion's store (--json for "
                          "centurion.pull_request.v1)",
          .positionals_ = {{.name_ = "run", .help_ = "the root run's identifier"}},
          .options_     = {{.name_ = "writer", .help_ = "the conductor run that wrote it, when the root has more than one"}},
          .handler_     = engine::commands::bind(base, globals, pr_show)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  application.describe({"request"}, "read what a delivery run was asked to do (ADR-0096)");
  if (auto added = application.add(engine::cli::command{
          .path_        = {"request", "show"},
          .help_        = "show the recorded request of a delivery run (task, specification path, branch, limits) from "
                          "Centurion's store (--json for centurion.delivery_request.v1)",
          .positionals_ = {{.name_ = "run", .help_ = "the root run's identifier"}},
          .options_     = {{.name_ = "writer", .help_ = "the conductor run that wrote it, when the root has more than one"}},
          .handler_     = engine::commands::bind(base, globals, request_show)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  application.describe({"review"}, "read the reviews and decisions a delivery run recorded (ADR-0096)");
  if (auto added = application.add(engine::cli::command{
          .path_ = {"review", "show"},
          .help_ = "show the recorded reviews, findings and decisions of a delivery run from Centurion's store (--json for "
                   "centurion.review.v1)",
          .positionals_ = {{.name_ = "run", .help_ = "the root run's identifier"}},
          .options_     = {{.name_ = "writer", .help_ = "the conductor run that wrote them, when the root has more than one"},
                           {.name_ = "round", .help_ = "only this round (default: every round)"}},
          .handler_     = engine::commands::bind(base, globals, review_show)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  application.describe({"annotate"}, "comment on the lines of a spec a run waits on (ADR-0092)");
  for (auto command :
       {engine::cli::command{.path_        = {"annotate", "show"},
                             .help_        = "show the latest spec version the run recorded, numbered (--json for JSON)",
                             .positionals_ = {{.name_ = "run", .help_ = "workflow run identifier"}},
                             .options_ = {{.name_ = "conductor", .help_ = "the run that asked the spec gate, when several did"}},
                             .handler_ = engine::commands::bind(base, globals, annotate_show)},
        engine::cli::command{.path_        = {"annotate", "add"},
                             .help_        = "draft a comment on lines of the latest spec version, kept on this machine",
                             .positionals_ = {{.name_ = "run", .help_ = "workflow run identifier"}},
                             .options_ = {{.name_ = "conductor", .help_ = "the run that asked the spec gate, when several did"},
                                          {.name_ = "lines", .help_ = "the lines, N or N-M (1-based, inclusive)"},
                                          {.name_ = "kind", .help_ = "delete, insert, replace or remark"},
                                          {.name_ = "text", .help_ = "the comment (optional for a delete)"},
                                          {.name_ = "with", .help_ = "the new text, for insert and replace"},
                                          {.name_ = "requirement", .help_ = "a requirement the comment is about"}},
                             .handler_ = engine::commands::bind(base, globals, annotate_add)},
        engine::cli::command{.path_        = {"annotate", "list"},
                             .help_        = "list the drafts, the batches sent and their answers (--json for JSON)",
                             .positionals_ = {{.name_ = "run", .help_ = "workflow run identifier"}},
                             .handler_     = engine::commands::bind(base, globals, annotate_list)},
        engine::cli::command{.path_        = {"annotate", "drop"},
                             .help_        = "remove one draft",
                             .positionals_ = {{.name_ = "run", .help_ = "workflow run identifier"},
                                              {.name_ = "id", .help_ = "the draft's id, such as c1"}},
                             .handler_     = engine::commands::bind(base, globals, annotate_drop)},
        engine::cli::command{.path_        = {"annotate", "history"},
                             .help_        = "show everything the store holds of the run's spec (--json for centurion.spec.v1)",
                             .positionals_ = {{.name_ = "run", .help_ = "the root run's identifier"}},
                             .handler_     = engine::commands::bind(base, globals, annotate_history)},
        engine::cli::command{.path_        = {"annotate", "send"},
                             .help_        = "send the drafts as one batch and answer the pending spec gate with revise "
                                             "(centurion.spec.send)",
                             .positionals_ = {{.name_ = "run", .help_ = "workflow run identifier"}},
                             .options_     = {{.name_ = "local",
                                               .help_ = "act in this process; refused while a daemon serves the database",
                                               .flag_ = true}},
                             .handler_     = engine::commands::bind(base, globals, annotate_send)}}) {
    if (auto added = application.add(std::move(command)); !added) {
      return std::unexpected(std::move(added.error()));
    }
  }
  application.describe({"spec"}, "act on a run's spec versions (ADR-0102)");
  if (auto added = application.add(engine::cli::command{
          .path_        = {"spec", "ready"},
          .help_        = "mark the latest spec version ready (centurion.spec.ready); the spec gate still waits for begin",
          .positionals_ = {{.name_ = "run", .help_ = "the root run's identifier"}},
          .options_ =
              {{.name_ = "conductor", .help_ = "the conductor run, when more than one recorded versions"},
               {.name_ = "key", .help_ = "the request key: a repeat with the same key replays"},
               {.name_ = "local", .help_ = "act in this process; refused while a daemon serves the database", .flag_ = true}},
          .handler_ = engine::commands::bind(base, globals, spec_ready)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  application.describe({"delivery"}, "install and start the delivery chain (ADR-0091, ADR-0115)");
  if (auto added = application.add(engine::cli::command{
          .path_ = {"delivery", "install"},
          .help_ = "install the delivery chain's seven stage bundles and centurion-agent-call@2 for one repository, with their "
                   "placeholders filled in",
          .options_ =
              {{.name_ = "repository", .help_ = "the repository the chain works in (required; its real path, with a .git)"},
               {.name_ = "git", .help_ = "the git program (default: git on PATH)"},
               {.name_ = "check",
                .help_ = "a program a check may run, repeatable (default: /bin/sh and /usr/bin/make); a path without a comma"},
               {.name_ = "from",
                .help_ = "a plugin directory such as plugins/centurion (default: ../share/centurion/plugins/centurion "
                         "from this program's real path)"}},
          .handler_ = engine::commands::bind(base, globals, delivery_install)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  if (auto added = application.add(engine::cli::command{
          .path_        = {"delivery", "start"},
          .help_        = "start a run of an installed bundle with the delivery budget (24 h, 4096 attempts)",
          .positionals_ = {{.name_ = "bundle", .help_ = "name (published version) or name@version"}},
          .options_     = {{.name_ = "input", .help_ = "input JSON", .default_ = "{}"},
                           key,
                           {.name_ = "wait", .help_ = "wait until the run settles or reaches a gate", .flag_ = true},
                           {.name_ = "timeout", .help_ = "seconds to wait with --wait", .default_ = "600"},
                           {.name_ = "local",
                            .help_ = "start and evaluate in this process; refused while a daemon serves the database",
                            .flag_ = true},
                           {.name_ = "effects", .help_ = "what the run's effect log records, as JSON (as run start)"}},
          .handler_     = engine::commands::bind(base, globals, delivery_start)});
      !added) {
    return std::unexpected(std::move(added.error()));
  }
  auto added =
      application.add(engine::cli::command{.path_    = {"version"},
                                           .help_    = "print the versions this binary was built from",
                                           .handler_ = [](engine::cli::arguments const& /*args*/, engine::cli::streams& io) {
                                             io.out_ << std::format("centurion {}\n", version());
                                             io.out_ << std::format("centurion-engine {}\n",
                                                                    engine::version::to_string(engine::version::current));
                                             return 0;
                                           }});
  if (!added) {
    return std::unexpected(std::move(added.error()));
  }
  return application;
}

} // namespace centurion::cmd::centurion
