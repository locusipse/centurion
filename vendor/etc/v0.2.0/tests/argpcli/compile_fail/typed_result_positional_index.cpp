import etc.argpcli;

constexpr auto tree = etc::argpcli::cmd({.name_ = "tool", .summary_ = "Invalid positional index"});

using invalid_result = etc::argpcli::positional_result_type<tree, 0, 0>;

auto main() -> int {
  return sizeof(invalid_result);
}
