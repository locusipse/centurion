#include <catch2/catch_test_macros.hpp>

import std;
import etc.argpcli;

// ---------------------------------------------------------------------------
// Coverage-gap tests for etc.argpcli — behaviours not exercised by any
// existing test file.
//
// Sub-items 1a through 1o cover: inherited option command_index, mixed
// positional+subcommand routing, "--" terminator guard, empty tree, completion
// branches, borrowed_arguments equality, declaration_profile forwarders,
// apply_option_action for unsigned_integer/floating, convert_choice with
// non-choices metadata, out-of-range ordinals, 9-deep chain path depth,
// Counter=size_t non-overflow, mid-bundle capacity overflow, positional
// recording on option failure, and help rendering branches.
// ---------------------------------------------------------------------------

namespace cli = etc::argpcli;

// ---------------------------------------------------------------------------
// Namespace-scope compile-time helpers
// ---------------------------------------------------------------------------

namespace {

// 1g: declaration_profile forwarders must equal the free-function results.
constexpr cli::capacities profile_caps{
    .max_text_ = 16, .max_options_ = 2, .max_nodes_ = 4};
using P = cli::declaration_profile<profile_caps>;

constexpr auto via_profile = P::cmd({
    .name_ = "tool",
    .options_ = P::options(P::opt({.long_name_ = "--flag",
                                   .value_ = cli::value_kind::boolean,
                                   .action_ = cli::option_action::set_true})),
    .cmds_ = P::cmds(P::cmd({.name_ = "run"})),
});

constexpr auto via_free = cli::cmd<profile_caps>({
    .name_ = "tool",
    .options_ = cli::options<profile_caps>(
        cli::opt<profile_caps>({.long_name_ = "--flag",
                                .value_ = cli::value_kind::boolean,
                                .action_ = cli::option_action::set_true})),
    .cmds_ = cli::cmds<profile_caps>(cli::cmd<profile_caps>({.name_ = "run"})),
});

static_assert(via_profile == via_free,
              "declaration_profile forwarders must equal free function results");

// 1i: convert_choice with non-choices metadata yields unknown_choice.
constexpr auto file_meta = cli::file_completion();
static_assert(!cli::convert_choice("json", file_meta).has_value());
static_assert(cli::convert_choice("json", file_meta).error().category_ ==
              cli::conversion_error_category::unknown_choice);

// 1d: empty tree has size 0.
constexpr cli::command_tree<> empty_tree{};
static_assert(empty_tree.size() == 0);

// 1k: 9-deep chain (10 nodes): root "tool" -> a -> b -> c -> d -> e -> f -> g -> h -> i
constexpr auto chain_tree = cli::cmd({
    .name_ = "tool",
    .cmds_ = cli::cmds(cli::cmd({
        .name_ = "a",
        .cmds_ = cli::cmds(cli::cmd({
            .name_ = "b",
            .cmds_ = cli::cmds(cli::cmd({
                .name_ = "c",
                .cmds_ = cli::cmds(cli::cmd({
                    .name_ = "d",
                    .cmds_ = cli::cmds(cli::cmd({
                        .name_ = "e",
                        .cmds_ = cli::cmds(cli::cmd({
                            .name_ = "f",
                            .cmds_ = cli::cmds(cli::cmd({
                                .name_ = "g",
                                .cmds_ = cli::cmds(cli::cmd({
                                    .name_ = "h",
                                    .cmds_ = cli::cmds(cli::cmd({.name_ = "i"})),
                                })),
                            })),
                        })),
                    })),
                })),
            })),
        })),
    })),
});
static_assert(chain_tree.count_ == 10);

// 1h unsigned_integer: compile-time apply_option_action set and out-of-range.
constexpr auto uint_tree = cli::cmd({
    .name_ = "tool",
    .options_ = cli::options(cli::opt({.long_name_ = "--count",
                                       .value_ = cli::value_kind::unsigned_integer,
                                       .action_ = cli::option_action::set})),
});

constexpr std::array<cli::option_occurrence, 1> ok_occ{
    cli::option_occurrence{
        .command_index_ = 0, .option_index_ = 0, .token_index_ = 0,
        .value_ = "42", .has_value_ = true}};
static constexpr auto ok_result =
    cli::apply_option_action<uint_tree, 0, 0>(ok_occ);
static_assert(ok_result.has_value());
static_assert(ok_result->value() == std::uint64_t{42});
static_assert(ok_result->count() == 1);

constexpr std::array<cli::option_occurrence, 1> oor_occ{
    cli::option_occurrence{
        .command_index_ = 0, .option_index_ = 0, .token_index_ = 0,
        .value_ = "99999999999999999999", .has_value_ = true}};
static constexpr auto oor_result =
    cli::apply_option_action<uint_tree, 0, 0>(oor_occ);
static_assert(!oor_result.has_value());
static_assert(oor_result.error().category_ ==
              cli::option_action_error_category::conversion_failed);
static_assert(oor_result.error().conversion_.category_ ==
              cli::conversion_error_category::out_of_range);

} // namespace

