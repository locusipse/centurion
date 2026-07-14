module;

#include "ingress.hpp"
#include "tcp_ingress.hpp"

#include <csignal>

module centurion.cli;

import std;

namespace centurion::cli {
namespace {

constexpr std::string_view usage_line =
    "usage: centurion run <start|show|watch> [--database <path> | --config-dir <path>] [flags]";

// The int-valued exit-code mapping lives in ingress.{hpp,cpp} as the
// exported, documented `exit_code_for(ingress_error_code)` /
// `exit_code_for(service::error_code)` overloads (Decision 659) — the single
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
  if (arguments.empty() || arguments.front() != "run") {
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

  std::optional<std::filesystem::path> database_path;
  std::vector<std::string_view>        positional;

  for (std::size_t index = 2; index < arguments.size(); ++index) {
    const auto argument = arguments[index];
    if (argument == "--database") {
      if (++index >= arguments.size()) {
        return std::unexpected("--database requires a path");
      }
      database_path = std::filesystem::path(arguments[index]);
    } else if (argument == "--config-dir") {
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
    } else if (result.command_ == subcommand::run_watch && argument == "--poll-interval-ms") {
      if (++index >= arguments.size()) {
        return std::unexpected("--poll-interval-ms requires a positive integer");
      }
      const auto parsed = parse_sequence(arguments[index]);
      if (!parsed || *parsed == 0) {
        return std::unexpected(std::format("--poll-interval-ms requires a positive integer, got '{}'", arguments[index]));
      }
      result.watch_.poll_interval_ms_ = *parsed;
    } else if (argument.starts_with("--")) {
      return std::unexpected(std::format("unknown flag '{}' for run {}", argument, verb));
    } else {
      positional.push_back(argument);
    }
  }

  // No `--database` selects the loopback TCP transport (tech-spec 468 §M4,
  // task host-cli-tcp-client); embedded mode is opt-in via `--database`, not
  // required, so presence-of-the-flag is the sole precedence rule between the
  // two transports.
  result.database_path_ = std::move(database_path);

  if (result.command_ == subcommand::run_show) {
    if (positional.size() != 1) {
      return std::unexpected("usage: centurion run show [--database <path>] <run-id>");
    }
    result.show_.run_id_ = std::string(positional.front());
  } else if (result.command_ == subcommand::run_watch) {
    if (positional.size() != 1) {
      return std::unexpected("usage: centurion run watch [--database <path>] <run-id> [--after <sequence>]");
    }
    result.watch_.run_id_ = std::string(positional.front());
  } else if (!positional.empty()) {
    return std::unexpected(std::format("unexpected argument '{}' for run start", positional.front()));
  }

  return result;
}

auto dispatch(const parsed_command& command, std::ostream& out, std::ostream& err) -> int {
  switch (command.command_) {
  case subcommand::run_start: {
    // Transport precedence (tech-spec 468 §M4): `--database` present selects
    // the embedded in-process transport; its absence selects the loopback TCP
    // transport, resolved through `centurion::config` (task
    // host-cli-tcp-client). Both produce the identical `start_run_outcome` /
    // `ingress_error` shapes, so the printing and exit-code mapping below is
    // shared across transports (task embedded-database-mode).
    auto outcome = command.database_path_ ? start_run(start_run_input{
                                                .database_path_ = *command.database_path_,
                                                .definition_id_ = command.start_.definition_id_,
                                                .input_json_    = command.start_.input_json_,
                                                .request_id_    = command.start_.request_id_,
                                            })
                                          : [&]() -> std::expected<start_run_outcome, ingress_error> {
      auto endpoint = resolve_tcp_endpoint(command.config_directory_override_);
      if (!endpoint) {
        return std::unexpected(std::move(endpoint.error()));
      }
      return start_run_over_tcp(*endpoint, start_run_input{
                                               .database_path_ = {},
                                               .definition_id_ = command.start_.definition_id_,
                                               .input_json_    = command.start_.input_json_,
                                               .request_id_    = command.start_.request_id_,
                                           });
    }();
    if (!outcome) {
      err << outcome.error().message_ << '\n';
      return exit_code_for(outcome.error().code_);
    }
    out << outcome->run_id_ << ' ' << outcome->status_ << '\n';
    return 0;
  }
  case subcommand::run_show: {
    auto outcome = command.database_path_ ? show_run(show_run_input{
                                                .database_path_ = *command.database_path_,
                                                .run_id_        = command.show_.run_id_,
                                            })
                                          : [&]() -> std::expected<show_run_outcome, ingress_error> {
      auto endpoint = resolve_tcp_endpoint(command.config_directory_override_);
      if (!endpoint) {
        return std::unexpected(std::move(endpoint.error()));
      }
      return show_run_over_tcp(*endpoint, show_run_input{.database_path_ = {}, .run_id_ = command.show_.run_id_});
    }();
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

    // The watcher thread bridges the signal-safe flag into follow_run's
    // std::stop_token: it polls at a short, fixed interval (independent of
    // --poll-interval-ms) so Ctrl-C stays responsive even when the follow
    // loop's own poll interval is configured long.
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

    const auto poll_interval = command.watch_.poll_interval_ms_ ? std::chrono::milliseconds(*command.watch_.poll_interval_ms_)
                                                                : std::chrono::milliseconds{250};
    const auto sink          = [&out](const watch_run_line& line) {
      out << line.sequence_ << ' ' << line.event_type_ << ' ' << line.payload_json_ << '\n';
    };
    auto outcome = command.database_path_ ? watch_run(
                                                watch_run_input{
                                                    .database_path_  = *command.database_path_,
                                                    .run_id_         = command.watch_.run_id_,
                                                    .after_sequence_ = command.watch_.after_.value_or(0),
                                                    .poll_interval_  = poll_interval,
                                                },
                                                sink, follow_stop.get_token())
                                          : [&]() -> std::expected<void, ingress_error> {
      auto endpoint = resolve_tcp_endpoint(command.config_directory_override_);
      if (!endpoint) {
        return std::unexpected(std::move(endpoint.error()));
      }
      return watch_run_over_tcp(*endpoint,
                                watch_run_input{
                                    .database_path_  = {},
                                    .run_id_         = command.watch_.run_id_,
                                    .after_sequence_ = command.watch_.after_.value_or(0),
                                },
                                sink, follow_stop.get_token());
    }();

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
  return run_arguments(arguments, std::cout, std::cerr);
}

} // namespace centurion::cli
