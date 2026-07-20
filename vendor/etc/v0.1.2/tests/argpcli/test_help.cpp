#include <catch2/catch_test_macros.hpp>

import std;
import etc.argpcli;

namespace {

namespace cli = etc::argpcli;

constexpr auto tree = cli::cmd({
    .name_ = "tool",
    .summary_ = "A sample tool",
    .description_ = "Longer descriptive text.",
    .options_ = cli::options(cli::opt({.long_name_ = "--verbose",
                                       .short_name_ = 'v',
                                       .description_ = "Increase verbosity",
                                       .value_ = cli::value_kind::boolean,
                                       .action_ = cli::option_action::count}),
                             cli::opt({.long_name_ = "--format",
                                       .short_name_ = 'f',
                                       .description_ = "Select the output format",
                                       .value_ = cli::value_kind::choice,
                                       .action_ = cli::option_action::set,
                                       .default_value_ = "json",
                                       .completion_ = cli::choice_completion("json", "text")}),
                             cli::opt({.long_name_ = "--secret",
                                       .description_ = "Internal switch",
                                       .value_ = cli::value_kind::boolean,
                                       .action_ = cli::option_action::set_true,
                                       .visibility_ = cli::visibility::hidden}),
                             cli::opt({.long_name_ = "--legacy",
                                       .description_ = "Old switch",
                                       .value_ = cli::value_kind::boolean,
                                       .action_ = cli::option_action::set_true,
                                       .visibility_ = cli::visibility::deprecated})),
    .cmds_ = cli::cmds(
        cli::cmd({
            .name_ = "run",
            .summary_ = "Run a target",
            .aliases_ = cli::command_aliases("execute"),
            .positionals_ = cli::positionals(cli::pos({.name_ = "target",
                                                       .description_ = "Target to run",
                                                       .value_ = cli::value_kind::text,
                                                       .required_ = true,
                                                       .maximum_count_ = 1}),
                                             cli::pos({.name_ = "extras",
                                                       .description_ = "Extra values",
                                                       .value_ = cli::value_kind::text,
                                                       .required_ = false,
                                                       .maximum_count_ = 4})),
        }),
        cli::cmd({.name_ = "show", .summary_ = "Show things"})),
});

// ---------------------------------------------------------------------------
// The leaf page is verified byte-for-byte at compile time: rendering happens
// during constant evaluation, so a wrong page is a build failure, not a test
// failure.
// ---------------------------------------------------------------------------

constexpr std::string_view expected_run_page =
    "usage: tool run [options] <target> [extras]...\n"
    "\n"
    "Run a target\n"
    "\n"
    "options:\n"
    "  -v, --verbose           Increase verbosity\n"
    "  -f, --format <value>    Select the output format [default: json]\n"
    "  --legacy                Old switch (deprecated)\n"
    "\n"
    "positionals:\n"
    "  target    Target to run\n"
    "  extras    Extra values\n";
static_assert(cli::help_page<tree, cli::find_command<tree>("run")>.view() == expected_run_page);

// The root page carries every section: usage with [options] and <command>,
// summary, description, aliased child labels, value-bearing option labels,
// defaults, and deprecation notes — while hidden options never render.
constexpr auto root_page = cli::help_page<tree, 0>.view();
static_assert(root_page.starts_with("usage: tool [options] <command>\n"));
static_assert(root_page.find("\nA sample tool\n") != std::string_view::npos);
static_assert(root_page.find("\nLonger descriptive text.\n") != std::string_view::npos);
static_assert(root_page.find("\ncommands:\n") != std::string_view::npos);
static_assert(root_page.find("run, execute    Run a target\n") != std::string_view::npos);
static_assert(root_page.find("\noptions:\n") != std::string_view::npos);
static_assert(root_page.find("-v, --verbose") != std::string_view::npos);
static_assert(root_page.find("-f, --format <value>    Select the output format [default: json]\n") !=
              std::string_view::npos);
static_assert(root_page.find("  --legacy") != std::string_view::npos);
static_assert(root_page.find("Old switch (deprecated)\n") != std::string_view::npos);
static_assert(root_page.find("--secret") == std::string_view::npos);

// A leaf command with no local surface still renders the options it inherits
// — help and completion describe the same reachable set.
static_assert(cli::help_page<tree, cli::find_command<tree>("show")>.view() ==
              "usage: tool show [options]\n"
              "\n"
              "Show things\n"
              "\n"
              "options:\n"
              "  -v, --verbose           Increase verbosity\n"
              "  -f, --format <value>    Select the output format [default: json]\n"
              "  --legacy                Old switch (deprecated)\n");

TEST_CASE("help_for pairs a runtime command index with its static page", "[help]") {
  CHECK(cli::help_for<tree>(0) == root_page);
  CHECK(cli::help_for<tree>(cli::find_command<tree>("run")) == expected_run_page);
  CHECK(cli::help_for<tree>(tree.size()).empty());
  CHECK(cli::help_for<tree>(cli::npos).empty());
}

TEST_CASE("the page table holds one page per pre-order command", "[help]") {
  CHECK(cli::help_pages<tree>.size() == tree.size());
  for (auto const page : cli::help_pages<tree>) {
    CHECK(page.starts_with("usage: tool"));
  }
}

} // namespace
