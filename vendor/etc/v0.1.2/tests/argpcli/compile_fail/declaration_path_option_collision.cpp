import etc.argpcli;

// A subcommand `copy` redeclares the visible long spelling `--verbose` (and the
// short name `-v`) already declared by its ancestor `tool`. Each command's own
// options are individually unique, so `unique_long_option_names` accepts the
// tree, but ADR 0006 forbids a visible option spelling from colliding across
// levels along an invocation path. The tree builds, but asserting the
// path-scoped option-collision rule must fail compilation with a rule-specific
// marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Option collides along an invocation path",
    .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "--verbose",
                                               .short_name_ = 'v',
                                               .value_ = etc::argpcli::value_kind::boolean,
                                               .action_ = etc::argpcli::option_action::set_true})),
    .cmds_ = etc::argpcli::cmds(etc::argpcli::cmd({
        .name_ = "copy",
        .summary_ = "Copy files",
        .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "--verbose",
                                                   .short_name_ = 'v',
                                                   .value_ = etc::argpcli::value_kind::boolean,
                                                   .action_ = etc::argpcli::option_action::set_true})),
    })),
});

static_assert(etc::argpcli::unique_path_option_names(invalid_tree),
              "argpcli declaration: option collides along invocation path");
