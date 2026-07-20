#include <catch2/catch_test_macros.hpp>

import std;
import etc.argpcli;

namespace {

// ---------------------------------------------------------------------------
// Simple tier: a representative nested command tree authored root-to-leaf with
// no capacity argument. Exercises commands, aliases, an option action, a nested
// subcommand, a choice option, a bounded required positional, a constraint
// group, and completion metadata.
//
// Pre-order layout:  tool -> run
//   index 0: tool (parent npos, root)
//   index 1: run  (parent 0)
// ---------------------------------------------------------------------------

constexpr auto tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "A representative command tree",
    .aliases_ = etc::argpcli::command_aliases("cli"),
    .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "--verbose",
                                               .short_name_ = 'v',
                                               .description_ = "Increase verbosity",
                                               .value_ = etc::argpcli::value_kind::boolean,
                                               .action_ = etc::argpcli::option_action::count})),
    .cmds_ = etc::argpcli::cmds(etc::argpcli::cmd({
        .name_ = "run",
        .summary_ = "Run a target",
        .aliases_ = etc::argpcli::command_aliases("execute"),
        .options_ = etc::argpcli::options(etc::argpcli::opt({
            .long_name_ = "--format",
            .short_name_ = 'f',
            .description_ = "Select the output format",
            .value_ = etc::argpcli::value_kind::choice,
            .action_ = etc::argpcli::option_action::set,
            .aliases_ = etc::argpcli::option_aliases("--output"),
            .completion_ = etc::argpcli::choice_completion("json", "text"),
        })),
        .positionals_ = etc::argpcli::positionals(etc::argpcli::pos({
            .name_ = "target",
            .description_ = "Target to run",
            .value_ = etc::argpcli::value_kind::text,
            .required_ = true,
            .maximum_count_ = 1,
            .completion_ = etc::argpcli::dynamic_completion("targets"),
        })),
        .constraints_ = etc::argpcli::constraints(etc::argpcli::constraint({
            .kind_ = etc::argpcli::constraint_kind::mutual_exclusion,
            .name_ = "output",
            .members_ = etc::argpcli::members("--format"),
        })),
    })),
});

// The tree is one structural value stored in pre-order with parent indices.
static_assert(tree.count_ == 2);
static_assert(tree.nodes_[0].name_.view() == "tool" && tree.nodes_[0].parent_ == etc::argpcli::npos);
static_assert(tree.nodes_[1].name_.view() == "run" && tree.nodes_[1].parent_ == 0);

// Command aliases and option aliases are role-specific and land where authored.
static_assert(tree.nodes_[0].aliases_.size() == 1 && tree.nodes_[0].aliases_[0].view() == "cli");
static_assert(tree.nodes_[1].aliases_[0].view() == "execute");
static_assert(tree.nodes_[1].options_[0].aliases_[0].view() == "--output");

// The counted verbosity flag records its action and default (no short name is
// the sentinel, but this one has 'v').
static_assert(tree.nodes_[0].options_[0].long_name_.view() == "--verbose");
static_assert(tree.nodes_[0].options_[0].short_name_ == 'v');
static_assert(tree.nodes_[0].options_[0].action_ == etc::argpcli::option_action::count);
static_assert(tree.nodes_[0].options_[0].visibility_ == etc::argpcli::visibility::visible);

// The run command's choice option, required bounded positional, constraint, and
// completion metadata are all stored.
static_assert(tree.nodes_[1].options_[0].value_ == etc::argpcli::value_kind::choice);
static_assert(tree.nodes_[1].options_[0].completion_.kind_ == etc::argpcli::completion_kind::choices);
static_assert(tree.nodes_[1].options_[0].completion_.candidates_.size() == 2);
static_assert(tree.nodes_[1].options_[0].completion_.candidates_[0].view() == "json");
static_assert(tree.nodes_[1].positionals_[0].required_);
static_assert(tree.nodes_[1].positionals_[0].maximum_count_ == 1);
static_assert(tree.nodes_[1].positionals_[0].completion_.kind_ ==
              etc::argpcli::completion_kind::dynamic);
static_assert(tree.nodes_[1].positionals_[0].completion_.provider_.view() == "targets");
static_assert(tree.nodes_[1].constraint_count_ == 1);
static_assert(tree.nodes_[1].constraints_[0].kind_ == etc::argpcli::constraint_kind::mutual_exclusion);
static_assert(tree.nodes_[1].constraints_[0].members_[0].view() == "--format");

