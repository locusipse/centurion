/**
 * @file
 * @brief Implements CLI argument dispatch and transport selection.
 *
 * Parsed commands are routed to loopback TCP or configured gRPC ingress adapters, while interactive commands are
 * handed to the REPL or TUI; the CLI never executes daemon work locally.
 * @see centurion.cli
 * @see ingress.hpp
 */
module;

#include "console_ingress.hpp"
#include "grpc_ingress.hpp"
#include "ingress.hpp"
#include "tcp_ingress.hpp"

#include <csignal>
#include <cstdlib>
#include <unistd.h>

module centurion.cli;

import etc.argpcli;
import centurion.cli.repl;
import centurion.cli.tui_runtime;
import centurion.config;
import centurion.crypto;
import std;

namespace centurion::cli {
namespace {

auto use_grpc(std::optional<std::filesystem::path> config_directory) -> std::expected<bool, ingress_error> {
  auto layout = config::resolve_paths(std::move(config_directory));
  if (!layout) {
    return std::unexpected(
        ingress_error{.code_ = ingress_error_code::invalid_argument, .message_ = std::string(layout.error().message())});
  }
  auto settings = config::load_client_settings(*layout);
  if (!settings) {
    return std::unexpected(
        ingress_error{.code_ = ingress_error_code::invalid_argument, .message_ = std::string(settings.error().message())});
  }
  return settings->transport_ != config::client_transport::loopback;
}

// This remains the redirected no-argument and unknown-verb byte contract.
// Interactive terminals select the TUI before reaching this parser so existing
// automation diagnostics and input-consumption behavior remain unchanged.
constexpr std::string_view usage_line      = "usage: centurion run <start|show|watch> [--config-dir <path>] [flags]";
constexpr std::string_view repl_usage_line = "usage: centurion repl [--config-dir <path>] [--session <id>]";
constexpr std::string_view tui_usage_line  = "usage: centurion tui [--config-dir <path>] [--session <id>]";

// The int-valued exit-code mapping lives in ingress.{hpp,cpp} as the
// exported, documented `exit_code_for(ingress_error_code)` function — the single
// canonical table for the CLI exit-code contract. Every error path in this
// file, including the usage/parse failures below, funnels through that one
// table rather than hardcoding an exit code locally.

// SIGINT handling for `run watch` (Decision: "SIGINT during watch: request
// the follow stop source, drain promptly, exit cleanly"). Two paths reach the
// same follow-loop stop, and they are deliberately separate:
//
//   * Real SIGINT (interactive Ctrl-C). Mirrors the daemon's
//     `handle_shutdown_signal` convention: the OS handler is async-signal-safe
//     and may only set a signal-safe flag; a short-interval watcher thread
//     observes the flag and requests the follow loop's std::stop_source. A
//     signal handler cannot take a lock, so this path cannot use the mutex
//     below and must go through the flag. In tests the flag is written solely
//     by the (unraised) handler and read solely by the watcher, so it is never
//     touched by two threads at once.
//   * Test-driven stop (`request_watch_stop()`, exported). Tests simulate
//     SIGINT without raising a real signal in-process. This path does NOT poke
//     the signal-safe flag — doing so raced the watcher thread's read of it on
//     a non-atomic object. Instead it requests the active follow loop's
//     std::stop_source directly, under `active_watch_mutex`. `dispatch`'s
//     `run watch` case publishes and then clears that source with ordered
//     registration/deregistration (see `active_watch_registration`), so a
//     concurrent `request_watch_stop()` can never dereference freed state.
volatile std::sig_atomic_t watch_interrupt_requested = 0;

extern "C" auto handle_watch_interrupt(int) -> void {
  watch_interrupt_requested = 1;
}

// The in-flight `run watch` follow loop's stop source, published for the whole
// duration of one dispatch and guarded by `active_watch_mutex`. `nullptr` when
// no `run watch` is following. `request_watch_stop()` requests it under the
// lock; the ordered registration below clears it before the source is
// destroyed, so the pointer is never dangling while the lock is held.
std::mutex        active_watch_mutex;
std::stop_source* active_watch_stop = nullptr; // guarded by active_watch_mutex

// RAII publisher for the active follow loop's stop source. Constructed after
// the stop source and before the watcher thread in `dispatch`, so its
// destructor (which clears the published pointer under the mutex) runs after
// the watcher thread has joined and before the stop source is destroyed.
struct active_watch_registration {
  explicit active_watch_registration(std::stop_source& source) {
    const std::lock_guard guard(active_watch_mutex);
    active_watch_stop = &source;
  }
  ~active_watch_registration() {
    const std::lock_guard guard(active_watch_mutex);
    active_watch_stop = nullptr;
  }
  active_watch_registration(const active_watch_registration&)                    = delete;
  active_watch_registration(active_watch_registration&&)                         = delete;
  auto operator=(const active_watch_registration&) -> active_watch_registration& = delete;
  auto operator=(active_watch_registration&&) -> active_watch_registration&      = delete;
};

namespace acli = etc::argpcli;

// The whole CLI grammar as one consteval argpcli declaration (ADR-0028).
// `--config-dir` is declared once on the root and inherited by every leaf;
// its occurrences are recorded under the root regardless of position.
constexpr acli::capacities cli_capacities{.max_text_ = 96, .max_nodes_ = 16};
using ccli = acli::declaration_profile<cli_capacities>;

constexpr auto cli_tree = ccli::cmd({
    .name_    = "centurion",
    .summary_ = "centurion workflow agent runner CLI",
    .options_ = ccli::options(ccli::opt({.long_name_   = "--config-dir",
                                         .description_ = "override ~/.centurion for endpoint/token discovery",
                                         .value_       = acli::value_kind::text})),
    .cmds_    = ccli::cmds(
        ccli::cmd({.name_    = "repl",
                   .summary_ = "interactive line-oriented console",
                   .options_ = ccli::options(ccli::opt({.long_name_   = "--session",
                                                        .description_ = "resume an explicit console session",
                                                        .value_       = acli::value_kind::text}))}),
        ccli::cmd({.name_    = "tui",
                   .summary_ = "interactive terminal UI",
                   .options_ = ccli::options(ccli::opt({.long_name_   = "--session",
                                                        .description_ = "resume an explicit console session",
                                                        .value_       = acli::value_kind::text}))}),
        ccli::cmd({.name_    = "workspace",
                   .summary_ = "manage registered workspaces",
                   .cmds_    = ccli::cmds(
                       ccli::cmd({.name_ = "list", .summary_ = "list registered workspaces"}),
                       ccli::cmd({.name_    = "select",
                                  .summary_ = "bind a console session to a workspace revision",
                                  .options_ = ccli::options(ccli::opt({.long_name_   = "--session",
                                                                       .description_ = "console session identity",
                                                                       .value_       = acli::value_kind::text,
                                                                       .required_    = true}),
                                                            ccli::opt({.long_name_   = "--id",
                                                                       .description_ = "workspace identity",
                                                                       .value_       = acli::value_kind::text,
                                                                       .required_    = true}),
                                                            ccli::opt({.long_name_   = "--revision",
                                                                       .description_ = "expected workspace revision",
                                                                       .value_       = acli::value_kind::unsigned_integer,
                                                                       .required_    = true,
                                                                       .minimum_     = 1}))}),
                       ccli::cmd({.name_    = "register",
                                  .summary_ = "register a workspace root",
                                  .options_ = ccli::options(
                                      ccli::opt({.long_name_   = "--mode",
                                                 .description_ = "registration authority mode (host-native|installed-stack)",
                                                 .value_       = acli::value_kind::text,
                                                 .required_    = true}),
                                      ccli::opt({.long_name_   = "--path",
                                                 .description_ = "host-native workspace root",
                                                 .value_       = acli::value_kind::text,
                                                 .required_    = true}),
                                      ccli::opt({.long_name_   = "--name",
                                                 .description_ = "optional safe display name",
                                                 .value_       = acli::value_kind::text}),
                                      ccli::opt({.long_name_   = "--daemon-path",
                                                 .description_ = "stack-authority daemon mount target",
                                                 .value_       = acli::value_kind::text}),
                                      ccli::opt({.long_name_   = "--id",
                                                 .description_ = "stack-authority workspace identity",
                                                 .value_       = acli::value_kind::text}),
                                      ccli::opt({.long_name_   = "--request-id",
                                                 .description_ = "durable request identity",
                                                 .value_       = acli::value_kind::text}))}),
                       ccli::cmd({.name_    = "unregister",
                                  .summary_ = "unregister a workspace",
                                  .options_ = ccli::options(
                                      ccli::opt({.long_name_   = "--mode",
                                                 .description_ = "registration authority mode (host-native|installed-stack)",
                                                 .value_       = acli::value_kind::text,
                                                 .required_    = true}),
                                      ccli::opt({.long_name_   = "--id",
                                                 .description_ = "workspace identity",
                                                 .value_       = acli::value_kind::text,
                                                 .required_    = true}),
                                      ccli::opt({.long_name_   = "--revision",
                                                 .description_ = "expected workspace revision",
                                                 .value_       = acli::value_kind::unsigned_integer,
                                                 .required_    = true,
                                                 .minimum_     = 1}),
                                      ccli::opt({.long_name_   = "--request-id",
                                                 .description_ = "durable request identity",
                                                 .value_       = acli::value_kind::text}))}))}),
        ccli::cmd(
            {.name_    = "run",
             .summary_ = "start and observe workflow runs",
             .cmds_    = ccli::cmds(
                 ccli::cmd({.name_    = "start",
                            .summary_ = "start a workflow run",
                            .options_ =
                                ccli::options(ccli::opt({.long_name_   = "--definition",
                                                         .description_ = "workflow definition id (empty selects the builtin)",
                                                         .value_       = acli::value_kind::text}),
                                              ccli::opt({.long_name_   = "--input",
                                                         .description_ = "canonical JSON object input",
                                                         .value_       = acli::value_kind::text}),
                                              ccli::opt({.long_name_   = "--request-id",
                                                         .description_ = "UUIDv7 idempotency key",
                                                         .value_       = acli::value_kind::text}))}),
                 ccli::cmd({.name_        = "show",
                            .summary_     = "show one run",
                            .positionals_ = ccli::positionals(ccli::pos(
                                {.name_ = "run-id", .description_ = "run to inspect", .value_ = acli::value_kind::text}))}),
                 ccli::cmd({.name_        = "executions",
                            .summary_     = "list one run's supervised launches",
                            .positionals_ = ccli::positionals(ccli::pos(
                                {.name_ = "run-id", .description_ = "run to inspect", .value_ = acli::value_kind::text}))}),
                 ccli::cmd({.name_        = "watch",
                            .summary_     = "follow one run's events",
                            .options_     = ccli::options(ccli::opt({.long_name_   = "--after",
                                                                     .description_ = "exclusive replay cursor sequence",
                                                                     .value_       = acli::value_kind::unsigned_integer})),
                            .positionals_ = ccli::positionals(ccli::pos(
                                {.name_ = "run-id", .description_ = "run to follow", .value_ = acli::value_kind::text}))}))})),
});
static_assert(!acli::overflowed(cli_tree));

constexpr auto repl_index           = acli::find_command<cli_tree>("repl");
constexpr auto tui_index            = acli::find_command<cli_tree>("tui");
constexpr auto workspace_index      = acli::find_command<cli_tree>("workspace");
constexpr auto ws_list_index        = acli::find_command<cli_tree>("workspace", "list");
constexpr auto ws_select_index      = acli::find_command<cli_tree>("workspace", "select");
constexpr auto ws_register_index    = acli::find_command<cli_tree>("workspace", "register");
constexpr auto ws_unregister_index  = acli::find_command<cli_tree>("workspace", "unregister");
constexpr auto run_index            = acli::find_command<cli_tree>("run");
constexpr auto run_start_index      = acli::find_command<cli_tree>("run", "start");
constexpr auto run_show_index       = acli::find_command<cli_tree>("run", "show");
constexpr auto run_executions_index = acli::find_command<cli_tree>("run", "executions");
constexpr auto run_watch_index      = acli::find_command<cli_tree>("run", "watch");

// Whether the tokens select a verb rather than the bare root.
//
// A leading `--` flag no longer implies a bare invocation: a global option
// declared on the root may be written on either side of the verb, so
// `centurion --config-dir X run show ID` is a `run show` invocation. The
// grammar is asked directly rather than scanning for a verb-shaped token,
// because only the grammar knows which options consume the next token —
// `--config-dir run` names a directory, and must not read as the `run` verb.
//
// A parse failure counts as "no verb", which preserves the historical reading
// of root-level flags the TUI declares but the root does not (`--session`);
// those still open the TUI, and a genuinely malformed invocation reports its
// diagnostic from the TUI path exactly as before.
auto selects_a_verb(std::span<const std::string_view> arguments) -> bool {
  const auto state = acli::parse<cli_tree>(acli::borrowed_arguments::from_arguments(arguments));
  return !state.failed() && state.command_index() != 0;
}

} // namespace

auto request_watch_stop() -> void {
  // Request the in-flight follow loop's stop source directly under the mutex
  // rather than poking the signal-safe flag (which the watcher thread reads
  // concurrently on a non-atomic object). A call while no `run watch` is in
  // flight finds a null source and has no observable effect.
  const std::lock_guard guard(active_watch_mutex);
  if (active_watch_stop != nullptr) {
    active_watch_stop->request_stop();
  }
}

auto parse_arguments(std::span<const std::string_view> arguments) -> std::expected<parsed_command, std::string> {
  if (arguments.size() == 2U && arguments[1] == "--centurion-install-probe") {
    if (arguments.front() == "repl") {
      return std::unexpected(std::string(repl_usage_line));
    }
    if (arguments.front() == "tui") {
      return std::unexpected(std::string(tui_usage_line));
    }
  }

  // Preserved byte contract (see usage_line above): no arguments, an unknown
  // verb, and a bare `run` answer with the exact pre-REPL usage diagnostic.
  // Everything else is the argpcli grammar's own diagnostics and help.
  constexpr std::array known_verbs{std::string_view("repl"), std::string_view("tui"), std::string_view("workspace"),
                                   std::string_view("run")};
  if (arguments.empty() || (!arguments.front().starts_with('-') && !std::ranges::contains(known_verbs, arguments.front())) ||
      (arguments.front() == "run" && arguments.size() == 1U)) {
    return std::unexpected(std::string(usage_line));
  }

  parsed_command result{};

  const auto state = acli::parse<cli_tree>(acli::borrowed_arguments::from_arguments(arguments));
  if (state.help_requested()) {
    parsed_command help{};
    help.help_text_ = std::string(acli::help_for<cli_tree>(state.command_index()));
    return help;
  }
  if (state.failed()) {
    return std::unexpected(acli::describe<cli_tree>(state.error()));
  }

  // A bare group command has no runnable meaning; answer with its help page,
  // matching the old require_subcommand() rejection (exit code 2).
  const auto command = state.command_index();
  if (command == 0 || command == workspace_index || command == run_index) {
    return std::unexpected(std::string(acli::help_for<cli_tree>(command)));
  }

  const auto occurrences = state.options().occurrences();

  // One option's staged value under its declaring command, or the rendered
  // conversion failure. Text values borrow the caller's argument storage and
  // are copied into `result`'s owned fields below.
  std::optional<std::string> action_failure;
  const auto                 staged = [&occurrences, &action_failure]<std::size_t Command, std::size_t Option>() {
    auto applied = acli::apply_option_action<cli_tree, Command, Option>(occurrences);
    if (!applied && !action_failure) {
      action_failure = acli::describe<cli_tree>(applied.error());
    }
    return applied;
  };

  // `--config-dir` is inherited: occurrences live on the root (command 0).
  if (const auto config_dir = staged.template operator()<0, 0>(); config_dir && config_dir->present()) {
    result.config_directory_override_ = std::filesystem::path(std::string(config_dir->value()));
  }

  switch (command) {
  case repl_index: {
    result.command_ = subcommand::repl;
    if (const auto session = staged.template operator()<repl_index, 0>(); session && session->present()) {
      result.repl_session_id_ = std::string(session->value());
    }
    break;
  }
  case tui_index: {
    result.command_ = subcommand::tui;
    if (const auto session = staged.template operator()<tui_index, 0>(); session && session->present()) {
      result.tui_session_id_ = std::string(session->value());
    }
    break;
  }
  case ws_list_index:
    result.command_ = subcommand::workspace_list;
    break;
  case ws_select_index: {
    result.command_ = subcommand::workspace_select;
    if (const auto session = staged.template operator()<ws_select_index, 0>(); session && session->present()) {
      result.workspace_session_id_ = std::string(session->value());
    }
    if (const auto id = staged.template operator()<ws_select_index, 1>(); id && id->present()) {
      result.workspace_id_ = std::string(id->value());
    }
    if (const auto revision = staged.template operator()<ws_select_index, 2>(); revision && revision->present()) {
      result.workspace_revision_ = revision->value();
    }
    break;
  }
  case ws_register_index: {
    result.command_ = subcommand::workspace_register;
    if (const auto mode = staged.template operator()<ws_register_index, 0>(); mode && mode->present()) {
      result.workspace_mode_ = std::string(mode->value());
    }
    if (const auto path = staged.template operator()<ws_register_index, 1>(); path && path->present()) {
      result.workspace_path_ = std::string(path->value());
    }
    if (const auto name = staged.template operator()<ws_register_index, 2>(); name && name->present()) {
      result.workspace_name_ = std::string(name->value());
    }
    if (const auto daemon_path = staged.template operator()<ws_register_index, 3>(); daemon_path && daemon_path->present()) {
      result.workspace_daemon_path_ = std::string(daemon_path->value());
    }
    if (const auto id = staged.template operator()<ws_register_index, 4>(); id && id->present()) {
      result.workspace_id_ = std::string(id->value());
    }
    if (const auto request_id = staged.template operator()<ws_register_index, 5>(); request_id && request_id->present()) {
      result.workspace_request_id_ = std::string(request_id->value());
    }
    break;
  }
  case ws_unregister_index: {
    result.command_ = subcommand::workspace_unregister;
    if (const auto mode = staged.template operator()<ws_unregister_index, 0>(); mode && mode->present()) {
      result.workspace_mode_ = std::string(mode->value());
    }
    if (const auto id = staged.template operator()<ws_unregister_index, 1>(); id && id->present()) {
      result.workspace_id_ = std::string(id->value());
    }
    if (const auto revision = staged.template operator()<ws_unregister_index, 2>(); revision && revision->present()) {
      result.workspace_revision_ = revision->value();
    }
    if (const auto request_id = staged.template operator()<ws_unregister_index, 3>(); request_id && request_id->present()) {
      result.workspace_request_id_ = std::string(request_id->value());
    }
    break;
  }
  case run_start_index: {
    result.command_ = subcommand::run_start;
    if (const auto definition = staged.template operator()<run_start_index, 0>(); definition && definition->present()) {
      result.start_.definition_id_ = std::string(definition->value());
    }
    if (const auto input = staged.template operator()<run_start_index, 1>(); input && input->present()) {
      result.start_.input_json_ = std::string(input->value());
    }
    if (const auto request_id = staged.template operator()<run_start_index, 2>(); request_id && request_id->present()) {
      result.start_.request_id_ = std::string(request_id->value());
    }
    break;
  }
  case run_show_index: {
    result.command_      = subcommand::run_show;
    result.show_.run_id_ = std::string(state.positional_value(0));
    break;
  }
  case run_executions_index: {
    result.command_      = subcommand::run_executions;
    result.show_.run_id_ = std::string(state.positional_value(0));
    break;
  }
  case run_watch_index: {
    result.command_       = subcommand::run_watch;
    result.watch_.run_id_ = std::string(state.positional_value(0));
    if (const auto after = staged.template operator()<run_watch_index, 0>(); after && after->present()) {
      result.watch_.after_ = after->value();
    }
    break;
  }
  default:
    return std::unexpected(std::string(usage_line));
  }

  if (action_failure) {
    return std::unexpected(std::move(*action_failure));
  }
  return result;
}

auto dispatch(const parsed_command& command, std::ostream& out, std::ostream& err) -> int {
  if (command.help_text_) {
    out << *command.help_text_ << '\n';
    return 0;
  }
  const auto render_workspace = [&out](const workspace_record& workspace, std::string_view prefix = {}) {
    out << prefix << "workspace_id: " << workspace.id_ << '\n'
        << prefix << "revision: " << workspace.revision_ << '\n'
        << prefix << "status: " << workspace.status_ << '\n'
        << prefix << "registration_mode: " << workspace.registration_mode_ << '\n'
        << prefix << "mount_mode: " << workspace.mount_mode_ << '\n';
    if (workspace.display_name_) {
      out << prefix << "display_name: " << *workspace.display_name_ << '\n';
    }
  };
  if (command.command_ == subcommand::workspace_register || command.command_ == subcommand::workspace_unregister) {
    if (command.workspace_mode_ == "installed-stack") {
      // This flag selects the launcher-only client route; it is not authentication.
      // The daemon still authenticates the owner token/principal and validates the
      // exact installed /workspaces/<workspace-id> target before mutation.
      if (::getenv("CENTURION_STACK_AUTHORITY") == nullptr || std::string_view(::getenv("CENTURION_STACK_AUTHORITY")) != "1") {
        err << "installed-stack workspace mappings are owned by centurion-stack; use `centurion-stack workspace "
            << (command.command_ == subcommand::workspace_register ? "add" : "remove") << "`\n";
        return exit_code_for(ingress_error_code::failed_precondition);
      }
      const auto valid_stack_request =
          command.workspace_request_id_.has_value() && !command.workspace_id_.empty() &&
          (command.command_ == subcommand::workspace_unregister || command.workspace_daemon_path_.has_value());
      if (!valid_stack_request) {
        err << "internal installed-stack workspace request is incomplete\n";
        return exit_code_for(ingress_error_code::invalid_argument);
      }
    } else if (command.workspace_mode_ != "host-native") {
      err << "workspace mutation requires explicit --mode host-native (or use centurion-stack for installed-stack)\n";
      return exit_code_for(ingress_error_code::invalid_argument);
    }
  }
  if (command.command_ == subcommand::workspace_list || command.command_ == subcommand::workspace_select ||
      command.command_ == subcommand::workspace_register || command.command_ == subcommand::workspace_unregister) {
    auto grpc_selected = use_grpc(command.config_directory_override_);
    if (!grpc_selected) {
      err << grpc_selected.error().message_ << '\n';
      return exit_code_for(grpc_selected.error().code_);
    }
    if (*grpc_selected) {
      err << "selected gRPC listener does not expose WorkspaceService; refusing a loopback fallback\n";
      return exit_code_for(ingress_error_code::failed_precondition);
    }
    auto endpoint = resolve_tcp_endpoint(command.config_directory_override_);
    if (!endpoint) {
      err << endpoint.error().message_ << '\n';
      return exit_code_for(endpoint.error().code_);
    }
    auto capabilities = workspace_capabilities_over_tcp(*endpoint);
    if (!capabilities) {
      err << capabilities.error().message_ << '\n';
      return exit_code_for(capabilities.error().code_);
    }
    const auto required_version =
        command.command_ == subcommand::workspace_select ? capabilities->selection_version_ : capabilities->registry_version_;
    if (!capabilities->serving_ || required_version < 1U) {
      err << "daemon workspace capability is unavailable or degraded\n";
      return exit_code_for(ingress_error_code::unavailable);
    }
    crypto::uuid_v7_source identifiers;
    if (command.command_ == subcommand::workspace_list) {
      auto result = list_workspaces_over_tcp(*endpoint);
      if (!result) {
        err << result.error().message_ << '\n';
        return exit_code_for(result.error().code_);
      }
      if (result->empty()) {
        out << "no registered workspaces; no workspace is selected implicitly\n";
      }
      for (std::size_t index = 0; index < result->size(); ++index) {
        if (index != 0) {
          out << '\n';
        }
        render_workspace((*result)[index]);
      }
      return 0;
    }
    if (command.command_ == subcommand::workspace_register) {
      auto result =
          command.workspace_mode_ == "installed-stack"
              ? register_installed_workspace_over_tcp(*endpoint, *command.workspace_request_id_, command.workspace_id_,
                                                      *command.workspace_path_, *command.workspace_daemon_path_,
                                                      command.workspace_name_)
              : register_host_workspace_over_tcp(*endpoint, identifiers(), *command.workspace_path_, command.workspace_name_);
      if (!result) {
        err << result.error().message_ << '\n';
        return exit_code_for(result.error().code_);
      }
      render_workspace(*result);
      return 0;
    }
    if (command.command_ == subcommand::workspace_unregister) {
      auto result = unregister_workspace_over_tcp(*endpoint, command.workspace_request_id_.value_or(identifiers()),
                                                  command.workspace_id_, command.workspace_revision_);
      if (!result) {
        err << result.error().message_ << '\n';
        return exit_code_for(result.error().code_);
      }
      render_workspace(*result);
      return 0;
    }
    auto result = select_workspace_over_tcp(*endpoint, identifiers(), *command.workspace_session_id_, command.workspace_id_,
                                            command.workspace_revision_);
    if (!result) {
      err << result.error().message_ << '\n';
      return exit_code_for(result.error().code_);
    }
    out << "console_session_id: " << result->console_session_id_ << '\n';
    render_workspace(result->workspace_, "selected_");
    return 0;
  }
  switch (command.command_) {
  case subcommand::repl:
    return run_repl(
        repl_options{.config_directory_ = command.config_directory_override_, .session_id_ = command.repl_session_id_}, std::cin,
        out, err);
  case subcommand::tui: {
    auto outcome = run_terminal_tui(
        tui_runtime_options{.config_directory_ = command.config_directory_override_, .session_id_ = command.tui_session_id_});
    if (!outcome) {
      err << outcome.error().message_ << '\n';
      return exit_code_for(outcome.error().code_);
    }
    return 0;
  }
  case subcommand::run_start: {
    const start_run_input input{.definition_id_ = command.start_.definition_id_,
                                .input_json_    = command.start_.input_json_,
                                .request_id_    = command.start_.request_id_};
    auto                  selected = use_grpc(command.config_directory_override_);
    if (!selected) {
      err << selected.error().message_ << '\n';
      return exit_code_for(selected.error().code_);
    }
    std::expected<start_run_outcome, ingress_error> outcome;
    if (*selected) {
      auto endpoint = resolve_grpc_endpoint(command.config_directory_override_);
      outcome       = endpoint ? start_run_over_grpc(*endpoint, input)
                               : std::expected<start_run_outcome, ingress_error>{std::unexpected(endpoint.error())};
    } else {
      auto endpoint = resolve_tcp_endpoint(command.config_directory_override_);
      outcome       = endpoint ? start_run_over_tcp(*endpoint, input)
                               : std::expected<start_run_outcome, ingress_error>{std::unexpected(endpoint.error())};
    }
    if (!outcome) {
      err << outcome.error().message_ << '\n';
      return exit_code_for(outcome.error().code_);
    }
    out << outcome->run_id_ << ' ' << outcome->status_ << '\n';
    return 0;
  }
  case subcommand::run_show: {
    const show_run_input input{.run_id_ = command.show_.run_id_};
    auto                 selected = use_grpc(command.config_directory_override_);
    if (!selected) {
      err << selected.error().message_ << '\n';
      return exit_code_for(selected.error().code_);
    }
    std::expected<show_run_outcome, ingress_error> outcome;
    if (*selected) {
      auto endpoint = resolve_grpc_endpoint(command.config_directory_override_);
      outcome       = endpoint ? show_run_over_grpc(*endpoint, input)
                               : std::expected<show_run_outcome, ingress_error>{std::unexpected(endpoint.error())};
    } else {
      auto endpoint = resolve_tcp_endpoint(command.config_directory_override_);
      outcome       = endpoint ? show_run_over_tcp(*endpoint, input)
                               : std::expected<show_run_outcome, ingress_error>{std::unexpected(endpoint.error())};
    }
    if (!outcome) {
      err << outcome.error().message_ << '\n';
      return exit_code_for(outcome.error().code_);
    }
    out << "run_id: " << outcome->run_id_ << '\n';
    out << "status: " << outcome->status_ << '\n';
    out << "input: " << outcome->input_json_ << '\n';
    if (outcome->result_json_) {
      out << "result: " << *outcome->result_json_ << '\n';
    }
    if (outcome->error_json_) {
      out << "error: " << *outcome->error_json_ << '\n';
    }
    out << "last_event_sequence: " << outcome->last_event_sequence_ << '\n';
    return 0;
  }
  case subcommand::run_executions: {
    const show_run_input input{.run_id_ = command.show_.run_id_};
    auto                 selected = use_grpc(command.config_directory_override_);
    if (!selected) {
      err << selected.error().message_ << '\n';
      return exit_code_for(selected.error().code_);
    }
    std::expected<list_executions_outcome, ingress_error> outcome;
    if (*selected) {
      auto endpoint = resolve_grpc_endpoint(command.config_directory_override_);
      outcome       = endpoint ? list_executions_over_grpc(*endpoint, input)
                               : std::expected<list_executions_outcome, ingress_error>{std::unexpected(endpoint.error())};
    } else {
      auto endpoint = resolve_tcp_endpoint(command.config_directory_override_);
      outcome       = endpoint ? list_executions_over_tcp(*endpoint, input)
                               : std::expected<list_executions_outcome, ingress_error>{std::unexpected(endpoint.error())};
    }
    if (!outcome) {
      err << outcome.error().message_ << '\n';
      return exit_code_for(outcome.error().code_);
    }
    // One line per launch, oldest first: identity, kind, entry, how it ended,
    // then only the facts that exist.
    for (const auto& row : outcome->executions_) {
      out << row.execution_id_ << ' ' << row.kind_ << ' ' << row.policy_entry_ << ' ' << row.terminal_class_.value_or("running");
      if (row.terminal_class_)
        out << " duration_ms=" << row.duration_ms_;
      if (row.vendor_)
        out << " vendor=" << *row.vendor_;
      if (row.model_)
        out << " model=" << *row.model_;
      if (row.workspace_id_)
        out << " workspace=" << *row.workspace_id_;
      if (row.process_group_)
        out << " process_group=" << *row.process_group_;
      if (row.transcript_)
        out << " transcript=" << *row.transcript_;
      if (row.termination_unconfirmed_)
        out << " termination_unconfirmed";
      if (row.usage_json_)
        out << " usage=" << *row.usage_json_;
      out << '\n';
    }
    return 0;
  }
  case subcommand::run_watch: {
    // Reset the signal-safe flag before this invocation starts following, so
    // a prior request_watch_stop() call (real SIGINT or a test simulating
    // one) cannot leak into an unrelated later `run watch` invocation.
    watch_interrupt_requested = 0;

    // The watcher thread bridges the signal-safe flag into the protocol
    // client's stop token so Ctrl-C stays responsive while a read is pending.
    // `follow_stop` is declared first, then published via `registration`, then
    // the watcher thread: reverse-order destruction joins the watcher, then
    // clears the published pointer, then destroys the source — so neither the
    // watcher nor a concurrent request_watch_stop() can touch it after it dies.
    std::stop_source                follow_stop;
    const active_watch_registration registration(follow_stop);
    std::jthread                    interrupt_watcher([&follow_stop](std::stop_token watcher_stop) {
      while (!watcher_stop.stop_requested()) {
        if (watch_interrupt_requested != 0) {
          follow_stop.request_stop();
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
    });
    const auto                      previous_handler = std::signal(SIGINT, handle_watch_interrupt);

    const auto sink = [&out](const watch_run_line& line) {
      out << line.sequence_ << ' ' << line.event_type_ << ' ' << line.payload_json_ << '\n';
      return std::expected<void, ingress_error>{};
    };
    const watch_run_input              input{.run_id_             = command.watch_.run_id_,
                                             .after_sequence_     = command.watch_.after_.value_or(0),
                                             .console_session_id_ = std::nullopt};
    auto                               selected = use_grpc(command.config_directory_override_);
    std::expected<void, ingress_error> outcome;
    if (!selected) {
      outcome = std::unexpected(selected.error());
    } else if (*selected) {
      auto endpoint = resolve_grpc_endpoint(command.config_directory_override_);
      outcome       = endpoint ? watch_run_over_grpc(*endpoint, input, sink, follow_stop.get_token())
                               : std::expected<void, ingress_error>{std::unexpected(endpoint.error())};
    } else {
      auto endpoint = resolve_tcp_endpoint(command.config_directory_override_);
      outcome       = endpoint ? watch_run_over_tcp(*endpoint, input, sink, follow_stop.get_token())
                               : std::expected<void, ingress_error>{std::unexpected(endpoint.error())};
    }

    std::signal(SIGINT, previous_handler);

    if (!outcome) {
      err << outcome.error().message_ << '\n';
      return exit_code_for(outcome.error().code_);
    }
    // Success covers both the terminal-exit and stop-requested (SIGINT)
    // paths (Decision 658 / the SIGINT contract): watch_run does not
    // distinguish them, so a clean stop exits 0 here.
    return 0;
  }
  case subcommand::workspace_list:
  case subcommand::workspace_select:
  case subcommand::workspace_register:
  case subcommand::workspace_unregister:
    std::unreachable();
  }
  std::unreachable();
}

auto run_arguments(std::span<const std::string_view> arguments, std::ostream& out, std::ostream& err) -> int {
  auto parsed = parse_arguments(arguments);
  if (!parsed) {
    err << parsed.error() << '\n';
    return exit_code_for(ingress_error_code::invalid_argument);
  }
  return dispatch(*parsed, out, err);
}

auto run(int argc, char** argv) -> int {
  const std::span               argv_span(argv, static_cast<std::size_t>(argc));
  std::vector<std::string_view> arguments;
  arguments.reserve(argv_span.size() > 0 ? argv_span.size() - 1 : 0);
  for (std::size_t index = 1; index < argv_span.size(); ++index) {
    arguments.emplace_back(argv_span[index]);
  }
  const auto interactive_terminal = ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0;
  if (interactive_terminal && (arguments.empty() || (arguments.front().starts_with("--") && !selects_a_verb(arguments)))) {
    std::vector<std::string_view> tui_arguments{"tui"};
    tui_arguments.insert(tui_arguments.end(), arguments.begin(), arguments.end());
    auto parsed = parse_arguments(tui_arguments);
    if (!parsed) {
      std::cerr << parsed.error() << '\n';
      return exit_code_for(ingress_error_code::invalid_argument);
    }
    return dispatch(*parsed, std::cout, std::cerr);
  }
  if (!arguments.empty() && arguments.front() == "repl" && interactive_terminal) {
    auto parsed = parse_arguments(arguments);
    if (!parsed) {
      std::cerr << parsed.error() << '\n';
      return exit_code_for(ingress_error_code::invalid_argument);
    }
    if (parsed->help_text_) {
      std::cout << *parsed->help_text_ << '\n';
      return 0;
    }
    return run_terminal_repl(
        repl_options{.config_directory_ = parsed->config_directory_override_, .session_id_ = parsed->repl_session_id_});
  }
  return run_arguments(arguments, std::cout, std::cerr);
}

} // namespace centurion::cli
