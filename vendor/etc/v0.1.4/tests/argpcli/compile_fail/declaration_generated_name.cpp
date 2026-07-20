import etc.argpcli;

// The boolean option `--color` reserves the synthesized negation `--no-color`,
// which the command also declares explicitly. The tree builds, but asserting
// generated-name distinctness must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Generated name collision",
    .options_ = etc::argpcli::options(
        etc::argpcli::opt({.long_name_ = "--color",
                      .description_ = "Enable color",
                      .value_ = etc::argpcli::value_kind::boolean,
                      .action_ = etc::argpcli::option_action::set_true,
                      .negatable_ = true}),
        etc::argpcli::opt({.long_name_ = "--no-color", .description_ = "Collides with negation"})),
});

static_assert(etc::argpcli::distinct_generated_names(invalid_tree),
              "argpcli declaration: generated name collision");
