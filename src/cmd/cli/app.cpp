module;

#include "console_ingress.hpp"
#include "ingress.hpp"
#include "tcp_ingress.hpp"

#include <csignal>
#include <cstdlib>
#include <unistd.h>

module centurion.cli;

import centurion.cli.repl;
import centurion.cli.tui_runtime;
import centurion.identity;
import std;

namespace centurion::cli {
namespace {

// This remains the redirected no-argument and unknown-verb byte contract.
// Interactive terminals select the TUI before reaching this parser so existing
// automation diagnostics and input-consumption behavior remain unchanged.
constexpr std::string_view usage_line = "usage: centurion run <start|show|watch> [--config-dir <path>] [flags]";

// The int-valued exit-code mapping lives in ingress.{hpp,cpp} as the
// exported, documented `exit_code_for(ingress_error_code)` function — the single
// canonical table for the CLI exit-code contract. Every error path in this
// file, including the usage/parse failures below, funnels through that one
// table rather than hardcoding an exit code locally.

auto parse_sequence(std::string_view text) -> std::optional<std::uint64_t> {
  std::uint64_t value{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

// SIGINT handling for `run watch` (Decision: "SIGINT during watch: request
// the follow stop source, drain promptly, exit cleanly"). Mirrors the daemon's
// `handle_shutdown_signal` convention (src/cmd/daemon/app.cpp): the OS handler only
// sets a signal-safe flag; a short-interval watcher thread observes the flag
// and requests the follow loop's std::stop_source. `request_watch_stop()`
// (exported) performs exactly the flag-set the handler performs, so tests can
// simulate SIGINT without raising a real signal in-process.
volatile std::sig_atomic_t watch_interrupt_requested = 0;

extern "C" auto handle_watch_interrupt(int) -> void {
  watch_interrupt_requested = 1;
}

} // namespace

auto request_watch_stop() -> void {
  watch_interrupt_requested = 1;
}

auto parse_arguments(std::span<const std::string_view> arguments) -> std::expected<parsed_command, std::string> {
  if (arguments.empty()) {
    return std::unexpected(std::string(usage_line));
  }
  if (arguments.front() == "repl") {
    parsed_command result{.command_ = subcommand::repl};
    for (std::size_t index = 1; index < arguments.size(); ++index) {
      const auto argument = arguments[index];
      if (++index >= arguments.size()) {
        return std::unexpected("usage: centurion repl [--config-dir <path>] [--session <id>]");
      }
      if (argument == "--config-dir") {
        result.config_directory_override_ = std::filesystem::path(arguments[index]);
      } else if (argument == "--session") {
        result.repl_session_id_ = std::string(arguments[index]);
      } else {
        return std::unexpected("usage: centurion repl [--config-dir <path>] [--session <id>]");
      }
    }
    return result;
  }
  if (arguments.front() == "tui") {
    parsed_command result{.command_ = subcommand::tui};
    for (std::size_t index = 1; index < arguments.size(); ++index) {
      const auto argument = arguments[index];
      if (++index >= arguments.size()) {
        return std::unexpected("usage: centurion tui [--config-dir <path>] [--session <id>]");
      }
      if (argument == "--config-dir") {
        result.config_directory_override_ = std::filesystem::path(arguments[index]);
      } else if (argument == "--session") {
        result.tui_session_id_ = std::string(arguments[index]);
      } else {
        return std::unexpected("usage: centurion tui [--config-dir <path>] [--session <id>]");
      }
    }
    return result;
  }
  if (arguments.front() == "workspace") {
    if (arguments.size() < 2) {
      return std::unexpected("usage: centurion workspace <list|select|register|unregister> [flags]");
    }
    parsed_command result{};
    const auto     verb = arguments[1];
    if (verb == "list") {
      result.command_ = subcommand::workspace_list;
    } else if (verb == "select") {
      result.command_ = subcommand::workspace_select;
    } else if (verb == "register") {
      result.command_ = subcommand::workspace_register;
    } else if (verb == "unregister") {
      result.command_ = subcommand::workspace_unregister;
    } else {
      return std::unexpected(
          std::format("unknown workspace subcommand '{}': expected list, select, register, or unregister", verb));
    }
    for (std::size_t index = 2; index < arguments.size(); ++index) {
      const auto flag = arguments[index];
      if (++index >= arguments.size()) {
        return std::unexpected(std::format("{} requires a value", flag));
      }
      const auto value = arguments[index];
      if (flag == "--config-dir") {
        result.config_directory_override_ = std::filesystem::path(value);
      } else if (flag == "--id") {
        result.workspace_id_ = value;
      } else if (flag == "--revision") {
        const auto revision = parse_sequence(value);
        if (!revision || *revision == 0) {
          return std::unexpected("--revision requires a positive integer");
        }
        result.workspace_revision_ = *revision;
      } else if (flag == "--session") {
        result.workspace_session_id_ = value;
      } else if (flag == "--path") {
        result.workspace_path_ = value;
      } else if (flag == "--daemon-path") {
        result.workspace_daemon_path_ = value;
      } else if (flag == "--request-id") {
        result.workspace_request_id_ = value;
      } else if (flag == "--name") {
        result.workspace_name_ = value;
      } else if (flag == "--mode") {
        result.workspace_mode_ = value;
      } else {
        return std::unexpected(std::format("unknown flag '{}' for workspace {}", flag, verb));
      }
    }
    if (result.command_ == subcommand::workspace_list) {
      return result;
    }
    if (result.command_ == subcommand::workspace_register) {
      if (!result.workspace_path_ || result.workspace_mode_.empty()) {
        return std::unexpected(
            "usage: centurion workspace register --mode <host-native|installed-stack> --path <path> [--name <name>]");
      }
      return result;
    }
    if (result.workspace_id_.empty() || result.workspace_revision_ == 0 ||
        (result.command_ == subcommand::workspace_select && !result.workspace_session_id_)) {
      return std::unexpected(result.command_ == subcommand::workspace_select
                                 ? "usage: centurion workspace select --session <id> --id <id> --revision <revision>"
                                 : "usage: centurion workspace unregister --mode <host-native|installed-stack> --id <id> "
                                   "--revision <revision>");
    }
    if (result.command_ == subcommand::workspace_unregister && result.workspace_mode_.empty()) {
      return std::unexpected("workspace unregister requires explicit --mode <host-native|installed-stack>");
    }
    return result;
  }
  if (arguments.front() != "run") {
    return std::unexpected(std::string(usage_line));
  }
  if (arguments.size() < 2) {
    return std::unexpected(std::string(usage_line));
  }

  parsed_command result{};
  const auto     verb = arguments[1];
  if (verb == "start") {
    result.command_ = subcommand::run_start;
  } else if (verb == "show") {
    result.command_ = subcommand::run_show;
  } else if (verb == "watch") {
    result.command_ = subcommand::run_watch;
  } else {
    return std::unexpected(std::format("unknown run subcommand '{}': expected start, show, or watch", verb));
  }

  std::vector<std::string_view> positional;

  for (std::size_t index = 2; index < arguments.size(); ++index) {
    const auto argument = arguments[index];
    if (argument == "--config-dir") {
      if (++index >= arguments.size()) {
        return std::unexpected("--config-dir requires a path");
      }
      result.config_directory_override_ = std::filesystem::path(arguments[index]);
    } else if (result.command_ == subcommand::run_start && argument == "--definition") {
      if (++index >= arguments.size()) {
        return std::unexpected("--definition requires an id");
      }
      result.start_.definition_id_ = std::string(arguments[index]);
    } else if (result.command_ == subcommand::run_start && argument == "--input") {
      if (++index >= arguments.size()) {
        return std::unexpected("--input requires a JSON string");
      }
      result.start_.input_json_ = std::string(arguments[index]);
    } else if (result.command_ == subcommand::run_start && argument == "--request-id") {
      if (++index >= arguments.size()) {
        return std::unexpected("--request-id requires a UUIDv7");
      }
      result.start_.request_id_ = std::string(arguments[index]);
    } else if (result.command_ == subcommand::run_watch && argument == "--after") {
      if (++index >= arguments.size()) {
        return std::unexpected("--after requires a sequence number");
      }
      const auto parsed = parse_sequence(arguments[index]);
      if (!parsed) {
        return std::unexpected(std::format("--after requires a non-negative integer, got '{}'", arguments[index]));
      }
      result.watch_.after_ = *parsed;
    } else if (argument.starts_with("--")) {
      return std::unexpected(std::format("unknown flag '{}' for run {}", argument, verb));
    } else {
      positional.push_back(argument);
    }
  }

  if (result.command_ == subcommand::run_show) {
    if (positional.size() != 1) {
      return std::unexpected("usage: centurion run show [--config-dir <path>] <run-id>");
    }
    result.show_.run_id_ = std::string(positional.front());
  } else if (result.command_ == subcommand::run_watch) {
    if (positional.size() != 1) {
      return std::unexpected("usage: centurion run watch [--config-dir <path>] <run-id> [--after <sequence>]");
    }
    result.watch_.run_id_ = std::string(positional.front());
  } else if (!positional.empty()) {
    return std::unexpected(std::format("unexpected argument '{}' for run start", positional.front()));
  }

  return result;
}

auto dispatch(const parsed_command& command, std::ostream& out, std::ostream& err) -> int {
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
    identity::uuid_v7_source identifiers;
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
    auto endpoint = resolve_tcp_endpoint(command.config_directory_override_);
    if (!endpoint) {
      err << endpoint.error().message_ << '\n';
      return exit_code_for(endpoint.error().code_);
    }
    auto outcome = start_run_over_tcp(*endpoint, start_run_input{
                                                     .definition_id_ = command.start_.definition_id_,
                                                     .input_json_    = command.start_.input_json_,
                                                     .request_id_    = command.start_.request_id_,
                                                 });
    if (!outcome) {
      err << outcome.error().message_ << '\n';
      return exit_code_for(outcome.error().code_);
    }
    out << outcome->run_id_ << ' ' << outcome->status_ << '\n';
    return 0;
  }
  case subcommand::run_show: {
    auto endpoint = resolve_tcp_endpoint(command.config_directory_override_);
    if (!endpoint) {
      err << endpoint.error().message_ << '\n';
      return exit_code_for(endpoint.error().code_);
    }
    auto outcome = show_run_over_tcp(*endpoint, show_run_input{.run_id_ = command.show_.run_id_});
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
  case subcommand::run_watch: {
    // Reset the signal-safe flag before this invocation starts following, so
    // a prior request_watch_stop() call (real SIGINT or a test simulating
    // one) cannot leak into an unrelated later `run watch` invocation.
    watch_interrupt_requested = 0;

    // The watcher thread bridges the signal-safe flag into the protocol
    // client's stop token so Ctrl-C stays responsive while a read is pending.
    std::stop_source follow_stop;
    std::jthread     interrupt_watcher([&follow_stop](std::stop_token watcher_stop) {
      while (!watcher_stop.stop_requested()) {
        if (watch_interrupt_requested != 0) {
          follow_stop.request_stop();
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
    });
    const auto       previous_handler = std::signal(SIGINT, handle_watch_interrupt);

    const auto sink = [&out](const watch_run_line& line) {
      out << line.sequence_ << ' ' << line.event_type_ << ' ' << line.payload_json_ << '\n';
      return std::expected<void, ingress_error>{};
    };
    auto endpoint = resolve_tcp_endpoint(command.config_directory_override_);
    auto outcome  = endpoint ? watch_run_over_tcp(*endpoint,
                                                  watch_run_input{
                                                      .run_id_             = command.watch_.run_id_,
                                                      .after_sequence_     = command.watch_.after_.value_or(0),
                                                      .console_session_id_ = std::nullopt,
                                                  },
                                                  sink, follow_stop.get_token())
                             : std::expected<void, ingress_error>{std::unexpected(std::move(endpoint.error()))};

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
  if (interactive_terminal && (arguments.empty() || arguments.front().starts_with("--"))) {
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
    return run_terminal_repl(
        repl_options{.config_directory_ = parsed->config_directory_override_, .session_id_ = parsed->repl_session_id_});
  }
  return run_arguments(arguments, std::cout, std::cerr);
}

} // namespace centurion::cli
