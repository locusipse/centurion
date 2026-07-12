module;

#include "ingress.hpp"

module centurion.cli;

import std;

namespace centurion::cli {
namespace {

constexpr std::string_view usage_line = "usage: centurion run <start|show|watch> --database <path> [flags]";

/** @brief Map an ingress_error_code onto the documented CLI exit-code contract (Decision 659). */
auto exit_code_for(ingress_error_code code) noexcept -> int {
  switch (code) {
  case ingress_error_code::invalid_argument:
    return 2;
  case ingress_error_code::not_found:
    return 3;
  case ingress_error_code::conflict:
    return 4;
  case ingress_error_code::failed_precondition:
    return 5;
  case ingress_error_code::internal:
    return 1;
  }
  return 1;
}

auto parse_sequence(std::string_view text) -> std::optional<std::uint64_t> {
  std::uint64_t value{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

} // namespace

auto parse_arguments(std::span<const std::string_view> arguments) -> std::expected<parsed_command, std::string> {
  if (arguments.empty() || arguments.front() != "run") {
    return std::unexpected(std::string(usage_line));
  }
  if (arguments.size() < 2) {
    return std::unexpected(std::string(usage_line));
  }

  parsed_command   result{};
  const auto       verb = arguments[1];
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

  if (!database_path) {
    return std::unexpected("--database is required");
  }
  result.database_path_ = std::move(*database_path);

  if (result.command_ == subcommand::run_show) {
    if (positional.size() != 1) {
      return std::unexpected("usage: centurion run show --database <path> <run-id>");
    }
    result.show_.run_id_ = std::string(positional.front());
  } else if (result.command_ == subcommand::run_watch) {
    if (positional.size() != 1) {
      return std::unexpected("usage: centurion run watch --database <path> <run-id> [--after <sequence>]");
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
    auto outcome = start_run(start_run_input{
        .database_path_ = command.database_path_,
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
    if (auto ready = check_database_ready(command.database_path_); !ready) {
      err << ready.error().message_ << '\n';
      return exit_code_for(ready.error().code_);
    }
    // task:cli-run-show implements this body; the dispatch skeleton only
    // guarantees the precondition check and a clear diagnostic here.
    err << "run show is not implemented yet\n";
    return 1;
  }
  case subcommand::run_watch: {
    if (auto ready = check_database_ready(command.database_path_); !ready) {
      err << ready.error().message_ << '\n';
      return exit_code_for(ready.error().code_);
    }
    // task:cli-run-watch implements this body; the dispatch skeleton only
    // guarantees the precondition check and a clear diagnostic here.
    err << "run watch is not implemented yet\n";
    return 1;
  }
  }
  std::unreachable();
}

auto run_arguments(std::span<const std::string_view> arguments, std::ostream& out, std::ostream& err) -> int {
  auto parsed = parse_arguments(arguments);
  if (!parsed) {
    err << parsed.error() << '\n';
    return 2;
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
