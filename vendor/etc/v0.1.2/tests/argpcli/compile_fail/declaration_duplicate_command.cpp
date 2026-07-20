import etc.argpcli;

// Two sibling subcommands share the name `child`. The tree builds, but asserting
// sibling command-name uniqueness must fail compilation with a rule-specific
// marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Duplicate command name",
    .cmds_ =
        etc::argpcli::cmds(etc::argpcli::cmd({.name_ = "child", .summary_ = "First child"}),
                             etc::argpcli::cmd({.name_ = "child", .summary_ = "Second child"})),
});

static_assert(etc::argpcli::unique_command_names(invalid_tree),
              "argpcli declaration: duplicate command name");
