import std;
import etc.argpcli;
// help_page<Tree, Command> with Command >= Tree.size() must fail to compile
// with the marker "argpcli help: command index out of range".
constexpr auto tree = etc::argpcli::cmd({.name_ = "tool"});
auto const& page = etc::argpcli::help_page<tree, 1>;