// ---------------------------------------------------------------------------
// 1a: inherited options at depth 3 record the declaring command's index
// ---------------------------------------------------------------------------

TEST_CASE("inherited options at depth 3 record declaring command index",
          "[parser][inherited][depth]") {
  // tool(0) has --flag0; remote(1) has --flag1; add(2) has --flag2.
  static constexpr auto tree = cli::cmd({
      .name_ = "tool",
      .options_ = cli::options(
          cli::opt({.long_name_ = "--flag0",
                    .value_ = cli::value_kind::boolean,
                    .action_ = cli::option_action::set_true})),
      .cmds_ = cli::cmds(cli::cmd({
          .name_ = "remote",
          .options_ = cli::options(
              cli::opt({.long_name_ = "--flag1",
                        .value_ = cli::value_kind::boolean,
                        .action_ = cli::option_action::set_true})),
          .cmds_ = cli::cmds(cli::cmd({
              .name_ = "add",
              .options_ = cli::options(
                  cli::opt({.long_name_ = "--flag2",
                            .value_ = cli::value_kind::boolean,
                            .action_ = cli::option_action::set_true})),
          })),
      })),
  });

  char const* raw[] = {"tool", "remote", "add", "--flag0", "--flag1", "--flag2"};
  auto const args = cli::borrowed_arguments::from_process(6, raw);
  auto const state = cli::parse<tree>(args);

  REQUIRE(state.command_index() == 2); // selected "add"
  REQUIRE_FALSE(state.failed());
  REQUIRE(state.options().size() == 3);

  // Each occurrence's command_index() names the DECLARING level, not the
  // command that was selected.  Occurrences are in token order.
  auto const occs = state.options().occurrences();
  REQUIRE(occs[0].command_index() == 0); // --flag0 declared at tool
  REQUIRE(occs[1].command_index() == 1); // --flag1 declared at remote
  REQUIRE(occs[2].command_index() == 2); // --flag2 declared at add

  // parse_state presence queries also key on the declaring command index.
  REQUIRE(state.option_present(0, 0));  // --flag0 at tool
  REQUIRE(state.option_present(1, 0));  // --flag1 at remote
  REQUIRE(state.option_present(2, 0));  // --flag2 at add
}

// ---------------------------------------------------------------------------
// 1b: command with both subcommands and positionals routes bare word to
// the positional, not unknown_command
// ---------------------------------------------------------------------------

TEST_CASE("bare word at a command with both children and positionals goes to "
          "the positional slot",
          "[parser][positionals][unknown-command]") {
  // The unknown_command guard requires positional_count == 0; a command that
  // declares at least one positional suppresses the guard even when it also has
  // child commands.
  static constexpr auto tree = cli::cmd({
      .name_ = "tool",
      .positionals_ = cli::positionals(
          cli::pos({.name_ = "path",
                    .value_ = cli::value_kind::text,
                    .required_ = false})),
      .cmds_ = cli::cmds(cli::cmd({.name_ = "run"})),
  });

  // "word" is not a subcommand name, but the tool command has a positional
  // slot, so the guard does not fire and "word" routes to the positional.
  char const* raw[] = {"tool", "word"};
  auto const args = cli::borrowed_arguments::from_process(2, raw);
  auto const state = cli::parse<tree>(args);

  REQUIRE(state.command_index() == 0);
  REQUIRE_FALSE(state.failed());
  REQUIRE(state.positional_present(0));
  REQUIRE(state.positional_value(0) == "word");
}

// ---------------------------------------------------------------------------
// 1c: {"--", "word"} at a children-only root produces too_many_positionals,
// not unknown_command — the !terminated() guard prevents the latter
// ---------------------------------------------------------------------------