// No stored string overflowed its capacity.
static_assert(!etc::argpcli::overflowed(tree));

// ---------------------------------------------------------------------------
// Every option action and value kind and each visibility are representable.
// ---------------------------------------------------------------------------

constexpr auto kinds_tree = etc::argpcli::cmd({
    .name_ = "kinds",
    .summary_ = "Every value kind and action",
    .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "--flag",
                                               .description_ = "set-true boolean",
                                               .value_ = etc::argpcli::value_kind::boolean,
                                               .action_ = etc::argpcli::option_action::set_true}),
                                 etc::argpcli::opt({.long_name_ = "--quiet",
                                               .description_ = "set-false boolean",
                                               .value_ = etc::argpcli::value_kind::boolean,
                                               .action_ = etc::argpcli::option_action::set_false,
                                               .visibility_ = etc::argpcli::visibility::hidden}),
                                 etc::argpcli::opt({.long_name_ = "--count",
                                               .description_ = "count boolean",
                                               .value_ = etc::argpcli::value_kind::boolean,
                                               .action_ = etc::argpcli::option_action::count}),
                                 etc::argpcli::opt({.long_name_ = "--name",
                                               .description_ = "set text",
                                               .value_ = etc::argpcli::value_kind::text,
                                               .action_ = etc::argpcli::option_action::set,
                                               .required_ = true,
                                               .default_value_ = "anon"}),
                                 etc::argpcli::opt({.long_name_ = "--tag",
                                               .description_ = "append text",
                                               .value_ = etc::argpcli::value_kind::text,
                                               .action_ = etc::argpcli::option_action::append,
                                               .visibility_ = etc::argpcli::visibility::deprecated}),
                                 etc::argpcli::opt({.long_name_ = "--jobs",
                                               .description_ = "signed integer",
                                               .value_ = etc::argpcli::value_kind::signed_integer,
                                               .action_ = etc::argpcli::option_action::set}),
                                 etc::argpcli::opt({.long_name_ = "--width",
                                               .description_ = "unsigned integer",
                                               .value_ = etc::argpcli::value_kind::unsigned_integer,
                                               .action_ = etc::argpcli::option_action::set}),
                                 etc::argpcli::opt({.long_name_ = "--ratio",
                                               .description_ = "floating",
                                               .value_ = etc::argpcli::value_kind::floating,
                                               .action_ = etc::argpcli::option_action::set})),
});

static_assert(kinds_tree.nodes_[0].option_count_ == 8);
static_assert(kinds_tree.nodes_[0].options_[0].action_ == etc::argpcli::option_action::set_true);
static_assert(kinds_tree.nodes_[0].options_[1].action_ == etc::argpcli::option_action::set_false);
static_assert(kinds_tree.nodes_[0].options_[1].visibility_ == etc::argpcli::visibility::hidden);
static_assert(kinds_tree.nodes_[0].options_[3].required_);
static_assert(kinds_tree.nodes_[0].options_[3].default_value_.view() == "anon");
static_assert(kinds_tree.nodes_[0].options_[4].action_ == etc::argpcli::option_action::append);
static_assert(kinds_tree.nodes_[0].options_[4].visibility_ == etc::argpcli::visibility::deprecated);
static_assert(kinds_tree.nodes_[0].options_[5].value_ == etc::argpcli::value_kind::signed_integer);
static_assert(kinds_tree.nodes_[0].options_[6].value_ == etc::argpcli::value_kind::unsigned_integer);
static_assert(kinds_tree.nodes_[0].options_[7].value_ == etc::argpcli::value_kind::floating);
static_assert(!etc::argpcli::overflowed(kinds_tree));

// ---------------------------------------------------------------------------
// Positional forms: required, optional, and bounded repeated.
// ---------------------------------------------------------------------------

constexpr auto positional_tree = etc::argpcli::cmd({
    .name_ = "collect",
    .summary_ = "Positional forms",
    .positionals_ = etc::argpcli::positionals(etc::argpcli::pos({.name_ = "input",
                                                       .description_ = "required single",
                                                       .value_ = etc::argpcli::value_kind::text,
                                                       .required_ = true,
                                                       .maximum_count_ = 1}),
                                         etc::argpcli::pos({.name_ = "output",
                                                       .description_ = "optional single",
                                                       .value_ = etc::argpcli::value_kind::text,
                                                       .required_ = false,
                                                       .maximum_count_ = 1}),
                                         etc::argpcli::pos({.name_ = "extras",
                                                       .description_ = "optional bounded repeated",
                                                       .value_ = etc::argpcli::value_kind::text,
                                                       .required_ = false,
                                                       .maximum_count_ = 8})),
});

