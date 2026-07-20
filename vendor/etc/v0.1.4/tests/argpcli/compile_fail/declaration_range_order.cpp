import etc.argpcli;

// A two-ended range whose minimum exceeds its maximum accepts no value at all:
// every occurrence and any default would fail, so the declaration itself is
// the mistake. The tree builds, but asserting range ordering must fail
// compilation with a rule-specific marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Empty range",
    .options_ = etc::argpcli::options(
        etc::argpcli::opt({.long_name_ = "--jobs",
                           .description_ = "Worker count",
                           .value_ = etc::argpcli::value_kind::signed_integer,
                           .action_ = etc::argpcli::option_action::set,
                           .minimum_ = 9,
                           .maximum_ = 1})),
});

static_assert(etc::argpcli::ordered_ranges(invalid_tree),
              "argpcli declaration: minimum exceeds maximum");
