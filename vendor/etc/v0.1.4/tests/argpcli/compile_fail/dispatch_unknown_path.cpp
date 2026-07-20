import std;
import etc.argpcli;

// A find_command path segment that names no child must fail compilation with
// the rule-specific marker, so a typo cannot bind a handler to the wrong
// command.
constexpr auto tree = etc::argpcli::cmd({
    .name_ = "tool",
    .summary_ = "Tool",
    .cmds_ = etc::argpcli::cmds(etc::argpcli::cmd({.name_ = "run", .summary_ = "Run"})),
});

constexpr auto index = etc::argpcli::find_command<tree>("rnu");