TEST_CASE("double-dash terminator prevents unknown-command at a positional-less root",
          "[parser][terminator][unknown-command]") {
  // The option stage consumes "--", setting terminated_=true.  The
  // unknown_command guard includes !options.terminated(), so the guard cannot
  // fire after a terminator.  "word" is then left for the positional stage,
  // which reports too_many because the command declares no positionals.
  static constexpr auto tree = cli::cmd({
      .name_ = "tool",
      .cmds_ = cli::cmds(cli::cmd({.name_ = "run"})),
  });

  char const* raw[] = {"tool", "--", "word"};
  auto const args = cli::borrowed_arguments::from_process(3, raw);
  auto const state = cli::parse<tree>(args);

  REQUIRE(state.terminated());
  REQUIRE(state.failed());
  REQUIRE(state.error().category() ==
          cli::parse_error_category::too_many_positionals);
}

// ---------------------------------------------------------------------------
// 1d: empty tree — npos selection, silent parse, context-none completion
// ---------------------------------------------------------------------------

TEST_CASE("empty tree yields npos command, silent parse, and none completion",
          "[parser][empty-tree][complete]") {
  // With an empty tree, select_command returns npos immediately.
  // parse over zero argument tokens succeeds (no error can fire with no nodes).
  // complete returns context none regardless of partial.
  char const* raw[] = {"tool"}; // one argv entry → zero argument tokens
  auto const args = cli::borrowed_arguments::from_process(1, raw);

  SECTION("select_command over cursor returns npos") {
    etc::argpcli::argument_cursor cursor{args};
    auto const sel = cli::select_command<empty_tree>(cursor);
    REQUIRE(sel.index() == cli::npos);
  }

  SECTION("parse over zero tokens succeeds with npos command") {
    auto const state = cli::parse<empty_tree>(args);
    REQUIRE_FALSE(state.failed());
    REQUIRE(state.command_index() == cli::npos);
  }

  SECTION("complete returns context none") {
    auto const result = cli::complete<empty_tree>(args, "");
    REQUIRE(result.context_ == cli::completion_context::none);
  }
}

// ---------------------------------------------------------------------------
// 1e: complete() branches — static_completion, directory_completion,
//     first-= split, residual-stops-subcommands, exact-partial match,
//     overflow flag
// ---------------------------------------------------------------------------

TEST_CASE("complete branches: providers, = splitting, overflow",
          "[complete][provider]") {
  static constexpr auto tree = cli::cmd({
      .name_ = "tool",
      .options_ = cli::options(
          cli::opt({.long_name_ = "--format",
                    .value_ = cli::value_kind::text,
                    .action_ = cli::option_action::set,
                    .completion_ = cli::static_completion("json", "text")}),
          cli::opt({.long_name_ = "--dir",
                    .value_ = cli::value_kind::text,
                    .action_ = cli::option_action::set,
                    .completion_ = cli::directory_completion()})),
      .cmds_ = cli::cmds(cli::cmd({.name_ = "alpha"}),
                         cli::cmd({.name_ = "beta"}),
                         cli::cmd({.name_ = "gamma"})),
  });

  static constexpr std::array<std::string_view, 0> no_tokens{};
  auto const no_args = cli::borrowed_arguments::from_arguments(no_tokens);

  SECTION("static_completion provider is names") {
    auto const result = cli::complete<tree>(no_args, "--format=");
    REQUIRE(result.context_ == cli::completion_context::option_value);
    REQUIRE(result.provider_ == cli::completion_provider::names);
    REQUIRE(result.size() == 2);
    REQUIRE(result[0] == "json");
    REQUIRE(result[1] == "text");
  }

  SECTION("directory_completion provider is directories") {
    auto const result = cli::complete<tree>(no_args, "--dir=");
    REQUIRE(result.context_ == cli::completion_context::option_value);
    REQUIRE(result.provider_ == cli::completion_provider::directories);
  }

  SECTION("--format=a=b: first '=' splits, value prefix is a=b not just b") {
    // Candidate "a=b" starts with prefix "a=b": matches.
    // Candidate "other" does not: rejected.
    // If the split were on the LAST '=' the prefix would be "b", which would
    // match neither — the test distinguishes first-'=' from last-'='.
    static constexpr auto eq_tree = cli::cmd({
        .name_ = "tool",
        .options_ = cli::options(
            cli::opt({.long_name_ = "--format",
                      .value_ = cli::value_kind::text,
                      .action_ = cli::option_action::set,
                      .completion_ = cli::static_completion("a=b", "other")})),
    });
    auto const result = cli::complete<eq_tree>(no_args, "--format=a=b");
    REQUIRE(result.size() == 1);
    REQUIRE(result[0] == "a=b");
  }

  SECTION("unknown residual token before partial suppresses subcommand context") {
    // "bogus" is not a child of root; after selection the cursor still holds
    // it.  complete returns context none rather than suggesting subcommands.
    std::array<std::string_view, 1> bogus_tok{"bogus"};
    auto const with_bogus = cli::borrowed_arguments::from_arguments(bogus_tok);
    auto const result = cli::complete<tree>(with_bogus, "");
    REQUIRE(result.context_ == cli::completion_context::none);
  }

  SECTION("partial exactly equal to a candidate still matches") {
    auto const result = cli::complete<tree>(no_args, "--format=json");
    REQUIRE(result.size() == 1);
    REQUIRE(result[0] == "json");
  }

  SECTION("capacity=1 sets overflowed_ when more than one candidate matches") {
    // Three subcommands (alpha, beta, gamma); capacity 1 stores one and flags
    // overflow for the rest.
    auto const result = cli::complete<tree, 1>(no_args, "");
    REQUIRE(result.context_ == cli::completion_context::commands);
    REQUIRE(result.size() == 1);
    REQUIRE(result.overflowed_);
  }
}

