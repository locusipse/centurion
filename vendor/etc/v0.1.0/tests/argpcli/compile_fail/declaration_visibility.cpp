import etc.argpcli;

// A required option that is hidden from every generated surface is incoherent: a
// user forced to supply it can never discover it. The tree builds, but asserting
// visibility coherence must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Incoherent visibility",
    .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "--token",
                                               .description_ = "Required but hidden",
                                               .required_ = true,
                                               .visibility_ = etc::argpcli::visibility::hidden})),
});

static_assert(etc::argpcli::coherent_visibility(invalid_tree),
              "argpcli declaration: incoherent visibility");
