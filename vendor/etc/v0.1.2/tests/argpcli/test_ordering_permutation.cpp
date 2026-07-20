#include <catch2/catch_test_macros.hpp>

import std;
import etc.argpcli;

namespace {

namespace cli = etc::argpcli;

// ---------------------------------------------------------------------------
// GNU-style permutation: options are recognized wherever they appear, including
// after positional assignment has begun.
//
// The fixture mirrors the downstream shape that exposed the gap (centurion's
// `run show <id> --config-dir X`), so the acceptance cases are literal:
//
//   run (pre-order index 0)
//     options: 0 --config-dir/-C  set text   (inherited by both children)
//     show (pre-order index 1)
//       options: 0 --json/-j  set_true
//                1 --after/-a  set signed_integer
//                2 --tag/-t    append text
//       positionals: 0 id    (required, max 1)
//                    1 extra (optional, max 2 — variadic tail)
//     watch (pre-order index 2)
//       positionals: 0 id (required, max 1)
//
// Every test here states a *user-facing* command line and asserts the parse,
// rather than driving the option and positional stages in the order the
// implementation happens to run them. That distinction is the whole point: the
// original suite only ever wrote options before positionals, so a staged walk
// that could not see an option after a positional passed every test.
// ---------------------------------------------------------------------------

constexpr auto tree = cli::cmd({
    .name_ = "run",
    .summary_ = "Workflow runner",
    .options_ = cli::options(cli::opt({.long_name_ = "--config-dir",
                                       .short_name_ = 'C',
                                       .description_ = "Configuration directory",
                                       .value_ = cli::value_kind::text,
                                       .action_ = cli::option_action::set})),
    .cmds_ = cli::cmds(
        cli::cmd({
            .name_ = "show",
            .summary_ = "Show one run",
            .options_ = cli::options(
                cli::opt({.long_name_ = "--json",
                          .short_name_ = 'j',
                          .description_ = "JSON output",
                          .value_ = cli::value_kind::boolean,
                          .action_ = cli::option_action::set_true}),
                cli::opt({.long_name_ = "--after",
                          .short_name_ = 'a',
                          .description_ = "Start after revision",
                          .value_ = cli::value_kind::signed_integer,
                          .action_ = cli::option_action::set}),
                cli::opt({.long_name_ = "--tag",
                          .short_name_ = 't',
                          .description_ = "Tags",
                          .value_ = cli::value_kind::text,
                          .action_ = cli::option_action::append})),
            .positionals_ = cli::positionals(cli::pos({.name_ = "id",
                                                       .description_ = "Run identifier",
                                                       .value_ = cli::value_kind::text,
                                                       .required_ = true}),
                                             cli::pos({.name_ = "extra",
                                                       .description_ = "Extra operands",
                                                       .value_ = cli::value_kind::text,
                                                       .required_ = false,
                                                       .maximum_count_ = 2})),
        }),
        cli::cmd({
            .name_ = "watch",
            .summary_ = "Watch one run",
            .options_ = cli::options(cli::opt({.long_name_ = "--after",
                                               .short_name_ = 'a',
                                               .description_ = "Start after revision",
                                               .value_ = cli::value_kind::signed_integer,
                                               .action_ = cli::option_action::set})),
            .positionals_ = cli::positionals(cli::pos({.name_ = "id",
                                                       .description_ = "Run identifier",
                                                       .value_ = cli::value_kind::text,
                                                       .required_ = true})),
        })),
});
static_assert(cli::valid(tree));

constexpr std::size_t run_index = 0;
constexpr std::size_t show_index = 1;
constexpr std::size_t watch_index = 2;

// Option slots on `show`, and the inherited root slot.
constexpr std::size_t json_option = 0;
constexpr std::size_t after_option = 1;
constexpr std::size_t tag_option = 2;
constexpr std::size_t config_option = 0;

auto parsed(std::span<std::string_view const> tokens) {
  return cli::parse<tree>(cli::borrowed_arguments::from_arguments(tokens));
}

// ---------------------------------------------------------------------------
// Downstream acceptance: the exact command lines that failed before permutation
// ---------------------------------------------------------------------------

TEST_CASE("downstream acceptance: an option after the positional parses", "[permute][acceptance]") {
  std::array<std::string_view, 4> show{"show", "RUN-ID", "--config-dir", "X"};
  auto const state = parsed(show);

  REQUIRE_FALSE(state.failed());
  CHECK(state.command_index() == show_index);
  CHECK(state.positional_value(0) == "RUN-ID");
  CHECK(state.option_value(run_index, config_option) == "X");
}

TEST_CASE("downstream acceptance: a local and an inherited option after the positional",
          "[permute][acceptance]") {
  std::array<std::string_view, 6> watch{"watch", "RUN-ID", "--after", "2", "--config-dir", "X"};
  auto const state = parsed(watch);

  REQUIRE_FALSE(state.failed());
  CHECK(state.command_index() == watch_index);
  CHECK(state.positional_value(0) == "RUN-ID");
  CHECK(state.option_value(watch_index, 0) == "2");     // local --after
  CHECK(state.option_value(run_index, config_option) == "X"); // inherited --config-dir
}

TEST_CASE("downstream acceptance: the same shape against a sibling command",
          "[permute][acceptance]") {
  std::array<std::string_view, 6> tokens{"show", "RUN-ID", "--after", "2", "--config-dir", "X"};
  auto const state = parsed(tokens);

  REQUIRE_FALSE(state.failed());
  CHECK(state.positional_value(0) == "RUN-ID");
  CHECK(state.option_value(show_index, after_option) == "2");
  CHECK(state.option_value(run_index, config_option) == "X");
}

// ---------------------------------------------------------------------------
// Placement: an option before, after, and between positionals
// ---------------------------------------------------------------------------

TEST_CASE("an option is recognized after one positional", "[permute]") {
  std::array<std::string_view, 3> tokens{"show", "id-1", "--json"};
  auto const state = parsed(tokens);

  REQUIRE_FALSE(state.failed());
  CHECK(state.option_present(show_index, json_option));
  CHECK(state.positional_value(0) == "id-1");
  CHECK(state.positional_count(1) == 0);
}

TEST_CASE("an option is recognized between two positionals", "[permute]") {
  std::array<std::string_view, 4> tokens{"show", "id-1", "--json", "e1"};
  auto const state = parsed(tokens);

  REQUIRE_FALSE(state.failed());
  CHECK(state.option_present(show_index, json_option));
  CHECK(state.positional_value(0) == "id-1");
  CHECK(state.positional_value(1, 0) == "e1");
}

TEST_CASE("a value-taking option between positionals binds its own value", "[permute]") {
  // "2" is the option's value, not a positional; "e1" is the positional.
  std::array<std::string_view, 5> tokens{"show", "id-1", "--after", "2", "e1"};
  auto const state = parsed(tokens);

  REQUIRE_FALSE(state.failed());
  CHECK(state.option_value(show_index, after_option) == "2");
  CHECK(state.positional_value(0) == "id-1");
  CHECK(state.positional_count(1) == 1);
  CHECK(state.positional_value(1, 0) == "e1");
}

TEST_CASE("options before every positional keep working unchanged", "[permute][regression]") {
  std::array<std::string_view, 6> tokens{"show", "--json", "--after", "2", "id-1", "e1"};
  auto const state = parsed(tokens);

  REQUIRE_FALSE(state.failed());
  CHECK(state.option_present(show_index, json_option));
  CHECK(state.option_value(show_index, after_option) == "2");
  CHECK(state.positional_value(0) == "id-1");
  CHECK(state.positional_value(1, 0) == "e1");
}

TEST_CASE("short options and bundles are recognized after a positional", "[permute][short]") {
  SECTION("single short flag") {
    std::array<std::string_view, 3> tokens{"show", "id-1", "-j"};
    auto const state = parsed(tokens);
    REQUIRE_FALSE(state.failed());
    CHECK(state.option_present(show_index, json_option));
  }
  SECTION("short with a separate value") {
    std::array<std::string_view, 4> tokens{"show", "id-1", "-a", "7"};
    auto const state = parsed(tokens);
    REQUIRE_FALSE(state.failed());
    CHECK(state.option_value(show_index, after_option) == "7");
  }
  SECTION("bundle ending in a value-taker with an attached value") {
    std::array<std::string_view, 3> tokens{"show", "id-1", "-ja9"};
    auto const state = parsed(tokens);
    REQUIRE_FALSE(state.failed());
    CHECK(state.option_present(show_index, json_option));
    CHECK(state.option_value(show_index, after_option) == "9");
  }
}

TEST_CASE("an inherited ancestor option is recognized after a positional", "[permute][inherited]") {
  std::array<std::string_view, 4> tokens{"show", "id-1", "-C", "/etc"};
  auto const state = parsed(tokens);

  REQUIRE_FALSE(state.failed());
  CHECK(state.option_value(run_index, config_option) == "/etc");
  CHECK(state.positional_value(0) == "id-1");
}

TEST_CASE("a repeated append option accumulates across positionals", "[permute][append]") {
  std::array<std::string_view, 6> tokens{"show", "--tag", "a", "id-1", "--tag", "b"};
  auto const state = parsed(tokens);

  REQUIRE_FALSE(state.failed());
  REQUIRE(state.option_count(show_index, tag_option) == 2);
  CHECK(state.option_value(show_index, tag_option, 0) == "a");
  CHECK(state.option_value(show_index, tag_option, 1) == "b");
  CHECK(state.positional_value(0) == "id-1");
}

// ---------------------------------------------------------------------------
// Values that look like options, and the `--` terminator
// ---------------------------------------------------------------------------

TEST_CASE("an option value starting with '-' binds via an attached value", "[permute][dash-value]") {
  std::array<std::string_view, 3> tokens{"show", "id-1", "--tag=-weird"};
  auto const state = parsed(tokens);

  REQUIRE_FALSE(state.failed());
  CHECK(state.option_value(show_index, tag_option) == "-weird");
  CHECK(state.positional_value(0) == "id-1");
  CHECK(state.positional_count(1) == 0); // "-weird" was a value, never a positional
}

TEST_CASE("a separate option value binds the next whole token even when dash-led",
          "[permute][dash-value]") {
  // The documented separate-value rule: the token after a value-taking option is
  // its value whatever it looks like, so it is never re-recognized as an option.
  std::array<std::string_view, 4> tokens{"show", "id-1", "--tag", "-j"};
  auto const state = parsed(tokens);

  REQUIRE_FALSE(state.failed());
  CHECK(state.option_value(show_index, tag_option) == "-j");
  CHECK_FALSE(state.option_present(show_index, json_option)); // -j was consumed as a value
}

TEST_CASE("after '--' every token is positional verbatim, even dash-led ones",
          "[permute][terminator]") {
  std::array<std::string_view, 5> tokens{"show", "id-1", "--", "--json", "-x"};
  auto const state = parsed(tokens);

  REQUIRE_FALSE(state.failed());
  CHECK(state.terminated());
  CHECK(state.positional_value(0) == "id-1");
  REQUIRE(state.positional_count(1) == 2);
  CHECK(state.positional_value(1, 0) == "--json");
  CHECK(state.positional_value(1, 1) == "-x");
  CHECK_FALSE(state.option_present(show_index, json_option)); // never recognized as an option
}

TEST_CASE("a '--' terminator still works when it precedes every positional",
          "[permute][terminator][regression]") {
  std::array<std::string_view, 4> tokens{"show", "--json", "--", "-weird"};
  auto const state = parsed(tokens);

  REQUIRE_FALSE(state.failed());
  CHECK(state.option_present(show_index, json_option));
  CHECK(state.positional_value(0) == "-weird");
}

TEST_CASE("a lone '-' stays a positional wherever it appears", "[permute][dash]") {
  std::array<std::string_view, 4> tokens{"show", "id-1", "-", "--json"};
  auto const state = parsed(tokens);

  REQUIRE_FALSE(state.failed());
  CHECK(state.positional_value(0) == "id-1");
  CHECK(state.positional_value(1, 0) == "-");
  CHECK(state.option_present(show_index, json_option)); // still recognized after the '-'
}

// ---------------------------------------------------------------------------
// Errors: a dash-led token that matches nothing must NOT become a positional
// ---------------------------------------------------------------------------

TEST_CASE("an unknown long option after a positional is an option error", "[permute][error]") {
  std::array<std::string_view, 3> tokens{"show", "id-1", "--nope"};
  auto const state = parsed(tokens);

  REQUIRE(state.failed());
  CHECK(state.error().category() == cli::parse_error_category::unknown_long_option);
  CHECK(state.error().token() == "--nope");
  CHECK(state.error().token_index() == 2); // the original argument position
  // It must not have fallen through into the variadic positional slot.
  CHECK(state.positional_count(1) == 0);
}

TEST_CASE("an unknown short option after a positional is an option error", "[permute][error]") {
  std::array<std::string_view, 3> tokens{"show", "id-1", "-x"};
  auto const state = parsed(tokens);

  REQUIRE(state.failed());
  CHECK(state.error().category() == cli::parse_error_category::unknown_short_option);
  CHECK(state.error().short_name() == 'x');
  CHECK(state.positional_count(1) == 0);
}

TEST_CASE("a missing option value after a positional is an option error", "[permute][error]") {
  std::array<std::string_view, 3> tokens{"show", "id-1", "--after"};
  auto const state = parsed(tokens);

  REQUIRE(state.failed());
  CHECK(state.error().category() == cli::parse_error_category::missing_option_value);
}

TEST_CASE("an unexpected value on a flag after a positional is an option error",
          "[permute][error]") {
  std::array<std::string_view, 3> tokens{"show", "id-1", "--json=on"};
  auto const state = parsed(tokens);

  REQUIRE(state.failed());
  CHECK(state.error().category() == cli::parse_error_category::unexpected_option_value);
}

TEST_CASE("surplus positionals are still too_many when options are interleaved",
          "[permute][error]") {
  // id + extra(2) = 3 slots; the fourth operand is surplus even with options
  // written between the operands.
  std::array<std::string_view, 6> tokens{"show", "a", "--json", "b", "c", "d"};
  auto const state = parsed(tokens);

  REQUIRE(state.failed());
  CHECK(state.error().category() == cli::parse_error_category::too_many_positionals);
  CHECK(state.error().token() == "d");
  CHECK(state.error().token_index() == 5);
}

TEST_CASE("a missing required positional is still reported when options are present",
          "[permute][error]") {
  std::array<std::string_view, 4> tokens{"show", "--json", "--after", "2"};
  auto const state = parsed(tokens);

  REQUIRE(state.failed());
  CHECK(state.error().category() == cli::parse_error_category::missing_required_positional);
  CHECK(state.error().positional_index() == 0);
}

TEST_CASE("an unknown command is still classified ahead of positional surplus",
          "[permute][error][regression]") {
  // The root declares subcommands and no positionals, so a plain word there is an
  // unrecognized subcommand rather than a surplus operand — including when an
  // option was parsed before it.
  SECTION("bare word") {
    std::array<std::string_view, 1> tokens{"bogus"};
    auto const state = parsed(tokens);
    REQUIRE(state.failed());
    CHECK(state.error().category() == cli::parse_error_category::unknown_command);
    CHECK(state.error().token() == "bogus");
  }
  SECTION("after a recognized root option") {
    std::array<std::string_view, 3> tokens{"--config-dir", "X", "bogus"};
    auto const state = parsed(tokens);
    REQUIRE(state.failed());
    CHECK(state.error().category() == cli::parse_error_category::unknown_command);
    CHECK(state.error().token() == "bogus");
    CHECK(state.error().token_index() == 2);
  }
  SECTION("a word after '--' at the root is passthrough, not a command miss") {
    std::array<std::string_view, 2> tokens{"--", "bogus"};
    auto const state = parsed(tokens);
    REQUIRE(state.failed());
    // The root declares no positionals, so the passthrough operand is surplus.
    CHECK(state.error().category() == cli::parse_error_category::too_many_positionals);
  }
}

TEST_CASE("an option error still wins over a later positional error", "[permute][precedence]") {
  // --nope stops the walk; the surplus operands after it never displace it.
  std::array<std::string_view, 7> tokens{"show", "id", "--nope", "x", "y", "z", "w"};
  auto const state = parsed(tokens);

  REQUIRE(state.failed());
  CHECK(state.error().category() == cli::parse_error_category::unknown_long_option);
}

// ---------------------------------------------------------------------------
// Token indices refer to original argument positions
// ---------------------------------------------------------------------------

TEST_CASE("occurrence token indices are original argument positions", "[permute][indices]") {
  //  0      1       2        3    4       5
  // show  id-1  --after      2   e1   --json
  std::array<std::string_view, 6> tokens{"show", "id-1", "--after", "2", "e1", "--json"};
  auto const state = parsed(tokens);
  REQUIRE_FALSE(state.failed());

  auto option_token_index = [&](std::size_t command, std::size_t option) {
    for (auto const& occurrence : state.options().occurrences()) {
      if (occurrence.command_index() == command && occurrence.option_index() == option) {
        return occurrence.token_index();
      }
    }
    return cli::npos;
  };
  auto positional_token_index = [&](std::size_t slot, std::size_t ordinal) {
    std::size_t seen = 0;
    for (auto const& occurrence : state.positionals().occurrences()) {
      if (occurrence.positional_index() == slot && seen++ == ordinal) {
        return occurrence.token_index();
      }
    }
    return cli::npos;
  };

  CHECK(positional_token_index(0, 0) == 1); // id-1
  CHECK(option_token_index(show_index, after_option) == 2);
  CHECK(positional_token_index(1, 0) == 4); // e1
  CHECK(option_token_index(show_index, json_option) == 5);
}

// ---------------------------------------------------------------------------
// The property that would have caught the original bug on day one:
// the parse is invariant to where options sit among the positionals.
// ---------------------------------------------------------------------------

TEST_CASE("the parse is invariant to option placement among positionals",
          "[permute][property]") {
  // Three option groups interleaved into two positionals at every gap:
  // 3 gaps ^ 3 groups = 27 orderings, all of which must parse identically.
  std::vector<std::vector<std::string_view>> const groups{
      {"--after", "2"}, {"--json"}, {"--config-dir", "X"}};
  std::vector<std::string_view> const operands{"RUN-ID", "e1"};
  std::size_t const gaps = operands.size() + 1;

  std::size_t checked = 0;
  for (std::size_t placement = 0; placement < gaps * gaps * gaps; ++placement) {
    // Digit g of `placement` (base `gaps`) is the gap that group g sits in.
    std::array<std::size_t, 3> gap_of{placement % gaps, (placement / gaps) % gaps,
                                      (placement / (gaps * gaps)) % gaps};

    std::vector<std::string_view> tokens{"show"};
    for (std::size_t gap = 0; gap < gaps; ++gap) {
      for (std::size_t group = 0; group < groups.size(); ++group) {
        if (gap_of[group] == gap) {
          tokens.insert(tokens.end(), groups[group].begin(), groups[group].end());
        }
      }
      if (gap < operands.size()) {
        tokens.push_back(operands[gap]);
      }
    }

    auto const state = parsed(tokens);

    INFO("ordering: " << [&] {
      std::string joined;
      for (auto const token : tokens) {
        joined += token;
        joined += ' ';
      }
      return joined;
    }());

    REQUIRE_FALSE(state.failed());
    CHECK(state.command_index() == show_index);
    CHECK(state.option_value(show_index, after_option) == "2");
    CHECK(state.option_present(show_index, json_option));
    CHECK(state.option_value(run_index, config_option) == "X");
    CHECK(state.positional_value(0) == "RUN-ID");
    REQUIRE(state.positional_count(1) == 1);
    CHECK(state.positional_value(1, 0) == "e1");
    ++checked;
  }
  CHECK(checked == 27);
}

TEST_CASE("permuted and pre-positional orderings produce equal parse states",
          "[permute][property]") {
  // The strongest statement of behavior-neutrality: moving an option across a
  // positional changes only the recorded token indices, so the typed values a
  // consumer reads are identical.
  std::array<std::string_view, 6> options_first{"show", "--json", "--after", "2", "id-1", "e1"};
  std::array<std::string_view, 6> permuted{"show", "id-1", "--json", "e1", "--after", "2"};

  auto const staged = parsed(options_first);
  auto const mixed = parsed(permuted);

  REQUIRE_FALSE(staged.failed());
  REQUIRE_FALSE(mixed.failed());
  CHECK(staged.command_index() == mixed.command_index());
  CHECK(staged.option_present(show_index, json_option) ==
        mixed.option_present(show_index, json_option));
  CHECK(staged.option_value(show_index, after_option) ==
        mixed.option_value(show_index, after_option));
  CHECK(staged.positional_value(0) == mixed.positional_value(0));
  CHECK(staged.positional_value(1, 0) == mixed.positional_value(1, 0));
}

// ---------------------------------------------------------------------------
// Typed binding over a permuted parse
// ---------------------------------------------------------------------------

TEST_CASE("typed conversion works over a permuted parse", "[permute][typed]") {
  std::array<std::string_view, 5> tokens{"show", "id-1", "--after", "42", "e1"};
  auto const state = parsed(tokens);
  REQUIRE_FALSE(state.failed());

  auto const after = cli::apply_option_action<tree, show_index, after_option>(
      state.options().occurrences());
  REQUIRE(after.has_value());
  CHECK(after->value() == 42);
}

TEST_CASE("a permuted parse runs in constant evaluation", "[permute][constexpr]") {
  static constexpr std::array<std::string_view, 4> tokens{"show", "id-1", "--config-dir", "X"};
  static constexpr auto state =
      cli::parse<tree>(cli::borrowed_arguments::from_arguments(tokens));

  static_assert(!state.failed());
  static_assert(state.positional_value(0) == "id-1");
  static_assert(state.option_value(run_index, config_option) == "X");

  SUCCEED();
}

} // namespace