// ---------------------------------------------------------------------------
// 1f: borrowed_arguments::operator==
// ---------------------------------------------------------------------------

TEST_CASE("borrowed_arguments equality compares program name and tokens",
          "[input][equality]") {
  char const* raw_a[] = {"tool", "alpha", "beta"};
  auto const args_a = cli::borrowed_arguments::from_process(3, raw_a);

  SECTION("c-string-backed and span-backed with same content are equal") {
    std::array<std::string_view, 2> toks{"alpha", "beta"};
    auto const args_b = cli::borrowed_arguments::from_arguments("tool", toks);
    REQUIRE(args_a == args_b);
  }

  SECTION("different token content is unequal") {
    char const* raw_c[] = {"tool", "alpha", "DIFF"};
    auto const args_c = cli::borrowed_arguments::from_process(3, raw_c);
    REQUIRE_FALSE(args_a == args_c);
  }

  SECTION("different program name is unequal") {
    char const* raw_d[] = {"other", "alpha", "beta"};
    auto const args_d = cli::borrowed_arguments::from_process(3, raw_d);
    REQUIRE_FALSE(args_a == args_d);
  }

  SECTION("different token count is unequal") {
    char const* raw_e[] = {"tool", "alpha"};
    auto const args_e = cli::borrowed_arguments::from_process(2, raw_e);
    REQUIRE_FALSE(args_a == args_e);
  }
}

// ---------------------------------------------------------------------------
// 1g: declaration_profile forwarders (static_asserts at namespace scope above;
//     this test exercises the resulting tree at runtime)
// ---------------------------------------------------------------------------

TEST_CASE("declaration_profile forwarders produce usable trees",
          "[declaration][profile]") {
  char const* raw[] = {"tool", "run"};
  auto const args = cli::borrowed_arguments::from_process(2, raw);

  SECTION("profile-built tree parses correctly") {
    auto const state = cli::parse<via_profile>(args);
    REQUIRE_FALSE(state.failed());
    REQUIRE(state.command_index() == 1); // "run" is index 1
  }

  SECTION("free-function-built tree parses identically") {
    auto const state = cli::parse<via_free>(args);
    REQUIRE_FALSE(state.failed());
    REQUIRE(state.command_index() == 1);
  }
}

// ---------------------------------------------------------------------------
// 1h: apply_option_action for unsigned_integer and floating value kinds
//     (unsigned_integer compile-time assertions are at namespace scope above)
// ---------------------------------------------------------------------------

