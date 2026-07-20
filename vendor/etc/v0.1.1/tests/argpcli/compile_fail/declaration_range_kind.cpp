import etc.argpcli;

// Integer bounds only make sense on the integer value kinds; a range on a text
// option has no domain to check against. The tree builds, but asserting range
// coherence must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Range on non-integer",
    .options_ = etc::argpcli::options(
        etc::argpcli::opt({.long_name_ = "--name",
                           .description_ = "Bounded text",
                           .value_ = etc::argpcli::value_kind::text,
                           .action_ = etc::argpcli::option_action::set,
                           .minimum_ = 1})),
});

static_assert(etc::argpcli::coherent_ranges(invalid_tree),
              "argpcli declaration: range on non-integer value kind");
