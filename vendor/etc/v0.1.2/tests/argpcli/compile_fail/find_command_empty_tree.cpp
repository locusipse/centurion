import std;
import etc.argpcli;
// find_command<Tree>() on an empty tree must fail to compile with the marker
// "argpcli dispatch: empty tree".
constexpr auto empty = etc::argpcli::command_tree<>{};
constexpr auto index = etc::argpcli::find_command<empty>();
