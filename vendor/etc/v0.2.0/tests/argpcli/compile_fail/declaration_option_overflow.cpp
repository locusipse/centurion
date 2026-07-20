import etc.argpcli;

// A profile that admits a single option per command. Declaring two options must
// fail to compile with a rule-specific marker rather than silently dropping one,
// proving that count-capacity exhaustion is a hard error.
constexpr etc::argpcli::capacities one_option{.max_options_ = 1};
using cli = etc::argpcli::declaration_profile<one_option>;

constexpr auto invalid_tree = cli::cmd({
    .name_ = "tool",
    .summary_ = "Too many options",
    .options_ = cli::options(cli::opt({.long_name_ = "--first", .description_ = "First"}),
                             cli::opt({.long_name_ = "--second", .description_ = "Second"})),
});
