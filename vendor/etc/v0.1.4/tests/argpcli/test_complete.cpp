#include <catch2/catch_test_macros.hpp>

import std;
import etc.argpcli;

namespace {

namespace cli = etc::argpcli;

constexpr auto tree = cli::cmd({
    .name_ = "tool",
    .summary_ = "A completable tool",
    .options_ = cli::options(cli::opt({.long_name_ = "--format",
                                       .short_name_ = 'f',
                                       .description_ = "Select the output format",
                                       .value_ = cli::value_kind::choice,
                                       .action_ = cli::option_action::set,
                                       .aliases_ = cli::option_aliases("--output"),
                                       .completion_ = cli::choice_completion("json", "text")}),
                             cli::opt({.long_name_ = "--secret",
                                       .description_ = "Internal switch",
                                       .value_ = cli::value_kind::boolean,
                                       .action_ = cli::option_action::set_true,
                                       .visibility_ = cli::visibility::hidden})),
    .cmds_ = cli::cmds(
        cli::cmd({
            .name_ = "run",
            .summary_ = "Run a target",
            .aliases_ = cli::command_aliases("execute"),
            .options_ = cli::options(cli::opt({.long_name_ = "--path",
                                               .description_ = "Input file",
                                               .value_ = cli::value_kind::text,
                                               .action_ = cli::option_action::set,
                                               .completion_ = cli::file_completion()}),
                                     cli::opt({.long_name_ = "--pick",
                                               .description_ = "Dynamic value",
                                               .value_ = cli::value_kind::text,
                                               .action_ = cli::option_action::set,
                                               .completion_ = cli::dynamic_completion("targets")}),
                                     cli::opt({.long_name_ = "--verbose",
                                               .description_ = "Chatty",
                                               .value_ = cli::value_kind::boolean,
                                               .action_ = cli::option_action::set_true}),
                                     cli::opt({.long_name_ = "--enabled",
                                               .description_ = "Explicit true/false",
                                               .value_ = cli::value_kind::boolean,
                                               .action_ = cli::option_action::set})),
        }),
        cli::cmd({.name_ = "show", .summary_ = "Show things"})),
});

constexpr auto no_tokens = cli::borrowed_arguments{};

template <std::size_t Count>
constexpr auto tokens(std::array<std::string_view, Count> const& storage)
    -> cli::borrowed_arguments {
  return cli::borrowed_arguments::from_arguments(storage);
}

// ---------------------------------------------------------------------------
// Completion is constexpr end to end: the queries below are evaluated during
// compilation, candidates aliasing the tree's static storage.
// ---------------------------------------------------------------------------

// An empty line lists every subcommand spelling, aliases included.
constexpr auto all_commands = cli::complete<tree>(no_tokens, "");
static_assert(all_commands.context_ == cli::completion_context::commands);
static_assert(all_commands.provider_ == cli::completion_provider::names);
static_assert(all_commands.size() == 3);
static_assert(all_commands[0] == "run" && all_commands[1] == "execute" &&
              all_commands[2] == "show");

// A word prefix narrows the spellings.
constexpr auto commands_r = cli::complete<tree>(no_tokens, "r");
static_assert(commands_r.size() == 1 && commands_r[0] == "run");
static_assert(cli::complete<tree>(no_tokens, "e").size() == 1);
static_assert(cli::complete<tree>(no_tokens, "z").empty());

// An option-shaped partial lists visible option spellings with aliases; hidden
// options never surface.
constexpr auto root_options = cli::complete<tree>(no_tokens, "-");
static_assert(root_options.context_ == cli::completion_context::options);
static_assert(root_options.size() == 2);
static_assert(root_options[0] == "--format" && root_options[1] == "--output");

// Options complete at the selected command, inherited spellings included.
constexpr std::array<std::string_view, 1> run_word{"run"};
constexpr auto run_options = cli::complete<tree>(tokens(run_word), "--");
static_assert(run_options.size() == 6);
static_assert(run_options[0] == "--path" && run_options[1] == "--pick" &&
              run_options[2] == "--verbose" && run_options[3] == "--enabled" &&
              run_options[4] == "--format" && run_options[5] == "--output");
static_assert(cli::complete<tree>(tokens(run_word), "--p").size() == 2);

// A preceding value-bearing option token completes its declared values.
constexpr std::array<std::string_view, 1> format_word{"--format"};
constexpr auto format_values = cli::complete<tree>(tokens(format_word), "");
static_assert(format_values.context_ == cli::completion_context::option_value);
static_assert(format_values.provider_ == cli::completion_provider::names);
static_assert(format_values.size() == 2);
static_assert(format_values[0] == "json" && format_values[1] == "text");
static_assert(cli::complete<tree>(tokens(format_word), "t").size() == 1);

// The alias spelling and the short spelling reach the same declaration.
constexpr std::array<std::string_view, 1> alias_word{"--output"};
static_assert(cli::complete<tree>(tokens(alias_word), "j").size() == 1);
constexpr std::array<std::string_view, 1> short_word{"-f"};
static_assert(cli::complete<tree>(tokens(short_word), "").size() == 2);

// The attached `--name=prefix` form completes the value part.
constexpr auto attached = cli::complete<tree>(no_tokens, "--format=te");
static_assert(attached.context_ == cli::completion_context::option_value);
static_assert(attached.size() == 1 && attached[0] == "text");

// Inherited value completion: the root option's values complete below `run`.
constexpr std::array<std::string_view, 2> run_format{"run", "--format"};
static_assert(cli::complete<tree>(tokens(run_format), "").size() == 2);

// File, directory, and dynamic sources hand off to the consumer instead of
// naming candidates.
constexpr std::array<std::string_view, 2> run_path{"run", "--path"};
constexpr auto path_values = cli::complete<tree>(tokens(run_path), "");
static_assert(path_values.context_ == cli::completion_context::option_value);
static_assert(path_values.provider_ == cli::completion_provider::files);
static_assert(path_values.empty());

constexpr std::array<std::string_view, 2> run_pick{"run", "--pick"};
constexpr auto pick_values = cli::complete<tree>(tokens(run_pick), "");
static_assert(pick_values.provider_ == cli::completion_provider::dynamic);
static_assert(pick_values.provider_name_ == "targets");

// A flag (set_true) consumes no value, so nothing follows it to complete as a
// value. A typed option no longer blocks subcommand candidates, because the
// parser permutes: `tool run --verbose <sub>` parses. `run` declares no
// children, so the command context is offered with nothing in it.
constexpr std::array<std::string_view, 2> run_verbose{"run", "--verbose"};
constexpr auto after_verbose = cli::complete<tree>(tokens(run_verbose), "");
static_assert(after_verbose.context_ == cli::completion_context::commands);
static_assert(after_verbose.empty());

// A boolean `set` option follows the grammar: it consumes a value, so the
// value context applies even though it declares no completion metadata.
constexpr std::array<std::string_view, 2> run_enabled{"run", "--enabled"};
constexpr auto enabled_values = cli::complete<tree>(tokens(run_enabled), "");
static_assert(enabled_values.context_ == cli::completion_context::option_value);
static_assert(enabled_values.provider_ == cli::completion_provider::none);
static_assert(enabled_values.empty());
constexpr std::array<std::string_view, 1> just_run{"run"};
static_assert(cli::complete<tree>(tokens(just_run), "--enabled=t").context_ ==
              cli::completion_context::option_value);

// A global option typed before the subcommand is consumed with its value, so
// subcommands are still offered after it: `tool --format json r<TAB>` completes
// to `run`, which is exactly what the parser now accepts.
constexpr std::array<std::string_view, 2> format_value{"--format", "json"};
constexpr auto after_global = cli::complete<tree>(tokens(format_value), "r");
static_assert(after_global.context_ == cli::completion_context::commands);
static_assert(after_global.size() == 1 && after_global[0] == "run");

// A word the walk cannot consume still disables subcommand candidates: once an
// operand has been typed, no later word can select a subcommand.
constexpr std::array<std::string_view, 1> stray_word{"stray"};
static_assert(cli::complete<tree>(tokens(stray_word), "r").context_ ==
              cli::completion_context::none);

// A typed `--` terminator ends declaration-driven completion: what follows is
// positional, so neither option spellings nor values are offered.
constexpr std::array<std::string_view, 2> run_terminated{"run", "--"};
static_assert(cli::complete<tree>(tokens(run_terminated), "-").empty());
static_assert(cli::complete<tree>(tokens(run_terminated), "-").context_ ==
              cli::completion_context::none);
constexpr std::array<std::string_view, 3> terminated_then_word{"run", "--", "word"};
static_assert(cli::complete<tree>(tokens(terminated_then_word), "--pick").context_ ==
              cli::completion_context::none);

// Overflow is flagged, never silent.
constexpr auto overflowed = cli::complete<tree, 1>(no_tokens, "");
static_assert(overflowed.size() == 1 && overflowed.overflowed_);

TEST_CASE("completion results are usable through the runtime span accessor", "[complete]") {
  auto const result = cli::complete<tree>(no_tokens, "");
  REQUIRE(result.items().size() == 3);
  CHECK(result.items()[0] == "run");
  CHECK_FALSE(result.overflowed_);
}

} // namespace
