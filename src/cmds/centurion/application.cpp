/// @file
/// @brief The `centurion` commands: the handler table of the tree.
module centurion.cmd.centurion.application;

import std;
import centurion.host.workflow_folders;
import etcli;
import etcli.run;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.version;
import centurion.daemon;
#ifdef CENTURION_IMPULSOR_SESSION
import centurion.engine.store;
import centurion.host.colours_live;
import centurion.capabilities.live_terminal;
import centurion.host.session_run;
#endif

namespace centurion::cmd::centurion {

/// @cond implementation
auto terminal_list(engine::commands::context& invocation, terminal_list_arguments const& args) -> engine::commands::exit_code;
auto pool_run(engine::commands::context& invocation, pool_run_arguments const& args) -> engine::commands::exit_code;
auto terminal_attach(engine::commands::context& invocation, terminal_attach_arguments const& args) -> engine::commands::exit_code;
auto colours_inspect(engine::commands::context& invocation, colours_inspect_arguments const& args) -> engine::commands::exit_code;
auto colours_preflight(engine::commands::context& invocation, colours_preflight_arguments const& args)
    -> engine::commands::exit_code;
#ifdef CENTURION_IMPULSOR_SESSION
auto colours_run_reviewed(engine::commands::context& invocation, colours_run_reviewed_arguments const& args)
    -> engine::commands::exit_code;
#endif
/// @endcond

auto resolve_database(std::span<char const* const> argv) -> std::string {
  return daemon::resolve_database(argv);
}

auto select_database(std::span<char const* const> argv) -> std::expected<std::string, std::string> {
  return daemon::select_database(argv);
}

auto version() -> std::string_view {
  return CENTURION_VERSION;
}

namespace {

using engine::commands::exit_code;
namespace cmd = engine::commands;

// An option's value when it was given, else none.
template <typename Value> auto some(bool given, Value const& value) -> std::optional<Value> {
  return given ? std::optional<Value>{value} : std::nullopt;
}

// The values of a repeated option or a variadic positional, which the runner holds in storage of its own.
auto all(auto const& values) -> std::vector<std::string_view> {
  return std::vector<std::string_view>(values.begin(), values.end());
}

// `version`: the versions this binary was built from.
auto version_command(cmd::context& invocation) -> exit_code {
  invocation.out_ << std::format("centurion {}\n", version());
  invocation.out_ << std::format("centurion-engine {}\n", engine::version::to_string(engine::version::current));
  return exit_code::ok;
}

#ifdef CENTURION_IMPULSOR_SESSION
// `colours claude-print`, `colours codex-exec` and `colours codex-interactive`: one function for the three, over the client.
template <host::colours_live::client Selected>
auto colours_client(cmd::context& invocation, colours_run_arguments const& args) -> exit_code {
  using colours_client       = host::colours_live::client;
  constexpr auto interactive = Selected == colours_client::codex_interactive;
  constexpr auto codex       = Selected != colours_client::claude_print;
  auto           terminals   = std::shared_ptr<capabilities::live_terminal::registry>{};
  if (args.live_terminals_) {
    // This runtime owns the guest and all runs that can enter its dedicated registry.
    terminals = std::make_shared<capabilities::live_terminal::registry>([](std::string_view principal, std::string_view) {
      if (principal != host::session_run::principal_name) {
        return capabilities::live_terminal::access::denied;
      }
      return interactive ? capabilities::live_terminal::access::screen : capabilities::live_terminal::access::metadata;
    });
  }
  auto parallel = std::optional<std::array<std::string, 2>>{};
  if constexpr (interactive) {
    if (args.count_guest_.has_value() != args.green_guest_.has_value()) {
      invocation.err_ << "Supply both the count and green guest IDs for the three-way fan-out\n";
      return exit_code::usage;
    }
    if (args.count_guest_) {
      parallel = std::array{std::string{*args.count_guest_}, std::string{*args.green_guest_}};
    }
  }
  auto result = host::colours_live::run({.socket_          = std::string{args.socket_},
                                         .guest_           = std::string{args.guest_},
                                         .directory_       = std::string{args.evidence_},
                                         .terminals_       = std::move(terminals),
                                         .client_          = Selected,
                                         .parallel_guests_ = std::move(parallel),
                                         .all_tasks_       = codex && args.all_tasks_});
  if (!result) {
    invocation.err_ << result.error() << '\n';
    return exit_code::failure;
  }
  auto const completed = result->status_ == engine::store::run_status::completed;
  invocation.out_ << std::format("Colours run {} {}\n", result->id_, completed ? "completed" : "did not complete");
  return completed ? exit_code::ok : exit_code::failure;
}
#endif

// The handlers of the commands that read the store, and of `version`.
auto record_entries(cmd::session& host) {
  return std::tuple{
      etcli::on<"plan">(cmd::group(host, "plan")),
      etcli::on<"plan show">(cmd::handle(host, &plan_show,
                                         [](auto const& call) {
                                           return plan_show_arguments{
                                               .run_      = cmd::field<"run">(call),
                                               .revision_ = some(cmd::given<"--revision">(call), cmd::field<"--revision">(call))};
                                         })),
      etcli::on<"workspace">(cmd::group(host, "workspace")),
      etcli::on<"workspace history">(cmd::handle(host, &workspace_history,
                                                 [](auto const& call) {
                                                   return workspace_history_arguments{
                                                       .root_ = cmd::field<"root">(call),
                                                       .run_  = some(cmd::given<"--run">(call), cmd::field<"--run">(call))};
                                                 })),
      etcli::on<"turn">(cmd::group(host, "turn")),
      etcli::on<"turn progress">(
          cmd::handle(host, &turn_progress, [](auto const& call) { return root_argument{cmd::field<"root">(call)}; })),
      etcli::on<"pr">(cmd::group(host, "pr")),
      etcli::on<"pr show">(cmd::handle(host, &pr_show,
                                       [](auto const& call) {
                                         return writer_arguments{
                                             .run_    = cmd::field<"run">(call),
                                             .writer_ = some(cmd::given<"--writer">(call), cmd::field<"--writer">(call))};
                                       })),
      etcli::on<"request">(cmd::group(host, "request")),
      etcli::on<"request show">(cmd::handle(host, &request_show,
                                            [](auto const& call) {
                                              return writer_arguments{
                                                  .run_    = cmd::field<"run">(call),
                                                  .writer_ = some(cmd::given<"--writer">(call), cmd::field<"--writer">(call))};
                                            })),
      etcli::on<"review">(cmd::group(host, "review")),
      etcli::on<"review show">(cmd::handle(host, &review_show,
                                           [](auto const& call) {
                                             return review_show_arguments{
                                                 .run_    = cmd::field<"run">(call),
                                                 .writer_ = some(cmd::given<"--writer">(call), cmd::field<"--writer">(call)),
                                                 .round_  = some(cmd::given<"--round">(call), cmd::field<"--round">(call))};
                                           })),
      etcli::on<"recording">(cmd::group(host, "recording")),
      etcli::on<"recording export">(cmd::handle(host, &recording_export,
                                                [](auto const& call) {
                                                  return recording_export_arguments{
                                                      .run_ = cmd::field<"run">(call),
                                                      .out_ = some(cmd::given<"--out">(call), cmd::field<"--out">(call))};
                                                })),
      etcli::on<"version">(cmd::handle(host, &version_command)),
  };
}

// The handlers of `gate`, `steer`, `actor`, `annotate` and `spec`: the commands that act on a run or read its spec.
auto action_entries(cmd::session& host) {
  return std::tuple{
      etcli::on<"gate">(cmd::group(host, "gate")),
      etcli::on<"gate list">(cmd::handle(host, &gate_list,
                                         [](auto const& call) {
                                           return gate_list_arguments{.run_      = cmd::field<"run">(call),
                                                                      .recorded_ = cmd::field<"--recorded">(call)};
                                         })),
      etcli::on<"gate approve">(cmd::handle(host, &gate_approve,
                                            [](auto const& call) {
                                              return gate_answer_arguments{
                                                  .target_ = cmd::field<"target">(call),
                                                  .gate_   = some(cmd::given<"--gate">(call), cmd::field<"--gate">(call)),
                                                  .reason_ = some(cmd::given<"--note">(call), cmd::field<"--note">(call)),
                                                  .key_    = some(cmd::given<"--key">(call), cmd::field<"--key">(call)),
                                                  .local_  = cmd::field<"--local">(call)};
                                            })),
      etcli::on<"grant">(cmd::group(host, "grant")),
      etcli::on<"grant list">(cmd::handle(host, &grant_list)),
      etcli::on<"grant remove">(cmd::handle(
          host, &grant_remove,
          [](auto const& call) {
            return grant_remove_arguments{.label_    = some(!cmd::field<"label">(call).empty(), cmd::field<"label">(call)),
                                          .workflow_ = some(cmd::given<"--workflow">(call), cmd::field<"--workflow">(call))};
          })),
      etcli::on<"grant carry">(cmd::handle(host, &grant_carry,
                                           [](auto const& call) {
                                             return grant_carry_arguments{.from_ = cmd::field<"--from">(call),
                                                                          .to_   = cmd::field<"--to">(call)};
                                           })),
      etcli::on<"gate answer">(cmd::handle(host, &gate_answer,
                                           [](auto const& call) {
                                             return gate_answer_arguments{
                                                 .target_ = cmd::field<"target">(call),
                                                 .gate_   = some(cmd::given<"--gate">(call), cmd::field<"--gate">(call)),
                                                 .reason_ = std::nullopt,
                                                 .key_    = some(cmd::given<"--key">(call), cmd::field<"--key">(call)),
                                                 .local_  = cmd::field<"--local">(call),
                                                 .answer_ = cmd::field<"answer">(call)};
                                           })),
      etcli::on<"gate reject">(cmd::handle(host, &gate_reject,
                                           [](auto const& call) {
                                             return gate_answer_arguments{
                                                 .target_ = cmd::field<"target">(call),
                                                 .gate_   = some(cmd::given<"--gate">(call), cmd::field<"--gate">(call)),
                                                 .reason_ = some(cmd::given<"--reason">(call), cmd::field<"--reason">(call)),
                                                 .key_    = some(cmd::given<"--key">(call), cmd::field<"--key">(call)),
                                                 .local_  = cmd::field<"--local">(call)};
                                           })),
      etcli::on<"steer">(cmd::handle(host, &steer,
                                     [](auto const& call) {
                                       return steer_arguments{.run_  = cmd::field<"run">(call),
                                                              .note_ = cmd::field<"note">(call),
                                                              .key_  = some(cmd::given<"--key">(call), cmd::field<"--key">(call)),
                                                              .local_ = cmd::field<"--local">(call)};
                                     })),
      etcli::on<"actor">(cmd::group(host, "actor")),
      etcli::on<"actor list">(
          cmd::handle(host, &actor_list, [](auto const& call) { return actor_list_arguments{cmd::field<"--local">(call)}; })),
      etcli::on<"actor add">(cmd::handle(host, &actor_add,
                                         [](auto const& call) {
                                           return actor_add_arguments{
                                               .kind_ = cmd::field<"kind">(call).index_ == 0 ? "person" : "workflow",
                                               .name_ = cmd::field<"name">(call),
                                               .for_principal_ =
                                                   some(cmd::given<"--for-principal">(call), cmd::field<"--for-principal">(call)),
                                               .acts_for_ = some(cmd::given<"--acts-for">(call), cmd::field<"--acts-for">(call)),
                                               .bundle_   = some(cmd::given<"--bundle">(call), cmd::field<"--bundle">(call)),
                                               .key_      = some(cmd::given<"--key">(call), cmd::field<"--key">(call)),
                                               .local_    = cmd::field<"--local">(call)};
                                         })),
      etcli::on<"actor grant">(cmd::handle(host, &actor_grant,
                                           [](auto const& call) {
                                             return actor_change_arguments{
                                                 .name_    = cmd::field<"name">(call),
                                                 .actions_ = cmd::field<"actions">(call),
                                                 .kind_    = some(cmd::given<"--kind">(call), cmd::field<"--kind">(call)),
                                                 .key_     = some(cmd::given<"--key">(call), cmd::field<"--key">(call)),
                                                 .local_   = cmd::field<"--local">(call)};
                                           })),
      etcli::on<"actor revoke">(cmd::handle(host, &actor_revoke,
                                            [](auto const& call) {
                                              return actor_change_arguments{
                                                  .name_    = cmd::field<"name">(call),
                                                  .actions_ = cmd::field<"actions">(call),
                                                  .kind_    = some(cmd::given<"--kind">(call), cmd::field<"--kind">(call)),
                                                  .key_     = some(cmd::given<"--key">(call), cmd::field<"--key">(call)),
                                                  .local_   = cmd::field<"--local">(call)};
                                            })),
      etcli::on<"annotate">(cmd::group(host, "annotate")),
      etcli::on<"annotate show">(cmd::handle(
          host, &annotate_show,
          [](auto const& call) {
            return annotate_show_arguments{.run_       = cmd::field<"run">(call),
                                           .conductor_ = some(cmd::given<"--conductor">(call), cmd::field<"--conductor">(call))};
          })),
      etcli::on<"annotate add">(
          cmd::handle(host, &annotate_add,
                      [](auto const& call) {
                        constexpr auto kinds = std::array<std::string_view, 4>{"delete", "insert", "replace", "remark"};
                        return annotate_add_arguments{
                            .run_       = cmd::field<"run">(call),
                            .conductor_ = some(cmd::given<"--conductor">(call), cmd::field<"--conductor">(call)),
                            .kind_  = cmd::given<"--kind">(call) ? kinds[cmd::field<"--kind">(call).index_] : std::string_view{},
                            .lines_ = cmd::field<"--lines">(call),
                            .text_  = cmd::field<"--text">(call),
                            .with_  = some(cmd::given<"--with">(call), cmd::field<"--with">(call)),
                            .requirement_ = some(cmd::given<"--requirement">(call), cmd::field<"--requirement">(call))};
                      })),
      etcli::on<"annotate list">(
          cmd::handle(host, &annotate_list, [](auto const& call) { return run_argument{cmd::field<"run">(call)}; })),
      etcli::on<"annotate drop">(cmd::handle(host, &annotate_drop,
                                             [](auto const& call) {
                                               return annotate_drop_arguments{.run_ = cmd::field<"run">(call),
                                                                              .id_  = cmd::field<"id">(call)};
                                             })),
      etcli::on<"annotate history">(
          cmd::handle(host, &annotate_history, [](auto const& call) { return run_argument{cmd::field<"run">(call)}; })),
      etcli::on<"annotate send">(cmd::handle(host, &annotate_send,
                                             [](auto const& call) {
                                               return annotate_send_arguments{.run_   = cmd::field<"run">(call),
                                                                              .local_ = cmd::field<"--local">(call)};
                                             })),
      etcli::on<"spec">(cmd::group(host, "spec")),
      etcli::on<"spec ready">(cmd::handle(host, &spec_ready,
                                          [](auto const& call) {
                                            return spec_ready_arguments{
                                                .run_ = cmd::field<"run">(call),
                                                .conductor_ =
                                                    some(cmd::given<"--conductor">(call), cmd::field<"--conductor">(call)),
                                                .key_   = some(cmd::given<"--key">(call), cmd::field<"--key">(call)),
                                                .local_ = cmd::field<"--local">(call)};
                                          })),
  };
}

// The handlers of `delivery`, `eval`, `terminal` and `colours`, and of `run watch` and `run metrics`.
auto tool_entries(cmd::session& host) {
  return std::tuple{
      etcli::on<"run watch">(cmd::handle(host, &watch, [](auto const& call) { return run_argument{cmd::field<"run">(call)}; })),
      etcli::on<"run metrics">(
          cmd::handle(host, &run_metrics, [](auto const& call) { return run_argument{cmd::field<"run">(call)}; })),
      etcli::on<"workflow">(cmd::group(host, "workflow")),
      etcli::on<"workflow list">(cmd::handle(host, &workflow_list, [](auto const&) { return workflow_list_arguments{}; })),
      etcli::on<"workflow install">(
          cmd::handle(host, &workflow_install,
                      [](auto const& call) { return workflow_install_arguments{.names_ = all(cmd::field<"name">(call))}; })),
      etcli::on<"workflow rehearse">(cmd::handle(host, &workflow_rehearse,
                                                 [](auto const& call) {
                                                   return workflow_folder_arguments{.folder_ = cmd::field<"folder">(call),
                                                                                    .with_   = all(cmd::field<"--with">(call))};
                                                 })),
      etcli::on<"workflow digest">(
          cmd::handle(host, &workflow_digest,
                      [](auto const& call) { return workflow_digest_arguments{.folder_ = cmd::field<"folder">(call)}; })),
      etcli::on<"workflow changes">(
          cmd::handle(host, &workflow_changes, [](auto const&) { return workflow_changes_arguments{}; })),
      etcli::on<"workflow check">(cmd::handle(host, &workflow_check,
                                              [](auto const& call) {
                                                return workflow_check_arguments{.folders_    = all(cmd::field<"folder">(call)),
                                                                                .configured_ = cmd::field<"--configured">(call),
                                                                                .installed_  = cmd::field<"--installed">(call),
                                                                                .changes_ = some(cmd::given<"--changes">(call),
                                                                                                 cmd::field<"--changes">(call))};
                                              })),
      etcli::on<"workflow convert">(cmd::handle(host, &workflow_convert,
                                                [](auto const& call) {
                                                  return workflow_folder_arguments{.folder_ = cmd::field<"folder">(call),
                                                                                   .with_   = all(cmd::field<"--with">(call))};
                                                })),
      etcli::on<"delivery">(cmd::group(host, "delivery")),
      etcli::on<"delivery start">(cmd::handle(
          host, &delivery_start,
          [](auto const& call) {
            return delivery_start_arguments{.bundle_          = cmd::field<"bundle">(call),
                                            .input_           = cmd::field<"--input">(call),
                                            .key_             = some(cmd::given<"--key">(call), cmd::field<"--key">(call)),
                                            .wait_            = cmd::field<"--wait">(call),
                                            .timeout_seconds_ = cmd::field<"--timeout">(call),
                                            .local_           = cmd::field<"--local">(call),
                                            .effects_ = some(cmd::given<"--effects">(call), cmd::field<"--effects">(call)),
                                            .models_  = all(cmd::field<"--model">(call)),
                                            .resume_  = some(cmd::given<"--resume">(call), cmd::field<"--resume">(call))};
          })),
      etcli::on<"eval">(cmd::handle(
          host, &eval,
          [](auto const& call) {
            return eval_arguments{.live_           = cmd::field<"--live">(call),
                                  .update_         = cmd::field<"--update">(call),
                                  .models_         = all(cmd::field<"--model">(call)),
                                  .max_usd_        = some(cmd::given<"--max-usd">(call), cmd::field<"--max-usd">(call)),
                                  .concurrency_    = some(cmd::given<"--concurrency">(call), cmd::field<"--concurrency">(call)),
                                  .run_            = some(cmd::given<"--run">(call), cmd::field<"--run">(call)),
                                  .out_            = some(cmd::given<"--out">(call), cmd::field<"--out">(call)),
                                  .verbose_        = cmd::field<"--verbose">(call),
                                  .new_            = some(cmd::given<"--new">(call), cmd::field<"--new">(call)),
                                  .packages_       = all(cmd::field<"package">(call)),
                                  .allow_folders_  = all(cmd::field<"--allow-folder">(call)),
                                  .allow_programs_ = all(cmd::field<"--allow-program">(call))};
          })),
      etcli::on<"terminal">(cmd::group(host, "terminal")),
      etcli::on<"terminal list">(cmd::handle(host, &terminal_list,
                                             [](auto const& call) {
                                               return terminal_list_arguments{.target_ = some(!cmd::field<"target">(call).empty(),
                                                                                              cmd::field<"target">(call))};
                                             })),
      etcli::on<"terminal attach">(cmd::handle(
          host, &terminal_attach,
          [](auto const& call) {
            return terminal_attach_arguments{.target_  = cmd::field<"target">(call),
                                             .session_ = some(!cmd::field<"session">(call).empty(), cmd::field<"session">(call))};
          })),
      etcli::on<"colours">(cmd::group(host, "colours")),
      etcli::on<"colours inspect">(cmd::handle(
          host, &colours_inspect, [](auto const& call) { return colours_inspect_arguments{cmd::field<"evidence">(call)}; })),
      etcli::on<"colours preflight">(
          cmd::handle(host, &colours_preflight,
                      [](auto const& call) {
                        return colours_preflight_arguments{
                            .submission_ = cmd::field<"submission">(call),
                            .evidence_   = cmd::field<"evidence">(call),
                            .sha256_     = some(cmd::given<"--sha256">(call), cmd::field<"--sha256">(call)),
                            .profile_    = cmd::field<"--profile">(call).index_ == 0 ? "codex-interactive" : "codex-exec"};
                      })),
#ifdef CENTURION_IMPULSOR_SESSION
      etcli::on<"colours run-reviewed">(
          cmd::handle(host, &colours_run_reviewed,
                      [](auto const& call) {
                        return colours_run_reviewed_arguments{
                            .submission_ = cmd::field<"submission">(call),
                            .socket_     = cmd::field<"socket">(call),
                            .guest_      = cmd::field<"guest">(call),
                            .evidence_   = cmd::field<"evidence">(call),
                            .sha256_     = some(cmd::given<"--sha256">(call), cmd::field<"--sha256">(call)),
                            .profile_    = cmd::field<"--profile">(call).index_ == 0 ? "codex-interactive" : "codex-exec",
                            .estimated_cents_ =
                                some(cmd::given<"--estimated-cost-cents">(call), cmd::field<"--estimated-cost-cents">(call)),
                            .approved_cents_ =
                                some(cmd::given<"--approved-cost-cents">(call), cmd::field<"--approved-cost-cents">(call)),
                            .count_guest_ =
                                some(cmd::given<"--parallel-count-guest">(call), cmd::field<"--parallel-count-guest">(call)),
                            .green_guest_ =
                                some(cmd::given<"--parallel-green-guest">(call), cmd::field<"--parallel-green-guest">(call)),
                            .live_terminals_ = cmd::field<"--live-terminals">(call)};
                      })),
      etcli::on<"colours claude-print">(cmd::handle(host, &colours_client<host::colours_live::client::claude_print>,
                                                    [](auto const& call) {
                                                      return colours_run_arguments{.socket_   = cmd::field<"socket">(call),
                                                                                   .guest_    = cmd::field<"guest">(call),
                                                                                   .evidence_ = cmd::field<"evidence">(call),
                                                                                   .live_terminals_ =
                                                                                       cmd::field<"--live-terminals">(call),
                                                                                   .all_tasks_   = false,
                                                                                   .count_guest_ = std::nullopt,
                                                                                   .green_guest_ = std::nullopt};
                                                    })),
      etcli::on<"colours codex-exec">(cmd::handle(host, &colours_client<host::colours_live::client::codex_exec>,
                                                  [](auto const& call) {
                                                    return colours_run_arguments{.socket_   = cmd::field<"socket">(call),
                                                                                 .guest_    = cmd::field<"guest">(call),
                                                                                 .evidence_ = cmd::field<"evidence">(call),
                                                                                 .live_terminals_ =
                                                                                     cmd::field<"--live-terminals">(call),
                                                                                 .all_tasks_   = cmd::field<"--all-tasks">(call),
                                                                                 .count_guest_ = std::nullopt,
                                                                                 .green_guest_ = std::nullopt};
                                                  })),
      etcli::on<"colours codex-interactive">(cmd::handle(host, &colours_client<host::colours_live::client::codex_interactive>,
                                                         [](auto const& call) {
                                                           return colours_run_arguments{
                                                               .socket_         = cmd::field<"socket">(call),
                                                               .guest_          = cmd::field<"guest">(call),
                                                               .evidence_       = cmd::field<"evidence">(call),
                                                               .live_terminals_ = cmd::field<"--live-terminals">(call),
                                                               .all_tasks_      = cmd::field<"--all-tasks">(call),
                                                               .count_guest_ = some(cmd::given<"--parallel-count-guest">(call),
                                                                                    cmd::field<"--parallel-count-guest">(call)),
                                                               .green_guest_ = some(cmd::given<"--parallel-green-guest">(call),
                                                                                    cmd::field<"--parallel-green-guest">(call))};
                                                         })),
#endif
  };
}

// The engine's starts that run in this process set the machine's pools on the database, as a daemon does, so that a
// bundle that names one can start. Those that wait (`run start --wait` and `script run --wait`) run the database's work
// here until their run settles: each holds the work lock first, as `delivery start --wait` does, so it runs no other
// process's calls and no other process runs, then stops, its calls. The engine's command is called unchanged.
template <typename Arguments> struct holding_work {
  static inline cmd::exit_code (*command_)(cmd::context&, Arguments const&) = nullptr;
  static inline std::string_view holder_{};

  static auto run(cmd::context& invocation, Arguments const& arguments) -> cmd::exit_code {
    namespace handlers = engine::commands::handlers;
    if (arguments.wait_) {
      warn_waiting_in_holder(invocation);
    }
    if (handlers::through_daemon(invocation, arguments.local_)) {
      return command_(invocation, arguments);
    }
    // A daemon that serves the database refuses --local with its own message, before the lock is tried.
    if (auto refused = handlers::refuse_local(invocation, arguments.local_)) {
      return *refused;
    }
    invocation.options_.pools_ = daemon::configured_pools();
    if (!arguments.wait_) {
      return command_(invocation, arguments);
    }
    auto const work = daemon::work_lock::take(invocation.options_.database_.path_, holder_);
    if (!work) {
      return handlers::fail(invocation, work.error());
    }
    return command_(invocation, arguments);
  }
};

// Puts `holding_work` in front of a command bound with its values.
template <typename Arguments, typename Reader>
auto hold(cmd::reading_handler<Arguments, Reader>& handler, std::string_view holder) -> void {
  holding_work<Arguments>::command_ = handler.run_;
  holding_work<Arguments>::holder_  = holder;
  handler.run_                      = &holding_work<Arguments>::run;
}

// `run start` of a prefixed name installs the workflow from its folder first; the engine's command is then called unchanged,
// so a repeat with the same `--key` is the same request.
template <typename Arguments> struct loading_workflow {
  static inline cmd::exit_code (*command_)(cmd::context&, Arguments const&) = nullptr;

  static auto run(cmd::context& invocation, Arguments const& arguments) -> cmd::exit_code {
    namespace handlers = engine::commands::handlers;
    if (arguments.bundle_.contains('/')) {
      // A start the daemon's presence refuses installs nothing.
      if (auto refused = handlers::refuse_local(invocation, arguments.local_)) {
        return *refused;
      }
      if (auto refused = load_named_workflow(invocation, arguments.bundle_)) {
        return *refused;
      }
    }
    return command_(invocation, arguments);
  }
};

// `run start` of a run that waits at its start for an approval says what to type.
template <typename Arguments> struct telling_held {
  static inline cmd::exit_code (*command_)(cmd::context&, Arguments const&) = nullptr;

  static auto run(cmd::context& invocation, Arguments const& arguments) -> cmd::exit_code {
    auto const code = command_(invocation, arguments);
    // A start that was refused made no run to say this of.
    if (code != cmd::exit_code::failure && code != cmd::exit_code::usage) {
      say_held_starts(invocation);
    }
    return code;
  }
};

// `script check` of a file that a bundle names as a step of its own reads it as one: a step is no workflow, and the
// engine's command would evaluate it as one.
template <typename Arguments> struct reading_step {
  static inline cmd::exit_code (*command_)(cmd::context&, Arguments const&) = nullptr;

  static auto run(cmd::context& invocation, Arguments const& arguments) -> cmd::exit_code {
    if (auto const checked = check_step_file(invocation, arguments.file_)) {
      return *checked;
    }
    return command_(invocation, arguments);
  }
};

// @p entries with `reading_step` in front of `script check`.
auto read_steps(auto entries) {
  std::apply(
      [](auto&... entry) {
        (
            []<typename Entry>(Entry& each) {
              if constexpr (std::remove_cvref_t<Entry>::path() == std::string_view{"script check"}) {
                []<typename Arguments, typename Reader>(cmd::reading_handler<Arguments, Reader>& handler) {
                  reading_step<Arguments>::command_ = handler.run_;
                  handler.run_                      = &reading_step<Arguments>::run;
                }(each.handler_);
              }
            }(entry),
            ...);
      },
      entries);
  return entries;
}

// Puts `loading_workflow` in front of `run start`, and `telling_held` behind it.
template <typename Arguments, typename Reader> auto load_first(cmd::reading_handler<Arguments, Reader>& handler) -> void {
  loading_workflow<Arguments>::command_ = handler.run_;
  telling_held<Arguments>::command_     = &loading_workflow<Arguments>::run;
  handler.run_                          = &telling_held<Arguments>::run;
}

auto load_on_start(auto entries) {
  std::apply(
      [](auto&... entry) {
        (
            [](auto& each) {
              if constexpr (std::remove_cvref_t<decltype(each)>::path() == std::string_view{"run start"}) {
                load_first(each.handler_);
              }
            }(entry),
            ...);
      },
      entries);
  return entries;
}

// `bundle install`'s plain lines, and a note for a bundle that keeps another copy of the host's modules. The engine's
// command says so only as JSON, so it is run that way and its report is printed here.
template <typename Arguments>
auto install_with_notes(cmd::context& invocation, Arguments const& arguments,
                        cmd::exit_code (*install)(cmd::context&, Arguments const&)) -> cmd::exit_code {
  if (invocation.json_) {
    return install(invocation, arguments);
  }
  auto       report   = std::ostringstream{};
  auto       inner    = cmd::context{.options_   = invocation.options_,
                                     .principal_ = invocation.principal_,
                                     .json_      = true,
                                     .out_       = report,
                                     .err_       = invocation.err_,
                                     .daemon_    = invocation.daemon_,
                                     .failure_   = {}};
  auto const code     = install(inner, arguments);
  invocation.failure_ = inner.failure_;
  auto const document = engine::json::document::parse(report.str());
  if (!document) {
    invocation.out_ << report.str();
    return code;
  }
  auto const bundles = document->root().get_array();
  if (!bundles) {
    invocation.out_ << report.str();
    return code;
  }
  auto host = engine::commands::handlers::open_runtime(invocation);
  for (auto const bundle : *bundles) {
    auto const text = [&](std::string_view key) {
      return bundle.at_key(key)
          .and_then([](engine::json::value value) { return value.template get<std::string_view>(); })
          .value_or("");
    };
    auto const flag = [&](std::string_view key) {
      return bundle.at_key(key).and_then([](engine::json::value value) { return value.template get<bool>(); }).value_or(false);
    };
    invocation.out_ << std::format("{} {} ({})\n", flag("reinstalled") ? "unchanged" : "installed", text("bundle"),
                                   text("source_sha256").substr(0, 12));
    if (host && flag("kept_host_modules")) {
      if (auto const note = host::workflow_folders::kept_modules_note(*host, text("bundle")); !note.empty()) {
        invocation.out_ << note << '\n';
      }
    }
  }
  return code;
}

// `bundle install` refuses a bundle whose manifest still holds the converter's placeholders.
template <typename Arguments> struct filled_first {
  static inline cmd::exit_code (*command_)(cmd::context&, Arguments const&) = nullptr;

  static auto run(cmd::context& invocation, Arguments const& arguments) -> cmd::exit_code {
    if (auto const unfilled = host::workflow_folders::install_problem(arguments.path_)) {
      return engine::commands::handlers::fail(invocation, *unfilled);
    }
    return install_with_notes(invocation, arguments, command_);
  }
};

auto check_on_install(auto entries) {
  std::apply(
      [](auto&... entry) {
        (
            [](auto& each) {
              if constexpr (std::remove_cvref_t<decltype(each)>::path() == std::string_view{"bundle install"}) {
                [&]<typename Arguments, typename Reader>(cmd::reading_handler<Arguments, Reader>& handler) {
                  filled_first<Arguments>::command_ = handler.run_;
                  handler.run_                      = &filled_first<Arguments>::run;
                }(each.handler_);
              }
            }(entry),
            ...);
      },
      entries);
  return entries;
}

// The paths of the engine's starts that may wait, and what each names itself in the work lock.
struct run_start_path {
  static constexpr std::string_view path_   = "run start";
  static constexpr std::string_view holder_ = "centurion run start --wait, in-process";
};
struct script_run_path {
  static constexpr std::string_view path_   = "script run";
  static constexpr std::string_view holder_ = "centurion script run --wait, in-process";
};

// @p entries with `holding_work` in front of the command of the entry named `Path::path_`.
template <typename Path> auto hold_work(auto entries) {
  std::apply(
      [](auto&... entry) {
        (
            [](auto& each) {
              if constexpr (std::remove_cvref_t<decltype(each)>::path() == Path::path_) {
                hold(each.handler_, Path::holder_);
              }
            }(entry),
            ...);
      },
      entries);
  return entries;
}

// An engine command that only reads opens the database as `daemon::opening` says. @p Entry keeps one of these a command.
template <typename Entry, typename... Arguments> struct opening_read_only {
  static inline cmd::exit_code (*command_)(cmd::context&, Arguments...) = nullptr;

  static auto run(cmd::context& invocation, Arguments... arguments) -> cmd::exit_code {
    invocation.options_ = daemon::opening(std::move(invocation.options_));
    auto const code     = command_(invocation, arguments...);
    if (code != cmd::exit_code::ok) {
      if (auto const said = daemon::older_refusal(invocation.options_.database_.path_)) {
        invocation.failure_ = "error: " + *said;
      }
    }
    return code;
  }
};

template <typename Entry, typename... Arguments> auto put_in_front(cmd::exit_code (*&run)(cmd::context&, Arguments...)) -> void {
  opening_read_only<Entry, Arguments...>::command_ = run;
  run                                              = &opening_read_only<Entry, Arguments...>::run;
}

// @p entries with `opening_read_only` in front of each that only reads. `run watch` opens nothing: it needs the daemon.
auto read_only(auto entries) {
  std::apply(
      [](auto&... entry) {
        (
            []<typename Entry>(Entry& each) {
              if constexpr (requires { put_in_front<Entry>(each.handler_.run_); }) {
                auto const path = std::string_view{Entry::path()};
                auto const uses = daemon::command_uses();
                auto const use  = std::ranges::find(uses, path, &daemon::command_use::command_);
                if (use != uses.end() && use->use_ == daemon::database_use::reads && path != "run watch") {
                  put_in_front<Entry>(each.handler_.run_);
                }
              }
            }(entry),
            ...);
      },
      entries);
  return entries;
}

// Whether the command line names `--daemon` itself.
auto names_daemon(std::span<char const* const> argv) -> bool {
  for (std::size_t index = 1; index < argv.size(); ++index) {
    auto const word = std::string_view{argv[index]};
    if (word == "--") {
      break;
    }
    if (word == "--daemon" || word.starts_with("--daemon=")) {
      return true;
    }
  }
  return false;
}

// Takes the command line of `pool run` off @p words: what follows `--` is run as it is, and the tree never sees it.
auto cut_command(std::vector<char const*>& words) -> std::vector<std::string> {
  auto index = std::size_t{1};
  while (index < words.size()) {
    auto const word = std::string_view{words[index]};
    if (word == "--database" || word == "--principal" || word == "--daemon" || word == "--daemon-wait") {
      index += 2;
    } else if (word.starts_with("--") && word != "--") {
      ++index;
    } else {
      break;
    }
  }
  if (index + 1 >= words.size() || std::string_view{words[index]} != "pool" || std::string_view{words[index + 1]} != "run") {
    return {};
  }
  auto const dashes = std::ranges::find(words.begin() + static_cast<std::ptrdiff_t>(index), words.end(), std::string_view{"--"},
                                        [](char const* word) { return std::string_view{word}; });
  if (dashes == words.end()) {
    return {};
  }
  auto command = std::vector<std::string>(dashes + 1, words.end());
  words.erase(dashes, words.end());
  return command;
}

auto database_entries(cmd::session& host) {
  return std::tuple{
      etcli::on<"db backup">(cmd::handle(host, &database_backup,
                                         [](auto const& call) {
                                           return database_backup_arguments{.serve_ = some(cmd::given<"--serve-lock-fd">(call),
                                                                                           cmd::field<"--serve-lock-fd">(call)),
                                                                            .work_  = some(cmd::given<"--work-lock-fd">(call),
                                                                                           cmd::field<"--work-lock-fd">(call))};
                                         })),
      etcli::on<"db restore">(cmd::handle(host, &database_restore,
                                          [](auto const& call) {
                                            return database_restore_arguments{.from_   = cmd::field<"--from">(call),
                                                                              .yes_    = cmd::field<"--yes">(call),
                                                                              .check_  = cmd::field<"--check">(call),
                                                                              .status_ = cmd::field<"--status">(call),
                                                                              .serve_ = some(cmd::given<"--serve-lock-fd">(call),
                                                                                             cmd::field<"--serve-lock-fd">(call)),
                                                                              .work_  = some(cmd::given<"--work-lock-fd">(call),
                                                                                             cmd::field<"--work-lock-fd">(call))};
                                          })),
      etcli::on<"db rejoin">(cmd::handle(host, &database_rejoin,
                                         [](auto const& call) {
                                           return database_rejoin_arguments{.check_ = cmd::field<"--check">(call),
                                                                            .serve_ = some(cmd::given<"--serve-lock-fd">(call),
                                                                                           cmd::field<"--serve-lock-fd">(call)),
                                                                            .work_  = some(cmd::given<"--work-lock-fd">(call),
                                                                                           cmd::field<"--work-lock-fd">(call))};
                                         })),
  };
}

auto pool_run_entry(cmd::session& host, std::vector<std::string> const& command, int& status) {
  return std::tuple{etcli::on<"pool run">(cmd::handle(host, &pool_run, [&command, &status](auto const& call) {
    return pool_run_arguments{.pool_    = some(cmd::given<"--pool">(call), cmd::field<"--pool">(call)),
                              .slots_   = cmd::field<"--slots">(call),
                              .command_ = &command,
                              .status_  = &status};
  }))};
}

// The engine's messages about another process's daemon (a database nothing migrates while it serves, a daemon too old to
// ask) name the command that stops it without its program; here it is this one. A message reaches the stream in one piece.
class named_command : public std::streambuf {
  std::ostream& _to;