static_assert(positional_tree.nodes_[0].positional_count_ == 3);
static_assert(positional_tree.nodes_[0].positionals_[0].required_);
static_assert(!positional_tree.nodes_[0].positionals_[1].required_);
static_assert(positional_tree.nodes_[0].positionals_[2].maximum_count_ == 8);

// ---------------------------------------------------------------------------
// Completion metadata kinds.
// ---------------------------------------------------------------------------

static_assert(etc::argpcli::no_completion().kind_ == etc::argpcli::completion_kind::none);
static_assert(etc::argpcli::file_completion().kind_ == etc::argpcli::completion_kind::files);
static_assert(etc::argpcli::directory_completion().kind_ == etc::argpcli::completion_kind::directories);
static_assert(etc::argpcli::static_completion("a", "b").kind_ ==
              etc::argpcli::completion_kind::static_values);
static_assert(etc::argpcli::static_completion("a", "b").candidates_.size() == 2);

// Static candidates and choices are distinct sources. Choices carry no provider
// and file/directory hints carry neither a provider nor candidates, so each kind
// stores only the payload its role allows.
static_assert(etc::argpcli::choice_completion("json", "text").provider_.empty());
static_assert(etc::argpcli::static_completion("a", "b").provider_.empty());
static_assert(etc::argpcli::file_completion().candidates_.empty());
static_assert(etc::argpcli::directory_completion().candidates_.empty());
static_assert(etc::argpcli::file_completion().provider_.empty());

// The reserved dynamic-provider identity is stored as declaration data only: the
// helper records a well-formed identity and resolves no provider.
static_assert(etc::argpcli::dynamic_completion("git-refs").kind_ == etc::argpcli::completion_kind::dynamic);
static_assert(etc::argpcli::dynamic_completion("git-refs").provider_.view() == "git-refs");
static_assert(etc::argpcli::dynamic_completion("git-refs").candidates_.empty());

// The reserved-identity grammar accepts stable identifiers and rejects malformed
// spellings, independent of any tree.
static_assert(etc::argpcli::is_completion_provider("targets"));
static_assert(etc::argpcli::is_completion_provider("git-refs_2"));
static_assert(!etc::argpcli::is_completion_provider(""));
static_assert(!etc::argpcli::is_completion_provider("2bad"));
static_assert(!etc::argpcli::is_completion_provider("has space"));

// ---------------------------------------------------------------------------
// Static candidates versus choices: a static-value source suggests completions
// without constraining the parsed value, so it may annotate any value kind and
// is coherent on a plain text option. Choices, by contrast, are the option's
// closed value set and require value_kind::choice (enforced by
// coherent_completion). File and directory hints attach as completion-only
// metadata with no filesystem access.
// ---------------------------------------------------------------------------

constexpr auto hint_tree = etc::argpcli::cmd({
    .name_ = "build",
    .summary_ = "Static, file, dir hints",
    .options_ = etc::argpcli::options(
        etc::argpcli::opt({.long_name_ = "--profile",
                      .description_ = "Non-constraining suggestions",
                      .value_ = etc::argpcli::value_kind::text,
                      .action_ = etc::argpcli::option_action::set,
                      .completion_ = etc::argpcli::static_completion("debug", "release")}),
        etc::argpcli::opt({.long_name_ = "--config",
                      .description_ = "File-name hint",
                      .value_ = etc::argpcli::value_kind::text,
                      .action_ = etc::argpcli::option_action::set,
                      .completion_ = etc::argpcli::file_completion()})),
    .positionals_ = etc::argpcli::positionals(etc::argpcli::pos({
        .name_ = "workdir",
        .description_ = "Directory-name hint",
        .value_ = etc::argpcli::value_kind::text,
        .required_ = true,
        .maximum_count_ = 1,
        .completion_ = etc::argpcli::directory_completion(),
    })),
});

