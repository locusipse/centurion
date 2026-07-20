import etc.argpcli;

constexpr auto tree = etc::argpcli::cmd({.name_ = "tool", .summary_ = "Invalid result index"});

using invalid_result = etc::argpcli::command_result<tree, 1>;

auto main() -> int {
  return sizeof(invalid_result);
}
