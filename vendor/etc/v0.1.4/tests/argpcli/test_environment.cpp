#include <catch2/catch_test_macros.hpp>
#include <unistd.h> // POSIX: setenv, unsetenv

import std;
import etc.argpcli;

namespace {

namespace cli = etc::argpcli;

// An injectable environment fake: a fixed table of name/value pairs whose
// views outlive every parse state built from it (the entries are static).
struct fake_environment {
  std::span<std::pair<std::string_view, std::string_view> const> entries_{};

  constexpr auto operator()(std::string_view name) const -> std::optional<std::string_view> {
    for (auto const& [key, value] : entries_) {
      if (key == name) {
        return value;
      }
    }
    return std::nullopt;
  }
};

static_assert(cli::environment_lookup<fake_environment>);
static_assert(cli::environment_lookup<cli::process_environment>);

// A root with environment-backed options of each interesting shape: a
// defaulted set option, a required set option, a delimited append option, a
// valueless flag, and a subcommand inheriting them all.
constexpr auto tree = cli::cmd({
    .name_ = "tool",
    .summary_ = "Environment fallback",
    .options_ = cli::options(cli::opt({.long_name_ = "--level",
                                       .description_ = "Log level",
                                       .value_ = cli::value_kind::text,
                                       .action_ = cli::option_action::set,
                                       .default_value_ = "info",
                                       .environment_name_ = "TOOL_LEVEL"}),
                             cli::opt({.long_name_ = "--token",
                                       .description_ = "Auth token",
                                       .value_ = cli::value_kind::text,
                                       .action_ = cli::option_action::set,
                                       .required_ = true,
                                       .environment_name_ = "TOOL_TOKEN"}),
                             cli::opt({.long_name_ = "--tag",
                                       .description_ = "Tags",
                                       .value_ = cli::value_kind::text,
                                       .action_ = cli::option_action::append,
                                       .environment_name_ = "TOOL_TAGS",
                                       .value_delimiter_ = ','}),
                             cli::opt({.long_name_ = "--verbose",
                                       .description_ = "Verbose",
                                       .value_ = cli::value_kind::boolean,
                                       .action_ = cli::option_action::set_true,
                                       .environment_name_ = "TOOL_VERBOSE"})),
    .cmds_ = cli::cmds(cli::cmd({.name_ = "run", .summary_ = "Run"})),
});
static_assert(cli::valid(tree));

constexpr std::array<std::pair<std::string_view, std::string_view>, 4> full_entries{{
    {"TOOL_LEVEL", "debug"},
    {"TOOL_TOKEN", "secret"},
    {"TOOL_TAGS", "a,,b,"},
    {"TOOL_VERBOSE", "1"},
}};
constexpr fake_environment full_environment{full_entries};

constexpr std::array<std::pair<std::string_view, std::string_view>, 1> token_entries{{
    {"TOOL_TOKEN", "secret"},
}};
constexpr fake_environment token_environment{token_entries};

template <std::size_t Count>
constexpr auto parsed(std::array<std::string_view, Count> const& storage,
                      fake_environment const& lookup) {
  return cli::parse<tree>(cli::borrowed_arguments::from_arguments(storage), lookup);
}

TEST_CASE("a set environment variable synthesizes one occurrence", "[environment]") {
  constexpr std::array<std::string_view, 0> none{};
  auto const state = parsed(none, full_environment);
  REQUIRE_FALSE(state.failed());

  // --level came from the environment: present with the variable's text.
  CHECK(state.option_count(0, 0) == 1);
  CHECK(state.option_value(0, 0) == "debug");

  auto const level = cli::apply_option_action<tree, 0, 0>(state.options().occurrences());
  REQUIRE(level.has_value());
  CHECK(level->present()); // env beats the default and reports presence
  CHECK(level->value() == "debug");
}

TEST_CASE("environment beats default, flag beats environment", "[environment]") {
  // Default only: no flag, no variable.
  constexpr std::array<std::string_view, 0> none{};
  auto const defaulted = parsed(none, token_environment);
  REQUIRE_FALSE(defaulted.failed());
  auto const from_default = cli::apply_option_action<tree, 0, 0>(defaulted.options().occurrences());
  REQUIRE(from_default.has_value());
  CHECK_FALSE(from_default->present());
  CHECK(from_default->value() == "info");

  // Flag typed: the environment is not consulted for that option.
  constexpr std::array<std::string_view, 1> typed{"--level=warn"};
  auto const flagged = parsed(typed, full_environment);
  REQUIRE_FALSE(flagged.failed());
  CHECK(flagged.option_count(0, 0) == 1);
  CHECK(flagged.option_value(0, 0) == "warn");
}

TEST_CASE("a required option is satisfied through the environment", "[environment]") {
  constexpr std::array<std::string_view, 0> none{};
  REQUIRE_FALSE(parsed(none, token_environment).failed());

  // Without the variable the requirement fails as usual.
  constexpr fake_environment empty_environment{};
  auto const missing = parsed(none, empty_environment);
  REQUIRE(missing.failed());
  CHECK(missing.error().category() == cli::parse_error_category::missing_required_option);
  CHECK(missing.error().command_index() == 0);
  CHECK(missing.error().option_index() == 1);
}

TEST_CASE("a delimited environment list appends one value per segment", "[environment]") {
  constexpr std::array<std::string_view, 0> none{};
  auto const state = parsed(none, full_environment);
  REQUIRE_FALSE(state.failed());

  std::array<std::string_view, 4> storage{};
  auto const tags = cli::apply_option_action<tree, 0, 2>(state.options().occurrences(), storage);
  REQUIRE(tags.has_value());
  CHECK(tags->present());
  REQUIRE(tags->values().size() == 2); // empty segments of "a,,b," are skipped
  CHECK(tags->values()[0] == "a");
  CHECK(tags->values()[1] == "b");
}

TEST_CASE("a valueless flag triggers on the variable's presence", "[environment]") {
  constexpr std::array<std::string_view, 0> none{};
  auto const state = parsed(none, full_environment);
  REQUIRE_FALSE(state.failed());

  auto const verbose = cli::apply_option_action<tree, 0, 3>(state.options().occurrences());
  REQUIRE(verbose.has_value());
  CHECK(verbose->present());
  CHECK(verbose->value() == true);
}

TEST_CASE("inherited environment options apply at a subcommand", "[environment]") {
  constexpr std::array<std::string_view, 1> sub{"run"};
  auto const state = parsed(sub, full_environment);
  REQUIRE_FALSE(state.failed());
  CHECK(state.command_index() == 1);
  CHECK(state.option_value(0, 0) == "debug"); // recorded under the declaring ancestor
}

TEST_CASE("a help request suppresses the environment fallback", "[environment]") {
  constexpr std::array<std::string_view, 1> help{"--help"};
  auto const state = parsed(help, full_environment);
  REQUIRE_FALSE(state.failed());
  CHECK(state.help_requested());
  CHECK(state.option_count(0, 0) == 0); // nothing synthesized
}

TEST_CASE("the default overload reads the real process environment", "[environment]") {
  // Inject a known value directly into the process environment; the plain
  // parse overload must pick it up through process_environment.
  ::setenv("TOOL_TOKEN", "from-process", 1);
  ::setenv("TOOL_LEVEL", "trace", 1);

  constexpr std::array<std::string_view, 0> none{};
  auto const state = cli::parse<tree>(cli::borrowed_arguments::from_arguments(none));

  // The synthesized values borrow the environment's storage: copy them out
  // before unsetting the variables, then clean up before any CHECK.
  bool const failed = state.failed();
  std::string const token{state.option_value(0, 1)};
  std::string const level{state.option_value(0, 0)};
  ::unsetenv("TOOL_TOKEN");
  ::unsetenv("TOOL_LEVEL");

  REQUIRE_FALSE(failed);
  CHECK(token == "from-process");
  CHECK(level == "trace");
}

TEST_CASE("the default lookup keeps parse constant-evaluable", "[environment]") {
  // process_environment reports every variable unset during constant
  // evaluation, so a constexpr parse sees defaults and requiredness exactly as
  // before the fallback existed.
  constexpr std::array<std::string_view, 2> typed{"--token", "t"};
  static_assert(!cli::parse<tree>(cli::borrowed_arguments::from_arguments(typed)).failed());
  constexpr std::array<std::string_view, 0> none{};
  static_assert(cli::parse<tree>(cli::borrowed_arguments::from_arguments(none)).error().category() ==
                cli::parse_error_category::missing_required_option);
}

} // namespace
