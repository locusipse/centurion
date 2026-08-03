/**
 * @file
 * @brief Defines terminal-local control recognition and completion.
 *
 * REPL and TUI input paths use this module for controls such as detach and local completion that must never be sent to
 * the daemon as console commands or chat text.
 * @see centurion.cli.repl
 * @see centurion.cli.tui_controls
 */
export module centurion.cli.local_controls;

import std;

namespace centurion::cli {
namespace {

auto trim_ascii_whitespace(std::string_view input) noexcept -> std::string_view {
  constexpr std::string_view whitespace = " \t\n\r\f\v";
  const auto                 begin      = input.find_first_not_of(whitespace);
  if (begin == std::string_view::npos)
    return {};
  return input.substr(begin, input.find_last_not_of(whitespace) - begin + 1U);
}

} // namespace

/**
 * @brief Classify the three exact client-local detach controls.
 * @param input Complete interactive input, optionally surrounded by ASCII whitespace.
 * @return True only for `/quit`, `/exit`, or compatibility `:quit`.
 */
export auto is_local_detach_input(std::string_view input) noexcept -> bool {
  const auto normalized = trim_ascii_whitespace(input);
  return normalized == "/quit" || normalized == "/exit" || normalized == ":quit";
}

/**
 * @brief Complete explicitly documented local controls without consulting the daemon catalog.
 * @param input Current unsubmitted input.
 * @return Sorted local controls whose exact spelling begins with `input`.
 */
export auto local_control_completions(std::string_view input) -> std::vector<std::string> {
  constexpr auto           controls = std::array<std::string_view, 3>{"/exit", "/quit", ":quit"};
  std::vector<std::string> result;
  for (const auto control : controls) {
    if (control.starts_with(input))
      result.emplace_back(control);
  }
  return result;
}

} // namespace centurion::cli