  auto xsputn(char const* text, std::streamsize count) -> std::streamsize override {
    auto piece = std::string{text, static_cast<std::size_t>(count)};
    for (auto const unnamed :
         {std::string_view{"stop it (serve stop --database "}, std::string_view{"`serve stop --database "}}) {
      if (auto const at = piece.find(unnamed); at != std::string::npos) {
        piece.insert(at + unnamed.find("serve"), "centurion ");
      }
    }
    _to << piece;
    return count;
  }

  auto overflow(int_type value) -> int_type override {
    if (!traits_type::eq_int_type(value, traits_type::eof())) {
      _to.put(traits_type::to_char_type(value));
    }
    return traits_type::not_eof(value);
  }

  auto sync() -> int override {
    _to.flush();
    return 0;
  }

public:
  explicit named_command(std::ostream& to) : _to(to) {
  }
};

} // namespace

application::application(engine::runtime::runtime_options base, engine::commands::daemon_mode mode)
    : _base(std::move(base)), _mode(mode) {
}

auto application::run(std::span<char const* const> argv, std::ostream& out, std::ostream& err) const -> int {
  auto const words_of = daemon::command_of<tree>(argv);
  auto const held     = daemon::hold_database(argv, words_of); // kept until the command has ended
  if (!held) {
    err << held.error() << '\n';
    return 1;
  }
  if (auto const refused = daemon::refused_beside_restore<tree>(argv)) {
    err << *refused << '\n';
    return 1;
  }
  if (auto const refused = daemon::other_store_refusal(argv, words_of)) {
    err << refused->words_ << '\n';
    return static_cast<int>(refused->usage_ ? engine::commands::exit_code::usage : engine::commands::exit_code::failure);
  }
  if (auto const failed = daemon::record_of(argv, words_of)) {
    err << *failed << '\n';
    return 1;
  }
  auto const reads  = daemon::reading_scope{argv, words_of};
  auto const absent = daemon::database_absent(argv);
  auto       naming = named_command{err};
  auto       errors = std::ostream{&naming};
  errors.setf(std::ios::unitbuf);
  auto       host      = cmd::session{_base, out, errors, daemon::daemon_defaults()};
  auto const lookup    = daemon::environment{argv};
  auto       options   = host.run_options();
  options.environment_ = lookup;
  // The tree's `--daemon` default is `auto`, the binary's. An embedding that chose another mode, such as a
  // test that must never start a daemon, gives it as the first option, unless the command line names `--daemon` itself.
  auto words = std::vector<char const*>(argv.begin(), argv.end());
  if (_mode != cmd::daemon_mode::automatic && !words.empty() && !names_daemon(argv)) {
    words.insert(words.begin() + 1, {"--daemon", cmd::daemon_mode_name(_mode).data()});
  }
  auto const command = cut_command(words);
  auto       status  = -1; // the status of `pool run`'s command line, which is not one of the commands' exit codes
  // Every command goes through `read_only`, which leaves alone those that do more than read: a group added here cannot
  // be missed.
  auto const table = cmd::handlers_of<tree>(read_only(std::tuple_cat(
      cmd::pool_entries(host), pool_run_entry(host, command, status), database_entries(host),
      std::tuple{etcli::on<"">(cmd::group(host))}, cmd::db_entries(host), check_on_install(cmd::bundle_entries(host)),
      read_steps(hold_work<script_run_path>(cmd::script_entries(host))), cmd::definition_entries(host),
      load_on_start(hold_work<run_start_path>(cmd::run_entries(host))), cmd::interaction_entries(host),
      daemon::serve_handlers(host), tool_entries(host), action_entries(host), record_entries(host))));
  auto const code =
      etcli::run(tree, table, etcli::borrowed_arguments::from_process(static_cast<int>(words.size()), words.data()), options);
  // A command that made the database: a reader writes its version only then.
  if (absent) {
    if (auto const failed = daemon::record_made(argv, words_of)) {
      err << *failed << '\n';
    }
  }
  return status >= 0 ? status : code;
}

auto make_application(engine::runtime::runtime_options const& base, engine::commands::daemon_mode mode)
    -> std::expected<application, std::string> {
  return application{base, mode};
}

} // namespace centurion::cmd::centurion