// The static-value option keeps a non-choice value kind: the source suggests but
// does not restrict.
static_assert(hint_tree.nodes_[0].options_[0].value_ == etc::argpcli::value_kind::text);
static_assert(hint_tree.nodes_[0].options_[0].completion_.kind_ ==
              etc::argpcli::completion_kind::static_values);
static_assert(hint_tree.nodes_[0].options_[1].completion_.kind_ == etc::argpcli::completion_kind::files);
static_assert(hint_tree.nodes_[0].positionals_[0].completion_.kind_ ==
              etc::argpcli::completion_kind::directories);
static_assert(etc::argpcli::valid(hint_tree));

// A dynamic completion whose reserved provider is malformed is representable but
// rejected by valid_completion_providers; the compile-fail fixture pins its
// marker.
constexpr auto bad_provider_tree = etc::argpcli::cmd({
    .name_ = "deploy",
    .summary_ = "Malformed reserved provider",
    .positionals_ = etc::argpcli::positionals(etc::argpcli::pos({
        .name_ = "target",
        .description_ = "Dynamic target",
        .value_ = etc::argpcli::value_kind::text,
        .required_ = true,
        .maximum_count_ = 1,
        .completion_ = etc::argpcli::dynamic_completion("bad target"),
    })),
});
static_assert(etc::argpcli::coherent_completion(bad_provider_tree));
static_assert(!etc::argpcli::valid_completion_providers(bad_provider_tree));
static_assert(!etc::argpcli::valid(bad_provider_tree));

// ---------------------------------------------------------------------------
// Name/path seam: the richer command node is path-navigable, so the generalized
// derivations operate on the tree's node array with no projection step.
// ---------------------------------------------------------------------------

static_assert(etc::argpcli::path_navigable<etc::argpcli::command_node<>>);
static_assert(etc::argpcli::depth_of(tree.nodes_, 0) == 0);
static_assert(etc::argpcli::depth_of(tree.nodes_, 1) == 1);

constexpr auto run_path = etc::argpcli::derive_path(tree.nodes_, 1);
static_assert(run_path.size() == 2);
static_assert(run_path[0].view() == "tool");
static_assert(run_path[1].view() == "run");
static_assert(run_path.leaf().view() == "run");

// ---------------------------------------------------------------------------
// Two capacity tiers (Q804). The default tier above uses no capacity argument;
// the advanced tier binds an explicit profile once through declaration_profile
// so nested helpers need no per-call `<caps>`. The advanced tree is a distinct
// type, yet the same node vocabulary and integrity query apply.
// ---------------------------------------------------------------------------

constexpr etc::argpcli::capacities compact{
    .max_text_ = 16, .max_options_ = 2, .max_positionals_ = 1, .max_children_ = 2, .max_nodes_ = 4};

using cli = etc::argpcli::declaration_profile<compact>;

constexpr auto advanced = cli::cmd({
    .name_ = "tool",
    .summary_ = "Advanced tier",
    .aliases_ = cli::command_aliases("t"),
    .options_ = cli::options(cli::opt({.long_name_ = "--flag",
                                       .short_name_ = 'f',
                                       .description_ = "A boolean flag",
                                       .value_ = etc::argpcli::value_kind::boolean,
                                       .action_ = etc::argpcli::option_action::set_true})),
    .positionals_ = cli::positionals(),
    .cmds_ = cli::cmds(),
});

static_assert(
    std::is_same_v<std::remove_const_t<decltype(advanced)>, etc::argpcli::command_tree<compact>>);
static_assert(
    !std::is_same_v<std::remove_const_t<decltype(advanced)>, std::remove_const_t<decltype(tree)>>);
static_assert(advanced.nodes_[0].name_.view() == "tool");
static_assert(advanced.nodes_[0].options_[0].long_name_.view() == "--flag");
static_assert(!etc::argpcli::overflowed(advanced));

// The default profile carries its documented simple-tier bounds.
static_assert(etc::argpcli::default_capacities.max_text_ == 32);
static_assert(etc::argpcli::default_capacities.max_options_ == 8);

// ---------------------------------------------------------------------------
// Capacity integrity: a string longer than max_text is flagged, never silently
// truncated, so a static_assert can reject it (the compile-fail fixtures pin the
// rule-specific markers for both text and count overflow).
// ---------------------------------------------------------------------------

constexpr etc::argpcli::capacities tiny{.max_text_ = 4};
constexpr auto overflowing = etc::argpcli::cmd<tiny>({.name_ = "toolongname", .summary_ = "x"});
static_assert(etc::argpcli::overflowed(overflowing));

