#include <catch2/catch_test_macros.hpp>

import std;
import etc.argpcli;

namespace {

namespace cli = etc::argpcli;

// A root with a required option, a mutual-exclusion group, and a subcommand,
// so requiredness is enforced locally and through inheritance.
constexpr auto tree = cli::cmd({
    .name_ = "tool",
    .summary_ = "Enforced tool",
    .options_ = cli::options(cli::opt({.long_name_ = "--name",
                                       .description_ = "Required identity",
                                       .value_ = cli::value_kind::text,
                                       .action_ = cli::option_action::set,
                                       .required_ = true}),
                             cli::opt({.long_name_ = "--json",
                                       .description_ = "JSON output",
                                       .value_ = cli::value_kind::boolean,
                                       .action_ = cli::option_action::set_true}),
                             cli::opt({.long_name_ = "--text",
                                       .description_ = "Text output",
                                       .value_ = cli::value_kind::boolean,
                                       .action_ = cli::option_action::set_true})),
    .constraints_ = cli::constraints(cli::constraint({
        .kind_ = cli::constraint_kind::mutual_exclusion,
        .name_ = "output",
        .members_ = cli::members("--json", "--text"),
    })),
    .cmds_ = cli::cmds(cli::cmd({.name_ = "run", .summary_ = "Run"})),
});
static_assert(cli::valid(tree));

template <std::size_t Count>
constexpr auto parsed(std::array<std::string_view, Count> const& storage) {
  return cli::parse<tree>(cli::borrowed_arguments::from_arguments(storage));
}

TEST_CASE("a missing required option fails the parse with its indices", "[enforce]") {
  constexpr std::array<std::string_view, 1> bare{"--json"};
  auto const state = parsed(bare);
  REQUIRE(state.failed());
  CHECK(state.error().category() == cli::parse_error_category::missing_required_option);
  CHECK(state.error().command_index() == 0);
  CHECK(state.error().option_index() == 0);
  CHECK(state.error().token().empty());

  constexpr std::array<std::string_view, 2> supplied{"--name", "demo"};
  CHECK_FALSE(parsed(supplied).failed());
}

TEST_CASE("requiredness is inherited: the subcommand demands the root option", "[enforce]") {
  constexpr std::array<std::string_view, 1> sub{"run"};
  auto const state = parsed(sub);
  REQUIRE(state.failed());
  CHECK(state.error().category() == cli::parse_error_category::missing_required_option);
  CHECK(state.error().command_index() == 0);

  constexpr std::array<std::string_view, 3> sub_ok{"run", "--name", "demo"};
  CHECK_FALSE(parsed(sub_ok).failed());
}

TEST_CASE("mutual exclusion rejects two present members", "[enforce]") {
  constexpr std::array<std::string_view, 4> both{"--name", "demo", "--json", "--text"};
  auto const state = parsed(both);
  REQUIRE(state.failed());
  CHECK(state.error().category() == cli::parse_error_category::constraint_violation);
  CHECK(state.error().command_index() == 0);
  CHECK(state.error().constraint_index() == 0);

  constexpr std::array<std::string_view, 3> one{"--name", "demo", "--json"};
  CHECK_FALSE(parsed(one).failed());
}

TEST_CASE("stream-order failures keep precedence over enforcement", "[enforce]") {
  // The unknown option is reported even though --name is also missing.
  constexpr std::array<std::string_view, 1> unknown{"--nope"};
  auto const state = parsed(unknown);
  REQUIRE(state.failed());
  CHECK(state.error().category() == cli::parse_error_category::unknown_long_option);
}

// at_least_one and exactly_one are judged the same way.
constexpr auto quorum_tree = cli::cmd({
    .name_ = "quorum",
    .summary_ = "Constraint kinds",
    .options_ = cli::options(cli::opt({.long_name_ = "--alpha",
                                       .description_ = "First",
                                       .value_ = cli::value_kind::boolean,
                                       .action_ = cli::option_action::set_true}),
                             cli::opt({.long_name_ = "--beta",
                                       .description_ = "Second",
                                       .value_ = cli::value_kind::boolean,
                                       .action_ = cli::option_action::set_true})),
    .constraints_ = cli::constraints(
        cli::constraint({.kind_ = cli::constraint_kind::at_least_one,
                         .name_ = "some",
                         .members_ = cli::members("--alpha", "--beta")}),
        cli::constraint({.kind_ = cli::constraint_kind::exactly_one,
                         .name_ = "one",
                         .members_ = cli::members("--alpha", "--beta")})),
});
static_assert(cli::valid(quorum_tree));

TEST_CASE("at_least_one and exactly_one enforce their counts", "[enforce]") {
  constexpr std::array<std::string_view, 0> none{};
  auto const empty_state = cli::parse<quorum_tree>(cli::borrowed_arguments::from_arguments(none));
  REQUIRE(empty_state.failed());
  CHECK(empty_state.error().category() == cli::parse_error_category::constraint_violation);
  CHECK(empty_state.error().constraint_index() == 0); // at_least_one fires first

  constexpr std::array<std::string_view, 2> both{"--alpha", "--beta"};
  auto const both_state = cli::parse<quorum_tree>(cli::borrowed_arguments::from_arguments(both));
  REQUIRE(both_state.failed());
  CHECK(both_state.error().constraint_index() == 1); // exactly_one rejects two

  constexpr std::array<std::string_view, 1> one{"--alpha"};
  CHECK_FALSE(cli::parse<quorum_tree>(cli::borrowed_arguments::from_arguments(one)).failed());
}

// Declared defaults land through apply_option_action when nothing was typed.
constexpr auto defaulted_tree = cli::cmd({
    .name_ = "defaults",
    .summary_ = "Defaulted options",
    .options_ = cli::options(cli::opt({.long_name_ = "--format",
                                       .description_ = "Output format",
                                       .value_ = cli::value_kind::choice,
                                       .action_ = cli::option_action::set,
                                       .default_value_ = "json",
                                       .completion_ = cli::choice_completion("json", "text")}),
                             cli::opt({.long_name_ = "--jobs",
                                       .description_ = "Worker count",
                                       .value_ = cli::value_kind::signed_integer,
                                       .action_ = cli::option_action::set,
                                       .default_value_ = "4"}),
                             cli::opt({.long_name_ = "--tag",
                                       .description_ = "Tags",
                                       .value_ = cli::value_kind::text,
                                       .action_ = cli::option_action::append,
                                       .default_value_ = "untagged"})),
});
static_assert(cli::valid(defaulted_tree));

TEST_CASE("absent options yield their declared defaults, not zeroes", "[enforce][default]") {
  constexpr std::array<std::string_view, 0> none{};
  auto const state = cli::parse<defaulted_tree>(cli::borrowed_arguments::from_arguments(none));
  REQUIRE_FALSE(state.failed());
  auto const occurrences = state.options().occurrences();

  auto const format = cli::apply_option_action<defaulted_tree, 0, 0>(occurrences);
  REQUIRE(format.has_value());
  CHECK_FALSE(format->present());
  CHECK(format->count() == 0);
  CHECK(format->value() == cli::choice_value{0}); // "json" is candidate 0

  auto const jobs = cli::apply_option_action<defaulted_tree, 0, 1>(occurrences);
  REQUIRE(jobs.has_value());
  CHECK(jobs->value() == 4);

  std::array<std::string_view, 2> storage{};
  auto const tags = cli::apply_option_action<defaulted_tree, 0, 2>(occurrences, storage);
  REQUIRE(tags.has_value());
  CHECK_FALSE(tags->present());
  REQUIRE(tags->values().size() == 1);
  CHECK(tags->values()[0] == "untagged");

  // A supplied value replaces the default and reports presence.
  constexpr std::array<std::string_view, 1> typed{"--format=text"};
  auto const typed_state =
      cli::parse<defaulted_tree>(cli::borrowed_arguments::from_arguments(typed));
  auto const chosen =
      cli::apply_option_action<defaulted_tree, 0, 0>(typed_state.options().occurrences());
  REQUIRE(chosen.has_value());
  CHECK(chosen->present());
  CHECK(chosen->value() == cli::choice_value{1}); // "text" is candidate 1
}

} // namespace
