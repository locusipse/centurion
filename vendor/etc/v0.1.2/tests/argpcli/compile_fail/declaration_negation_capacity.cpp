import etc.argpcli;

constexpr etc::argpcli::capacities caps{.max_text_ = 12};
constexpr auto invalid_tree = etc::argpcli::cmd<caps>({
    .name_ = "tool",
    .summary_ = "Negation",
    .options_ = etc::argpcli::options<caps>(etc::argpcli::opt<caps>({
        .long_name_ = "--abcdefghij",
        .value_ = etc::argpcli::value_kind::boolean,
        .action_ = etc::argpcli::option_action::set_true,
        .negatable_ = true,
    })),
});

static_assert(etc::argpcli::coherent_actions(invalid_tree),
              "argpcli declaration: negation exceeds max_text");