// ---------------------------------------------------------------------------
// Semantic validation: every representative tree above satisfies `valid()` and
// each individual invariant, exercising the positive side of the
// declaration-validation slug. The malformed counterparts live in the
// compile-fail fixtures, which pin one rule-specific marker each.
// ---------------------------------------------------------------------------

static_assert(etc::argpcli::valid(tree));
static_assert(etc::argpcli::valid(kinds_tree));
static_assert(etc::argpcli::valid(positional_tree));
static_assert(etc::argpcli::valid(advanced));

// Each rule accepts the representative tree individually, so `valid()` is not
// masking a rule that trivially passes because another already failed.
static_assert(etc::argpcli::valid_names(tree));
static_assert(etc::argpcli::unique_long_option_names(tree));
static_assert(etc::argpcli::unique_command_names(tree));
static_assert(etc::argpcli::coherent_visibility(tree));
static_assert(etc::argpcli::ordered_positionals(tree));
static_assert(etc::argpcli::coherent_actions(tree));
static_assert(etc::argpcli::coherent_defaults(tree));
static_assert(etc::argpcli::valid_constraints(tree));
static_assert(etc::argpcli::coherent_completion(tree));
static_assert(etc::argpcli::valid_completion_providers(tree));
static_assert(etc::argpcli::distinct_generated_names(tree));

// A choice option whose declared default names one of its own choices is
// coherent; the compile-fail fixture pins the out-of-set case.
constexpr auto choice_default_tree = etc::argpcli::cmd({
    .name_ = "emit",
    .summary_ = "Choice default in set",
    .options_ = etc::argpcli::options(etc::argpcli::opt({
        .long_name_ = "--format",
        .description_ = "Output format",
        .value_ = etc::argpcli::value_kind::choice,
        .action_ = etc::argpcli::option_action::set,
        .default_value_ = "json",
        .completion_ = etc::argpcli::choice_completion("json", "text"),
    })),
});
static_assert(etc::argpcli::valid(choice_default_tree));

// ---------------------------------------------------------------------------
// Cross-level uniqueness covers every parseable option, visibility
// notwithstanding: a hidden ancestor spelling redeclared by a visible
// descendant would silently shadow during resolution, so the tree is invalid.
// ---------------------------------------------------------------------------

constexpr auto hidden_shadow_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Shadowing fixture",
    .options_ = etc::argpcli::options(etc::argpcli::opt({
        .long_name_ = "--debug",
        .description_ = "Hidden ancestor switch",
        .value_ = etc::argpcli::value_kind::boolean,
        .action_ = etc::argpcli::option_action::set_true,
        .visibility_ = etc::argpcli::visibility::hidden,
    })),
    .cmds_ = etc::argpcli::cmds(etc::argpcli::cmd({
        .name_ = "run",
        .summary_ = "Run",
        .options_ = etc::argpcli::options(etc::argpcli::opt({
            .long_name_ = "--debug",
            .description_ = "Visible descendant switch",
            .value_ = etc::argpcli::value_kind::boolean,
            .action_ = etc::argpcli::option_action::set_true,
        })),
    })),
});
static_assert(!etc::argpcli::unique_path_option_names(hidden_shadow_tree));
static_assert(!etc::argpcli::valid(hidden_shadow_tree));

} // namespace

TEST_CASE("declaration vocabulary authors a representative nested tree", "[declaration]") {
  STATIC_REQUIRE(tree.count_ == 2);
  REQUIRE(tree.nodes_[0].name_.view() == "tool");
  REQUIRE(tree.nodes_[1].name_.view() == "run");
  REQUIRE(tree.nodes_[1].parent_ == 0);
  REQUIRE(tree.nodes_[1].positionals_[0].completion_.provider_.view() == "targets");
}

TEST_CASE("options model every value kind, action, and visibility", "[declaration][option]") {
  STATIC_REQUIRE(kinds_tree.nodes_[0].option_count_ == 8);
  REQUIRE(kinds_tree.nodes_[0].options_[0].action_ == etc::argpcli::option_action::set_true);
  REQUIRE(kinds_tree.nodes_[0].options_[1].visibility_ == etc::argpcli::visibility::hidden);
  REQUIRE(kinds_tree.nodes_[0].options_[4].visibility_ == etc::argpcli::visibility::deprecated);
  REQUIRE(kinds_tree.nodes_[0].options_[7].value_ == etc::argpcli::value_kind::floating);
}