// ---------------------------------------------------------------------------
// Interaction with the surrounding parse features
// ---------------------------------------------------------------------------

TEST_CASE("--help is honored after a positional", "[permute][help]") {
  // Permutation makes the conventional help request work wherever it is
  // written. Before it, `--help` after an operand was swallowed as a positional
  // value and the user got a parse error instead of a help page.
  SECTION("long spelling") {
    std::array<std::string_view, 3> tokens{"show", "id-1", "--help"};
    auto const state = parsed(tokens);
    REQUIRE_FALSE(state.failed());
    CHECK(state.help_requested());
  }
  SECTION("short spelling") {
    std::array<std::string_view, 3> tokens{"show", "id-1", "-h"};
    auto const state = parsed(tokens);
    REQUIRE_FALSE(state.failed());
    CHECK(state.help_requested());
  }
  SECTION("help suppresses enforcement of a missing required positional") {
    std::array<std::string_view, 2> tokens{"show", "--help"};
    auto const state = parsed(tokens);
    REQUIRE_FALSE(state.failed());
    CHECK(state.help_requested());
  }
}

TEST_CASE("an environment fallback still applies over a permuted parse",
          "[permute][environment]") {
  // The fallback runs after the walk, so a permuted ordering neither suppresses
  // it nor lets it override a flag written after the positional.
  struct fake_environment {
    constexpr auto operator()(std::string_view name) const -> std::optional<std::string_view> {
      return name == "RUN_CONFIG_DIR" ? std::optional<std::string_view>{"/from-env"}
                                      : std::nullopt;
    }
  };
  static constexpr auto env_tree = cli::cmd({
      .name_ = "run",
      .summary_ = "Env + permutation",
      .options_ = cli::options(cli::opt({.long_name_ = "--config-dir",
                                         .description_ = "Configuration directory",
                                         .value_ = cli::value_kind::text,
                                         .action_ = cli::option_action::set,
                                         .environment_name_ = "RUN_CONFIG_DIR"})),
      .positionals_ = cli::positionals(cli::pos({.name_ = "id",
                                                 .description_ = "Identifier",
                                                 .value_ = cli::value_kind::text,
                                                 .required_ = true})),
  });
  static_assert(cli::valid(env_tree));

  SECTION("the variable fills an option nobody wrote") {
    std::array<std::string_view, 1> tokens{"id-1"};
    auto const state =
        cli::parse<env_tree>(cli::borrowed_arguments::from_arguments(tokens), fake_environment{});
    REQUIRE_FALSE(state.failed());
    CHECK(state.option_value(0, 0) == "/from-env");
  }
  SECTION("a flag written after the positional still beats the variable") {
    std::array<std::string_view, 3> tokens{"id-1", "--config-dir", "/typed"};
    auto const state =
        cli::parse<env_tree>(cli::borrowed_arguments::from_arguments(tokens), fake_environment{});
    REQUIRE_FALSE(state.failed());
    CHECK(state.option_value(0, 0) == "/typed");
  }
}

