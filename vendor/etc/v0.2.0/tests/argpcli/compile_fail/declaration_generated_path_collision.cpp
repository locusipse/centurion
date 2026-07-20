import etc.argpcli;

constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Generated path collision",
    .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "--color",
                                               .value_ = etc::argpcli::value_kind::boolean,
                                               .action_ = etc::argpcli::option_action::set_true,
                                               .negatable_ = true})),
    .cmds_ = etc::argpcli::cmds(etc::argpcli::cmd({
        .name_ = "run",
        .summary_ = "Run",
        .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "--no-color"})),
    })),
});

static_assert(etc::argpcli::unique_path_option_names(invalid_tree),
              "argpcli declaration: generated option collides along invocation path");