TEST_CASE("positionals model required, optional, and bounded forms", "[declaration][positional]") {
  STATIC_REQUIRE(positional_tree.nodes_[0].positional_count_ == 3);
  REQUIRE(positional_tree.nodes_[0].positionals_[0].required_);
  REQUIRE_FALSE(positional_tree.nodes_[0].positionals_[1].required_);
  REQUIRE(positional_tree.nodes_[0].positionals_[2].maximum_count_ == 8);
}

TEST_CASE("command nodes reconcile with the name/path derivations", "[declaration][name][path]") {
  STATIC_REQUIRE(etc::argpcli::depth_of(tree.nodes_, 1) == 1);
  REQUIRE(run_path.size() == 2);
  REQUIRE(run_path[0].view() == "tool");
  REQUIRE(run_path.leaf().view() == "run");
}

TEST_CASE("the advanced tier binds an explicit capacity profile", "[declaration][capacity]") {
  STATIC_REQUIRE(
      std::is_same_v<std::remove_const_t<decltype(advanced)>, etc::argpcli::command_tree<compact>>);
  REQUIRE(advanced.nodes_[0].options_[0].long_name_.view() == "--flag");
}

TEST_CASE("over-long declaration text is flagged, not silently truncated",
          "[declaration][capacity]") {
  STATIC_REQUIRE(etc::argpcli::overflowed(overflowing));
  STATIC_REQUIRE_FALSE(etc::argpcli::overflowed(tree));
}

TEST_CASE("representative declarations satisfy every validation invariant",
          "[declaration][validation]") {
  STATIC_REQUIRE(etc::argpcli::valid(tree));
  STATIC_REQUIRE(etc::argpcli::valid(kinds_tree));
  STATIC_REQUIRE(etc::argpcli::valid(positional_tree));
  STATIC_REQUIRE(etc::argpcli::valid(advanced));
  STATIC_REQUIRE(etc::argpcli::valid(choice_default_tree));
  REQUIRE(etc::argpcli::coherent_completion(tree));
  REQUIRE(etc::argpcli::valid_constraints(tree));
  REQUIRE(etc::argpcli::distinct_generated_names(tree));
}

TEST_CASE("completion metadata distinguishes choices, static, path, and reserved-dynamic sources",
          "[declaration][completion]") {
  STATIC_REQUIRE(etc::argpcli::choice_completion("json", "text").kind_ ==
                 etc::argpcli::completion_kind::choices);
  STATIC_REQUIRE(etc::argpcli::static_completion("debug", "release").kind_ ==
                 etc::argpcli::completion_kind::static_values);
  // Static candidates suggest without constraining, so they annotate a text value.
  STATIC_REQUIRE(hint_tree.nodes_[0].options_[0].value_ == etc::argpcli::value_kind::text);
  STATIC_REQUIRE(hint_tree.nodes_[0].options_[1].completion_.kind_ ==
                 etc::argpcli::completion_kind::files);
  STATIC_REQUIRE(hint_tree.nodes_[0].positionals_[0].completion_.kind_ ==
                 etc::argpcli::completion_kind::directories);
  STATIC_REQUIRE(etc::argpcli::valid(hint_tree));
  REQUIRE(hint_tree.nodes_[0].options_[0].completion_.candidates_.size() == 2);
}

TEST_CASE("the reserved dynamic-provider identity is validated declaration data",
          "[declaration][completion]") {
  STATIC_REQUIRE(etc::argpcli::is_completion_provider("git-refs"));
  STATIC_REQUIRE_FALSE(etc::argpcli::is_completion_provider("bad target"));
  STATIC_REQUIRE(etc::argpcli::dynamic_completion("targets").provider_.view() == "targets");
  // A well-formed reserved identity passes; a malformed one is rejected with its
  // own rule, distinct from completion coherence.
  STATIC_REQUIRE(etc::argpcli::valid_completion_providers(tree));
  STATIC_REQUIRE(etc::argpcli::coherent_completion(bad_provider_tree));
  STATIC_REQUIRE_FALSE(etc::argpcli::valid_completion_providers(bad_provider_tree));
  REQUIRE_FALSE(etc::argpcli::valid(bad_provider_tree));
}