TEST_CASE("completion offers options after a positional has been typed",
          "[permute][complete]") {
  // Completion keys off the partial word rather than a staged walk, so it
  // already suggested options in this position; pinning it here keeps the
  // completion surface and the parse surface agreeing about where an option may
  // legally appear.
  std::array<std::string_view, 2> typed{"show", "RUN-ID"};
  auto const result = cli::complete<tree>(cli::borrowed_arguments::from_arguments(typed), "--");

  CHECK(result.context_ == cli::completion_context::options);
  auto offered = [&](std::string_view name) {
    return std::ranges::any_of(result.items(),
                               [&](auto const candidate) { return candidate == name; });
  };
  CHECK(offered("--json"));
  CHECK(offered("--after"));
  CHECK(offered("--tag"));
  CHECK(offered("--config-dir")); // inherited from the root
}

// ---------------------------------------------------------------------------
// Known limitation, pinned deliberately
// ---------------------------------------------------------------------------

TEST_CASE("an option before its subcommand is still a command miss",
          "[permute][limitation]") {
  // Permutation applies to the token walk that runs AFTER command selection, so
  // it does not make an ancestor option recognizable BEFORE the subcommand that
  // inherits it: selection stops at `--config-dir`, the walk parses it against
  // the root, and `show` then reaches a root that has subcommands and no
  // positionals — an unrecognized subcommand.
  //
  // Supporting `run --config-dir X show RUN-ID` would require selection itself
  // to skip option tokens, which means knowing each option's arity to tell a
  // value from a subcommand name. That is a deliberate change to
  // select_command's contract, not a side effect of this one, so the current
  // behavior is pinned here rather than left to chance.
  std::array<std::string_view, 4> tokens{"--config-dir", "X", "show", "RUN-ID"};
  auto const state = parsed(tokens);

  REQUIRE(state.failed());
  CHECK(state.error().category() == cli::parse_error_category::unknown_command);
  CHECK(state.error().token() == "show");
  CHECK(state.command_index() == run_index);
  // The option itself did parse; only the subcommand placement is unsupported.
  CHECK(state.option_value(run_index, config_option) == "X");
}
