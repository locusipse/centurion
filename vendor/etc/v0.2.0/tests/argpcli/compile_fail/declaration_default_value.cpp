import etc.argpcli;

// A choice option declares a default (`yaml`) that is not a member of its own
// choice set (`json`, `text`). The completion metadata is otherwise coherent, so
// asserting default coherence must fail compilation with a rule-specific marker.
constexpr auto invalid_tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Incoherent default",
    .options_ = etc::argpcli::options(etc::argpcli::opt({
        .long_name_ = "--format",
        .description_ = "Output format",
        .value_ = etc::argpcli::value_kind::choice,
        .action_ = etc::argpcli::option_action::set,
        .default_value_ = "yaml",
        .completion_ = etc::argpcli::choice_completion("json", "text"),
    })),
});

static_assert(etc::argpcli::coherent_defaults(invalid_tree),
              "argpcli declaration: incoherent default value");
