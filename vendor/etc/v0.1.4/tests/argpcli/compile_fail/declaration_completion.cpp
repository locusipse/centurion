import etc.argpcli;

// A choice option carries `completion_kind::none` (the default) instead of its
// required closed candidate set: representable, but incoherent. The tree builds,
// but asserting completion coherence must fail compilation with a rule-specific
// marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Incoherent completion",
    .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "--format",
                                               .description_ = "Choice without candidates",
                                               .value_ = etc::argpcli::value_kind::choice,
                                               .action_ = etc::argpcli::option_action::set})),
});

static_assert(etc::argpcli::coherent_completion(invalid_tree),
              "argpcli declaration: incoherent completion metadata");