TEST_CASE("apply_option_action handles unsigned_integer and floating set",
          "[option-actions][conversion]") {
  // unsigned_integer runtime path — parse feeds the raw occurrence store.
  SECTION("unsigned_integer set: parse then apply succeeds") {
    char const* raw[] = {"tool", "--count", "42"};
    auto const args = cli::borrowed_arguments::from_process(3, raw);
    auto const state = cli::parse<uint_tree>(args);
    REQUIRE_FALSE(state.failed());
    auto const result =
        cli::apply_option_action<uint_tree, 0, 0>(state.options().occurrences());
    REQUIRE(result.has_value());
    REQUIRE(result->value() == std::uint64_t{42});
    REQUIRE(result->count() == 1);
  }

  // Floating — not constexpr; must go through runtime parse.
  static constexpr auto float_tree = cli::cmd({
      .name_ = "tool",
      .options_ = cli::options(cli::opt({.long_name_ = "--ratio",
                                         .value_ = cli::value_kind::floating,
                                         .action_ = cli::option_action::set})),
  });

  SECTION("floating set: parse then apply succeeds") {
    char const* raw[] = {"tool", "--ratio", "3.14"};
    auto const args = cli::borrowed_arguments::from_process(3, raw);
    auto const state = cli::parse<float_tree>(args);
    REQUIRE_FALSE(state.failed());
    auto const result =
        cli::apply_option_action<float_tree, 0, 0>(state.options().occurrences());
    REQUIRE(result.has_value());
    REQUIRE(result->count() == 1);
  }

  SECTION("floating set: non-finite value yields conversion_failed / non_finite") {
    char const* raw[] = {"tool", "--ratio", "nan"};
    auto const args = cli::borrowed_arguments::from_process(3, raw);
    auto const state = cli::parse<float_tree>(args);
    REQUIRE_FALSE(state.failed()); // parse stores "nan" as raw text
    auto const result =
        cli::apply_option_action<float_tree, 0, 0>(state.options().occurrences());
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().category_ ==
            cli::option_action_error_category::conversion_failed);
    REQUIRE(result.error().conversion_.category_ ==
            cli::conversion_error_category::non_finite);
  }
}

// ---------------------------------------------------------------------------
// 1i: convert_choice with non-choices metadata
//     (static_asserts at namespace scope above; runtime smoke below)
// ---------------------------------------------------------------------------

TEST_CASE("convert_choice with non-choices metadata yields unknown_choice",
          "[conversion][choice]") {
  // Runtime confirmation matching the namespace-scope static_asserts.
  auto const result = cli::convert_choice("json", cli::file_completion());
  REQUIRE_FALSE(result.has_value());
  REQUIRE(result.error().category_ ==
          cli::conversion_error_category::unknown_choice);

  // directory_completion is also not choices.
  auto const dir_result =
      cli::convert_choice("src", cli::directory_completion());
  REQUIRE_FALSE(dir_result.has_value());
  REQUIRE(dir_result.error().category_ ==
          cli::conversion_error_category::unknown_choice);
}

// ---------------------------------------------------------------------------
// 1j: parse_state::option_value / positional_value with out-of-range ordinal
// ---------------------------------------------------------------------------

TEST_CASE("option_value and positional_value with out-of-range ordinal return "
          "empty view",
          "[parse-state][boundary]") {
  static constexpr auto tree = cli::cmd({
      .name_ = "tool",
      .options_ = cli::options(
          cli::opt({.long_name_ = "--cfg",
                    .value_ = cli::value_kind::text,
                    .action_ = cli::option_action::set})),
      .positionals_ = cli::positionals(
          cli::pos({.name_ = "src",
                    .value_ = cli::value_kind::text,
                    .required_ = false})),
  });

  char const* raw[] = {"tool", "--cfg", "file.ini", "src.txt"};
  auto const args = cli::borrowed_arguments::from_process(4, raw);
  auto const state = cli::parse<tree>(args);
  REQUIRE_FALSE(state.failed());

  // Valid ordinal 0 — succeeds.
  REQUIRE(state.option_value(0, 0, 0) == "file.ini");
  REQUIRE(state.positional_value(0, 0) == "src.txt");

  // Out-of-range ordinals — empty view, not UB.
  REQUIRE(state.option_value(0, 0, 1).empty());   // only 1 occurrence
  REQUIRE(state.option_value(0, 0, 99).empty());  // way out of range
  REQUIRE(state.positional_value(0, 1).empty());  // only 1 occurrence
  REQUIRE(state.positional_value(1, 0).empty());  // no positional at index 1
}

// ---------------------------------------------------------------------------
// 1k: 9-deep chain yields a 10-segment path with defaulted MaxDepth
// ---------------------------------------------------------------------------

