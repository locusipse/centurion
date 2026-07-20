import etc.argpcli;

// Two options on one command share the long name `--dup`. The tree builds, but
// asserting option-name uniqueness must fail compilation with a rule-specific
// marker rather than silently accepting the collision.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Duplicate option name",
    .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "--dup", .description_ = "First"}),
                                 etc::argpcli::opt({.long_name_ = "--dup", .description_ = "Second"})),
});

static_assert(etc::argpcli::unique_long_option_names(invalid_tree),
              "argpcli declaration: duplicate option name");
