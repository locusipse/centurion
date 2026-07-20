import etc.argpcli;

constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Invalid negation",
    .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "--quiet",
                                               .value_ = etc::argpcli::value_kind::boolean,
                                               .action_ = etc::argpcli::option_action::set_false,
                                               .negatable_ = true})),
});

static_assert(etc::argpcli::coherent_actions(invalid_tree),
              "argpcli declaration: incoherent boolean negation");
