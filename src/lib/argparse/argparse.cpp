module;

#include <CLI/CLI.hpp>

module centurion.argparse;

import std;

namespace centurion::argparse {

struct command_state {
  CLI::App*                             app_{}; /**< Borrowed from `root_` or the parent app. */
  std::unique_ptr<CLI::App>             root_;  /**< Set only on the root command. */
  std::vector<std::unique_ptr<command>> children_;
};

namespace {

auto as_option(void* handle) -> CLI::Option* {
  return static_cast<CLI::Option*>(handle);
}

auto without_trailing_newlines(std::string text) -> std::string {
  while (text.ends_with('\n')) {
    text.pop_back();
  }
  return text;
}

} // namespace

option::option(void* handle) : _handle(handle) {
}

auto option::required() -> option& {
  as_option(_handle)->required();
  return *this;
}

auto option::envname(std::string name) -> option& {
  as_option(_handle)->envname(std::move(name));
  return *this;
}

auto option::delimiter(char separator) -> option& {
  as_option(_handle)->delimiter(separator);
  return *this;
}

auto option::positive() -> option& {
  as_option(_handle)->check(CLI::PositiveNumber);
  return *this;
}

command::command(void* borrowed) : _state(std::make_unique<command_state>()) {
  _state->app_ = static_cast<CLI::App*>(borrowed);
}

command::command(std::string name, std::string description) : _state(std::make_unique<command_state>()) {
  _state->root_ = std::make_unique<CLI::App>(std::move(description), std::move(name));
  _state->app_  = _state->root_.get();
}

command::~command() = default;

auto command::add_subcommand(std::string name, std::string description) -> command& {
  auto* application = _state->app_->add_subcommand(std::move(name), std::move(description));
  _state->children_.push_back(std::unique_ptr<command>(new command(application)));
  return *_state->children_.back();
}

auto command::require_subcommand() -> void {
  _state->app_->require_subcommand(1);
}

auto command::parsed() const -> bool {
  return _state->app_->parsed();
}

auto command::help() const -> std::string {
  return without_trailing_newlines(_state->app_->help());
}

auto command::add_flag(std::string name, bool& target, std::string description) -> option {
  return option(_state->app_->add_flag(std::move(name), target, std::move(description)));
}

auto command::add_option(std::string name, std::string& target, std::string description) -> option {
  return option(_state->app_->add_option(std::move(name), target, std::move(description)));
}

auto command::add_option(std::string name, std::optional<std::string>& target, std::string description) -> option {
  return option(_state->app_->add_option(std::move(name), target, std::move(description)));
}

auto command::add_option(std::string name, std::filesystem::path& target, std::string description) -> option {
  auto* declared = _state->app_->add_option_function<std::string>(
      std::move(name), [&target](const std::string& value) { target = value; }, std::move(description));
  return option(declared);
}

auto command::add_option(std::string name, std::optional<std::filesystem::path>& target, std::string description) -> option {
  auto* declared = _state->app_->add_option_function<std::string>(
      std::move(name), [&target](const std::string& value) { target = value; }, std::move(description));
  return option(declared);
}

auto command::add_option(std::string name, unsigned short& target, std::string description) -> option {
  return option(_state->app_->add_option(std::move(name), target, std::move(description)));
}

auto command::add_option(std::string name, std::optional<unsigned short>& target, std::string description) -> option {
  return option(_state->app_->add_option(std::move(name), target, std::move(description)));
}

auto command::add_option(std::string name, unsigned long& target, std::string description) -> option {
  return option(_state->app_->add_option(std::move(name), target, std::move(description)));
}

auto command::add_option(std::string name, unsigned long long& target, std::string description) -> option {
  return option(_state->app_->add_option(std::move(name), target, std::move(description)));
}

auto command::add_option(std::string name, std::optional<unsigned long>& target, std::string description) -> option {
  return option(_state->app_->add_option(std::move(name), target, std::move(description)));
}

auto command::add_option(std::string name, std::optional<unsigned long long>& target, std::string description) -> option {
  return option(_state->app_->add_option(std::move(name), target, std::move(description)));
}

auto command::add_option(std::string name, std::vector<std::string>& target, std::string description) -> option {
  return option(_state->app_->add_option(std::move(name), target, std::move(description)));
}

auto command::parse(std::span<const std::string_view> arguments) -> std::expected<void, parse_exit> {
  std::vector<std::string> storage;
  storage.reserve(arguments.size() + 1U);
  storage.emplace_back(_state->app_->get_name());
  for (const auto argument : arguments) {
    storage.emplace_back(argument);
  }
  std::vector<const char*> argv;
  argv.reserve(storage.size());
  for (const auto& token : storage) {
    argv.push_back(token.c_str());
  }

  try {
    _state->app_->parse(static_cast<int>(argv.size()), argv.data());
  } catch (const CLI::ParseError& failure) {
    std::ostringstream out;
    std::ostringstream err;
    const auto         code = _state->app_->exit(failure, out, err);
    if (code == 0) {
      return std::unexpected(parse_exit{.help_ = true, .message_ = without_trailing_newlines(out.str())});
    }
    return std::unexpected(parse_exit{.help_ = false, .message_ = without_trailing_newlines(err.str())});
  }
  return {};
}

} // namespace centurion::argparse