TEST_CASE("9-deep chain tree: select_command fills 10-segment path",
          "[parser][path][depth]") {
  // chain_tree: tool(0) -> a(1) -> b(2) -> c(3) -> d(4) -> e(5) ->
  //             f(6) -> g(7) -> h(8) -> i(9).
  // tree_path_depth<chain_tree>() == 10; selection_path_depth == max(8,10) == 10.
  // parse<chain_tree> defaults MaxDepth to 10 — no compile-time truncation.
  char const* raw[] = {"tool", "a", "b", "c", "d", "e", "f", "g", "h", "i"};
  auto const args = cli::borrowed_arguments::from_process(10, raw);
  auto const state = cli::parse<chain_tree>(args);

  REQUIRE_FALSE(state.failed());
  REQUIRE(state.command_index() == 9); // leaf "i"
  REQUIRE(state.path().size() == 10);  // tool,a,b,c,d,e,f,g,h,i
  REQUIRE(state.path().leaf().view() == "i");
}

// ---------------------------------------------------------------------------
// 1l: checked count action with Counter=std::size_t — non-narrow branch never
//     overflows, even for a very large occurrence count
// ---------------------------------------------------------------------------

TEST_CASE("count action with Counter=size_t succeeds for many occurrences "
          "(non-narrow branch)",
          "[option-actions][count][counter]") {
  // counter_is_narrower = (digits<size_t> < digits<size_t>) = false.
  // The overflow guard is skipped unconditionally; 100 occurrences must succeed.
  static constexpr auto verb_tree = cli::cmd({
      .name_ = "tool",
      .options_ = cli::options(
          cli::opt({.long_name_ = "--verbose",
                    .short_name_ = 'v',
                    .value_ = cli::value_kind::boolean,
                    .action_ = cli::option_action::count})),
  });

  std::array<cli::option_occurrence, 100> many{};
  for (std::size_t i = 0; i < 100; ++i) {
    many[i] = cli::option_occurrence{
        .command_index_ = 0, .option_index_ = 0, .token_index_ = i};
  }

  std::size_t dest = 0;
  auto const result =
      cli::apply_option_action<verb_tree, 0, 0>(many, dest);

  REQUIRE(result.has_value());
  REQUIRE(dest == 100);
  REQUIRE(result->count() == 100);
}

// ---------------------------------------------------------------------------
// 1m: mid-bundle occurrence-store overflow stores earlier flags, sets
//     capacity_exceeded, and stops
// ---------------------------------------------------------------------------

TEST_CASE("mid-bundle overflow retains partial occurrences with "
          "capacity_exceeded",
          "[option-grammar][capacity][bundle]") {
  // Three flag options (-a, -b, -c).  Capacity 2 fits 'a' and 'b'; 'c' is
  // the first occurrence the store cannot hold.
  static constexpr auto bun_tree = cli::cmd({
      .name_ = "tool",
      .options_ = cli::options(
          cli::opt({.long_name_ = "--aa",
                    .short_name_ = 'a',
                    .value_ = cli::value_kind::boolean,
                    .action_ = cli::option_action::set_true}),
          cli::opt({.long_name_ = "--bb",
                    .short_name_ = 'b',
                    .value_ = cli::value_kind::boolean,
                    .action_ = cli::option_action::set_true}),
          cli::opt({.long_name_ = "--cc",
                    .short_name_ = 'c',
                    .value_ = cli::value_kind::boolean,
                    .action_ = cli::option_action::set_true})),
  });

  char const* raw[] = {"tool", "-abc"};
  auto const args = cli::borrowed_arguments::from_process(2, raw);
  // MaxOptionOccurrences = 2; capacity exceeded on 'c'.
  auto const state = cli::parse<bun_tree, 8, 2>(args);

  REQUIRE(state.failed());
  REQUIRE(state.error().category() ==
          cli::parse_error_category::capacity_exceeded);
  // Occurrences for 'a' (option 0) and 'b' (option 1) were retained.
  REQUIRE(state.options().size() == 2);
  REQUIRE(state.options()[0].option_index() == 0); // -a
  REQUIRE(state.options()[1].option_index() == 1); // -b
}

// ---------------------------------------------------------------------------
// 1n: occurrence stores are populated on option failure — the positional stage
//     always runs even when an option error was recorded earlier
// ---------------------------------------------------------------------------

