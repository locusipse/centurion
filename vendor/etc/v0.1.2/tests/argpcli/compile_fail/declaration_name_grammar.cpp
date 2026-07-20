import etc.argpcli;

// An option long name that omits the required `--` prefix is not a well-formed
// long option name. The tree builds, but asserting name validity must fail
// compilation with a rule-specific marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Malformed option name",
    .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "bad", .description_ = "Bad"})),
});

static_assert(etc::argpcli::valid_names(invalid_tree), "argpcli declaration: malformed name");
