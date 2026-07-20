import etc.argpcli;

// A value delimiter splits one occurrence into several appended values, so it
// is meaningful only on an append option; declaring one on a set option is
// incoherent. The tree builds, but asserting delimiter coherence must fail
// compilation with a rule-specific marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Delimiter on non-append",
    .options_ = etc::argpcli::options(
        etc::argpcli::opt({.long_name_ = "--tag",
                           .description_ = "Single tag",
                           .value_ = etc::argpcli::value_kind::text,
                           .action_ = etc::argpcli::option_action::set,
                           .value_delimiter_ = ','})),
});

static_assert(etc::argpcli::coherent_delimiters(invalid_tree),
              "argpcli declaration: delimiter on non-append option");