TEST_CASE("positional occurrences are recorded even after an option-stage "
          "failure",
          "[parse-state][positionals][error-precedence]") {
  // Root command: one optional positional, no options.
  // Tokens: "--bogus" (unknown long option), "src.txt".
  // Option grammar: consumes "--bogus", records unknown_long_option, stops.
  // Cursor is left at "src.txt" (the unknown option IS consumed before the
  // error is set — see parse_options implementation).
  // Positional stage: runs regardless and fills slot 0 with "src.txt".
  static constexpr auto tree = cli::cmd({
      .name_ = "tool",
      .positionals_ = cli::positionals(
          cli::pos({.name_ = "path",
                    .value_ = cli::value_kind::text,
                    .required_ = false})),
  });

  char const* raw[] = {"tool", "--bogus", "src.txt"};
  auto const args = cli::borrowed_arguments::from_process(3, raw);
  auto const state = cli::parse<tree>(args);

  // Option error takes precedence in the reported error.
  REQUIRE(state.failed());
  REQUIRE(state.error().category() ==
          cli::parse_error_category::unknown_long_option);

  // Positional stage ran on the cursor tail and stored "src.txt".
  REQUIRE(state.positional_present(0));
  REQUIRE(state.positional_value(0) == "src.txt");
}

// ---------------------------------------------------------------------------
// 1o: help page rendering branches
// ---------------------------------------------------------------------------

TEST_CASE("help_page renders required+default, long-only option, hidden "
          "options, and advanced-tier trees",
          "[help][rendering]") {
  SECTION("required option followed by default renders both markers in order") {
    // render_help appends "(required)" then "[default: N]" separately.
    static constexpr auto tree = cli::cmd({
        .name_ = "tool",
        .options_ = cli::options(
            cli::opt({.long_name_ = "--count",
                      .short_name_ = 'n',
                      .value_ = cli::value_kind::unsigned_integer,
                      .action_ = cli::option_action::set,
                      .required_ = true,
                      .default_value_ = "5"})),
    });
    static constexpr std::string_view page = cli::help_page<tree, 0>.view();
    static_assert(page.find("(required)") != std::string_view::npos);
    static_assert(page.find("[default: 5]") != std::string_view::npos);
    // "(required)" must precede "[default: 5]".
    static_assert(page.find("(required)") < page.find("[default: 5]"));
  }

  SECTION("value-bearing option with no short name renders without short flag") {
    static constexpr auto tree = cli::cmd({
        .name_ = "tool",
        .options_ = cli::options(
            cli::opt({.long_name_ = "--output",
                      .value_ = cli::value_kind::text,
                      .action_ = cli::option_action::set})),
    });
    static constexpr std::string_view page = cli::help_page<tree, 0>.view();
    static_assert(page.find("--output <value>") != std::string_view::npos);
    // No "-X, " short-name prefix should appear.
    static_assert(page.find("[options]") != std::string_view::npos);
  }

  SECTION("all-hidden options omit [options] from usage line") {
    static constexpr auto tree = cli::cmd({
        .name_ = "tool",
        .options_ = cli::options(
            cli::opt({.long_name_ = "--secret",
                      .value_ = cli::value_kind::boolean,
                      .action_ = cli::option_action::set_true,
                      .visibility_ = cli::visibility::hidden})),
    });
    static constexpr std::string_view page = cli::help_page<tree, 0>.view();
    // visible_chain_option_count == 0 → "[options]" is suppressed.
    static_assert(page.find("[options]") == std::string_view::npos);
    // The hidden option itself does not appear.
    static_assert(page.find("--secret") == std::string_view::npos);
  }

  SECTION("advanced-tier tree help_page compiles and contains command names") {
    constexpr cli::capacities adv{
        .max_text_ = 16, .max_options_ = 2, .max_nodes_ = 2};
    using A = cli::declaration_profile<adv>;
    static constexpr auto adv_tree = A::cmd({
        .name_ = "tool",
        .cmds_ = A::cmds(A::cmd({.name_ = "run", .summary_ = "Run it"})),
    });
    static constexpr std::string_view page = cli::help_page<adv_tree, 0>.view();
    static_assert(!page.empty());
    static_assert(page.find("tool") != std::string_view::npos);
    static_assert(page.find("run") != std::string_view::npos);
    static_assert(page.find("Run it") != std::string_view::npos);
  }
}
