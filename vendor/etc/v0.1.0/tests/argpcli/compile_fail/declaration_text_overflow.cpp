import etc.argpcli;

// A command name longer than the profile's max_text records an overflow. The
// tree builds (never a silent truncation), and asserting that no string
// overflowed must fail compilation with a rule-specific marker, proving that
// text-capacity exhaustion is a hard error rather than a truncated declaration.
constexpr etc::argpcli::capacities tiny{.max_text_ = 4};
constexpr auto invalid_tree = etc::argpcli::cmd<tiny>({.name_ = "toolongname", .summary_ = "x"});

static_assert(!etc::argpcli::overflowed(invalid_tree), "argpcli declaration: text exceeds max_text");
