import etc.argpcli;

// A constraint group references `--missing`, which is not declared on the
// command (only `--present` is). The tree builds, but asserting constraint-
// reference validity must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Invalid constraint reference",
    .options_ = etc::argpcli::options(etc::argpcli::opt({.long_name_ = "--present", .description_ = "Here"})),
    .constraints_ = etc::argpcli::constraints(etc::argpcli::constraint({
        .kind_ = etc::argpcli::constraint_kind::mutual_exclusion,
        .name_ = "group",
        .members_ = etc::argpcli::members("--missing"),
    })),
});

static_assert(etc::argpcli::valid_constraints(invalid_tree),
              "argpcli declaration: invalid constraint reference");
