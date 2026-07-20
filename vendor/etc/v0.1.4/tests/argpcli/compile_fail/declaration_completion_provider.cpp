import etc.argpcli;

// A reserved dynamic-completion provider identity that is non-empty (so the
// per-kind completion coherence rule accepts it) but malformed as a stable
// identifier: representable, but incoherent. The tree builds, but asserting the
// reserved-provider grammar must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "deploy",
    .summary_ = "Malformed reserved provider",
    .positionals_ = etc::argpcli::positionals(etc::argpcli::pos({
        .name_ = "target",
        .description_ = "Dynamic target",
        .value_ = etc::argpcli::value_kind::text,
        .required_ = true,
        .maximum_count_ = 1,
        .completion_ = etc::argpcli::dynamic_completion("bad target"),
    })),
});

static_assert(etc::argpcli::valid_completion_providers(invalid_tree),
              "argpcli declaration: malformed completion provider");
