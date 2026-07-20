import etc.argpcli;

// A required positional follows an optional one, which is ambiguous to parse.
// The tree builds, but asserting positional ordering must fail compilation with
// a rule-specific marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Positional ordering",
    .positionals_ = etc::argpcli::positionals(
        etc::argpcli::pos({.name_ = "maybe", .description_ = "Optional", .required_ = false}),
        etc::argpcli::pos({.name_ = "must", .description_ = "Required", .required_ = true})),
});

static_assert(etc::argpcli::ordered_positionals(invalid_tree),
              "argpcli declaration: positional ordering");
