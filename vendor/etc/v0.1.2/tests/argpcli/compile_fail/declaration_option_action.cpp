import etc.argpcli;

// The `count` action carries no parsed value and therefore requires a boolean
// option; pairing it with a text value is incoherent. The tree builds, but
// asserting action coherence must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Incoherent action",
    .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "--name",
                                               .description_ = "Text counted",
                                               .value_ = etc::argpcli::value_kind::text,
                                               .action_ = etc::argpcli::option_action::count})),
});

static_assert(etc::argpcli::coherent_actions(invalid_tree),
              "argpcli declaration: incoherent option action");
