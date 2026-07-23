#include <catch2/catch_test_macros.hpp>

import std;
import etc.argpcli;

namespace {

namespace cli = etc::argpcli;

constexpr auto tree = cli::cmd({
    .name_ = "tool",
    .summary_ = "A driven tool",
    .options_ = cli::options(cli::opt({.long_name_ = "--name",
                                       .description_ = "Required identity",
                                       .value_ = cli::value_kind::text,
                                       .action_ = cli::option_action::set,
                                       .required_ = true}),
                             cli::opt({.long_name_ = "--verbose",
                                       .short_name_ = 'v',
                                       .description_ = "Chatty",
                                       .value_ = cli::value_kind::boolean,
                                       .action_ = cli::option_action::count})),
    .cmds_ = cli::cmds(
        cli::cmd({
            .name_ = "run",
            .summary_ = "Run a target",
            .positionals_ = cli::positionals(cli::pos({.name_ = "target",
                                                       .description_ = "Target to run",
                                                       .value_ = cli::value_kind::signed_integer,
                                                       .required_ = true})),
        }),
        cli::cmd({.name_ = "task", .summary_ = "Task group"})),
});

template <std::size_t Count>
auto parsed(std::array<std::string_view, Count> const& storage) {
  return cli::parse<tree>(cli::borrowed_arguments::from_arguments(storage));
}

TEST_CASE("an undeclared --help or -h is a help request, not a failure", "[driver][help]") {
  constexpr std::array<std::string_view, 1> long_form{"--help"};
  auto const long_state = parsed(long_form);
  CHECK_FALSE(long_state.failed());
  CHECK(long_state.help_requested());

  constexpr std::array<std::string_view, 1> short_form{"-h"};
  CHECK(parsed(short_form).help_requested());

  // Help wins even when enforcement would otherwise reject the input: --name
  // is required and absent, yet help renders.
  constexpr std::array<std::string_view, 2> sub_help{"run", "--help"};
  auto const sub_state = parsed(sub_help);
  CHECK(sub_state.help_requested());
  CHECK_FALSE(sub_state.failed());
  CHECK(sub_state.command_index() == cli::find_command<tree>("run"));

  // A genuinely unknown option still fails.
  constexpr std::array<std::string_view, 1> unknown{"--nope"};
  CHECK(parsed(unknown).failed());
}

TEST_CASE("declared help spellings win over the convention", "[driver][help]") {
  constexpr auto owns_help = cli::cmd({
      .name_ = "owner",
      .summary_ = "Declares --help itself",
      .options_ = cli::options(cli::opt({.long_name_ = "--help",
                                         .description_ = "Custom help",
                                         .value_ = cli::value_kind::boolean,
                                         .action_ = cli::option_action::set_true})),
  });
  constexpr std::array<std::string_view, 1> typed{"--help"};
  auto const state = cli::parse<owns_help>(cli::borrowed_arguments::from_arguments(typed));
  CHECK_FALSE(state.failed());
  CHECK_FALSE(state.help_requested());
  CHECK(state.option_present(0, 0));
}

TEST_CASE("describe renders each failure category as prose", "[driver]") {
  constexpr std::array<std::string_view, 3> unknown_cmd{"--name", "x", "zzz"};
  CHECK(cli::describe<tree>(parsed(unknown_cmd).error()) == "unknown command 'zzz'");

  constexpr std::array<std::string_view, 1> unknown_long{"--frmat"};
  CHECK(cli::describe<tree>(parsed(unknown_long).error()) == "unknown option '--frmat'");

  constexpr std::array<std::string_view, 1> unknown_short{"-z"};
  CHECK(cli::describe<tree>(parsed(unknown_short).error()) == "unknown option '-z'");

  constexpr std::array<std::string_view, 1> missing_value{"--name"};
  CHECK(cli::describe<tree>(parsed(missing_value).error()) == "option '--name' expects a value");

  constexpr std::array<std::string_view, 1> flag_value{"--verbose=3"};
  CHECK(cli::describe<tree>(parsed(flag_value).error()) ==
        "option '--verbose=3' does not take a value");

  constexpr std::array<std::string_view, 3> no_positional{"run", "--name", "x"};
  CHECK(cli::describe<tree>(parsed(no_positional).error()) == "missing required 'target'");

  constexpr std::array<std::string_view, 1> bare{"--verbose"};
  CHECK(cli::describe<tree>(parsed(bare).error()) == "missing required option '--name'");

  CHECK(cli::describe<tree>(cli::parse_error{}).empty());
}

// The remaining `describe` arms render text a user reads on a failed
// invocation, so each needs its own assertion — a wrong message here ships.
// Coverage flagged these as the unexercised arms of the switch.

TEST_CASE("describe renders surplus operands and store exhaustion", "[driver][diagnostic]") {
  // `run` declares exactly one positional, so a second operand is surplus.
  constexpr std::array<std::string_view, 5> surplus{"--name", "x", "run", "1", "2"};
  auto const too_many = parsed(surplus);
  REQUIRE(too_many.error().category() == cli::parse_error_category::too_many_positionals);
  CHECK(cli::describe<tree>(too_many.error()) == "unexpected argument '2'");

  // A two-slot option store overflows on the third recorded occurrence.
  constexpr std::array<std::string_view, 4> repeated{"--name", "x", "-v", "-v"};
  auto const overflowed = cli::parse<tree, cli::default_path_depth, 2>(
      cli::borrowed_arguments::from_arguments(repeated));
  REQUIRE(overflowed.error().category() == cli::parse_error_category::capacity_exceeded);
  CHECK(cli::describe<tree>(overflowed.error()) == "too many occurrences near '-v'");
}

TEST_CASE("describe renders every constraint kind with its members", "[driver][diagnostic]") {
  constexpr auto constrained = cli::cmd({
      .name_ = "grouped",
      .summary_ = "Constraint diagnostics",
      .options_ = cli::options(cli::opt({.long_name_ = "--alpha",
                                         .description_ = "First",
                                         .value_ = cli::value_kind::boolean,
                                         .action_ = cli::option_action::set_true}),
                               cli::opt({.long_name_ = "--beta",
                                         .description_ = "Second",
                                         .value_ = cli::value_kind::boolean,
                                         .action_ = cli::option_action::set_true})),
      .constraints_ = cli::constraints(cli::constraint({
          .kind_ = cli::constraint_kind::mutual_exclusion,
          .name_ = "output",
          .members_ = cli::members("--alpha", "--beta"),
      })),
  });
  static_assert(cli::valid(constrained));

  constexpr std::array<std::string_view, 2> both{"--alpha", "--beta"};
  auto const excluded = cli::parse<constrained>(cli::borrowed_arguments::from_arguments(both));
  REQUIRE(excluded.error().category() == cli::parse_error_category::constraint_violation);
  CHECK(cli::describe<constrained>(excluded.error()) ==
        "options --alpha, --beta are mutually exclusive");

  constexpr auto quorum = cli::cmd({
      .name_ = "quorum",
      .summary_ = "Quorum diagnostics",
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
  static_assert(cli::valid(quorum));

  constexpr std::array<std::string_view, 0> none{};
  auto const missing = cli::parse<quorum>(cli::borrowed_arguments::from_arguments(none));
  REQUIRE(missing.error().constraint_index() == 0); // at_least_one fires first
  CHECK(cli::describe<quorum>(missing.error()) == "at least one of --alpha, --beta is required");

  constexpr std::array<std::string_view, 2> two{"--alpha", "--beta"};
  auto const excess = cli::parse<quorum>(cli::borrowed_arguments::from_arguments(two));
  REQUIRE(excess.error().constraint_index() == 1); // exactly_one rejects two
  CHECK(cli::describe<quorum>(excess.error()) == "exactly one of --alpha, --beta is required");
}

// ---------------------------------------------------------------------------
// describe(option_action_error): the typed-conversion counterpart
// ---------------------------------------------------------------------------

constexpr auto typed_tree = cli::cmd({
    .name_ = "typed",
    .summary_ = "Typed conversion diagnostics",
    .options_ = cli::options(
        cli::opt({.long_name_ = "--jobs",
                  .description_ = "Worker count",
                  .value_ = cli::value_kind::signed_integer,
                  .action_ = cli::option_action::set,
                  .minimum_ = 1,
                  .maximum_ = 64}),
        cli::opt({.long_name_ = "--depth",
                  .description_ = "Recursion depth",
                  .value_ = cli::value_kind::signed_integer,
                  .action_ = cli::option_action::set,
                  .minimum_ = 1}),
        cli::opt({.long_name_ = "--port",
                  .description_ = "Listen port",
                  .value_ = cli::value_kind::unsigned_integer,
                  .action_ = cli::option_action::set,
                  .maximum_ = 65535U}),
        cli::opt({.long_name_ = "--mode",
                  .description_ = "Output mode",
                  .value_ = cli::value_kind::choice,
                  .action_ = cli::option_action::set,
                  .completion_ = cli::choice_completion("json", "text")}),
        cli::opt({.long_name_ = "--tag",
                  .description_ = "Tags",
                  .value_ = cli::value_kind::text,
                  .action_ = cli::option_action::append}),
        cli::opt({.long_name_ = "--verbose",
                  .short_name_ = 'v',
                  .description_ = "Chatty",
                  .value_ = cli::value_kind::boolean,
                  .action_ = cli::option_action::count})),
});
static_assert(cli::valid(typed_tree));

template <std::size_t Count>
auto typed_state(std::array<std::string_view, Count> const& storage) {
  return cli::parse<typed_tree>(cli::borrowed_arguments::from_arguments(storage));
}

TEST_CASE("describe renders an out-of-range value with its declared bounds",
          "[driver][diagnostic][typed]") {
  SECTION("both bounds") {
    std::array<std::string_view, 1> tokens{"--jobs=99"};
    auto const applied =
        cli::apply_option_action<typed_tree, 0, 0>(typed_state(tokens).options().occurrences());
    REQUIRE_FALSE(applied.has_value());
    CHECK(cli::describe<typed_tree>(applied.error()) ==
          "value out of range for '--jobs' (expected 1 to 64)");
  }
  SECTION("only a minimum") {
    std::array<std::string_view, 1> tokens{"--depth=0"};
    auto const applied =
        cli::apply_option_action<typed_tree, 0, 1>(typed_state(tokens).options().occurrences());
    REQUIRE_FALSE(applied.has_value());
    CHECK(cli::describe<typed_tree>(applied.error()) ==
          "value out of range for '--depth' (expected at least 1)");
  }
  SECTION("only a maximum, rendered in the unsigned domain") {
    std::array<std::string_view, 1> tokens{"--port=65536"};
    auto const applied =
        cli::apply_option_action<typed_tree, 0, 2>(typed_state(tokens).options().occurrences());
    REQUIRE_FALSE(applied.has_value());
    CHECK(cli::describe<typed_tree>(applied.error()) ==
          "value out of range for '--port' (expected at most 65535)");
  }
}

TEST_CASE("describe distinguishes the conversion failure kinds",
          "[driver][diagnostic][typed]") {
  SECTION("not a number at all") {
    std::array<std::string_view, 1> tokens{"--jobs=lots"};
    auto const applied =
        cli::apply_option_action<typed_tree, 0, 0>(typed_state(tokens).options().occurrences());
    REQUIRE_FALSE(applied.has_value());
    CHECK(cli::describe<typed_tree>(applied.error()) ==
          "invalid value for '--jobs': not a valid value");
  }
  SECTION("beyond the destination type, distinct from the declared range") {
    std::array<std::string_view, 1> tokens{"--port=99999999999999999999"};
    auto const applied =
        cli::apply_option_action<typed_tree, 0, 2>(typed_state(tokens).options().occurrences());
    REQUIRE_FALSE(applied.has_value());
    CHECK(cli::describe<typed_tree>(applied.error()) ==
          "invalid value for '--port': out of range for its type");
  }
  SECTION("not a declared choice") {
    std::array<std::string_view, 1> tokens{"--mode=yaml"};
    auto const applied =
        cli::apply_option_action<typed_tree, 0, 3>(typed_state(tokens).options().occurrences());
    REQUIRE_FALSE(applied.has_value());
    CHECK(cli::describe<typed_tree>(applied.error()) ==
          "invalid value for '--mode': not one of the permitted choices");
  }
}

TEST_CASE("describe renders append capacity and counter overflow",
          "[driver][diagnostic][typed]") {
  SECTION("more values than the caller's storage holds") {
    std::array<std::string_view, 2> tokens{"--tag=a", "--tag=b"};
    std::array<std::string_view, 1> storage{};
    auto const applied = cli::apply_option_action<typed_tree, 0, 4>(
        typed_state(tokens).options().occurrences(), storage);
    REQUIRE_FALSE(applied.has_value());
    CHECK(cli::describe<typed_tree>(applied.error()) ==
          "too many values for '--tag' (room for 1, got 2)");
  }
  SECTION("more occurrences than a bounded counter can represent") {
    // Reaching this category through a real parse needs more occurrences than
    // the narrowest counter can hold (256 for a uint8_t), which the occurrence
    // store would reject first as capacity_exceeded. Detection is covered in
    // the boolean/count suite; what is under test here is the rendering, so the
    // error is stated directly.
    cli::option_action_error const overflow{
        .category_ = cli::option_action_error_category::counter_overflow,
        .command_index_ = 0,
        .option_index_ = 5,
        .matched_count_ = 300,
        .counter_limit_ = 255,
    };
    CHECK(cli::describe<typed_tree>(overflow) ==
          "too many occurrences of '--verbose' (at most 255)");
  }
}

TEST_CASE("describe names a positional as readily as an option",
          "[driver][diagnostic][typed]") {
  constexpr auto positional_tree = cli::cmd({
      .name_ = "steps",
      .summary_ = "Bounded positional",
      .positionals_ = cli::positionals(cli::pos({.name_ = "count",
                                                 .description_ = "Repetitions",
                                                 .value_ = cli::value_kind::signed_integer,
                                                 .required_ = false,
                                                 .minimum_ = 1,
                                                 .maximum_ = 100})),
  });
  static_assert(cli::valid(positional_tree));

  std::array<std::string_view, 1> tokens{"0"};
  auto const state =
      cli::parse<positional_tree>(cli::borrowed_arguments::from_arguments(tokens));
  auto const bound = cli::bind_result<positional_tree, 0>(state);
  REQUIRE_FALSE(bound.has_value());
  CHECK(cli::describe<positional_tree>(bound.error()) ==
        "value out of range for 'count' (expected 1 to 100)");
}

TEST_CASE("run composes parse, help, diagnostics, and dispatch", "[driver]") {
  cli::dispatcher<tree> handlers;
  using state_type = decltype(handlers)::state_type;

  std::int64_t seen_target = 0;
  auto on_run = [&](state_type const& state) -> int {
    auto bound = cli::bind_result<tree, cli::find_command<tree>("run")>(state);
    REQUIRE(bound.has_value());
    seen_target = std::get<0>(*bound);
    return 0;
  };
  handlers.on<cli::find_command<tree>("run")>(on_run);

  auto drive = [&](std::span<std::string_view const> tokens, std::ostream& out,
                   std::ostream& err) {
    return cli::run<tree>(handlers, cli::borrowed_arguments::from_arguments(tokens), out, err);
  };

  std::ostringstream out;
  std::ostringstream err;

  // Happy path: handler runs, gets the typed positional, exit 0.
  constexpr std::array<std::string_view, 4> good{"run", "--name", "demo", "42"};
  CHECK(drive(good, out, err) == 0);
  CHECK(seen_target == 42);

  // Help request: page to out, exit 0.
  constexpr std::array<std::string_view, 1> help{"--help"};
  CHECK(drive(help, out, err) == 0);
  CHECK(out.str().starts_with("usage: tool"));

  // Parse failure: diagnostic to err, exit 2.
  constexpr std::array<std::string_view, 1> bad{"--nope"};
  CHECK(drive(bad, out, err) == 2);
  CHECK(err.str() == "unknown option '--nope'\n");

  // A bare command group with no handler prints its own page, exit 2.
  std::ostringstream group_out;
  constexpr std::array<std::string_view, 3> group{"task", "--name", "x"};
  CHECK(drive(group, group_out, err) == 2);
  CHECK(group_out.str().starts_with("usage: tool task"));
}

TEST_CASE("bind_result fills options and positionals with one call", "[driver][bind]") {
  constexpr std::array<std::string_view, 5> typed{"run", "--name", "demo", "-vv", "7"};
  auto const state = parsed(typed);
  REQUIRE_FALSE(state.failed());

  // The root tuple: (--name text, --verbose counted-as-presence).
  auto const root = cli::bind_result<tree, 0>(state);
  REQUIRE(root.has_value());
  CHECK(std::get<0>(*root) == "demo");
  CHECK(std::get<1>(*root) == true);

  // The run tuple: one signed positional.
  auto const run = cli::bind_result<tree, cli::find_command<tree>("run")>(state);
  REQUIRE(run.has_value());
  CHECK(std::get<0>(*run) == 7);

  // A failing conversion reports the positional with option_index_ == npos.
  constexpr std::array<std::string_view, 4> bad{"run", "--name", "x", "seven"};
  auto const bad_state = parsed(bad);
  REQUIRE_FALSE(bad_state.failed());
  auto const bad_bind = cli::bind_result<tree, cli::find_command<tree>("run")>(bad_state);
  REQUIRE_FALSE(bad_bind.has_value());
  CHECK(bad_bind.error().category_ == cli::option_action_error_category::conversion_failed);
  CHECK(bad_bind.error().option_index_ == cli::npos);
  CHECK(bad_bind.error().token_index_ == 3);
}

} // namespace
