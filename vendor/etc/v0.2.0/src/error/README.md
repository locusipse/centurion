# etc.error

Classified error carrier shared by every `etc` domain — a scoped error code,
an owned diagnostic message, and the `std::source_location` of the failure.

## Import

```cpp
import etc.error;
```

CMake target: `etc::error`. No third-party dependencies.

## Usage

Each domain keeps its own documented `error_code` enum — the stable,
branchable half of the error discipline — and collapses its carrier to an
alias of `basic_error`:

```cpp
import etc.error;
import std;

namespace my_domain {

enum class error_code { not_found, malformed };
using error = etc::basic_error<error_code>;

auto lookup(std::string_view name) -> std::expected<int, error> {
  if (name.empty()) {
    return std::unexpected(error(error_code::malformed, "empty name"));
  }
  // ...
  return std::unexpected(error(error_code::not_found, std::format("no entry \"{}\"", name)));
}

} // namespace my_domain

// Call sites branch on the code and render the diagnostic:
auto result = my_domain::lookup("model");
if (!result) {
  if (result.error().code() == my_domain::error_code::not_found) { /* recover */ }
  std::println(stderr, "{} (from {}:{})", result.error().message(),
               result.error().location().file_name(), result.error().location().line());
}
```

## Key surface

| Name | Description |
|------|-------------|
| `error_code_type` | Concept: a scoped enum usable as a domain's classification. |
| `basic_error<code_t>` | The carrier: `code()`, `message()`, `location()`. Location is captured automatically at the construction site. |

## Notes

- The repo-wide propagation convention is
  `std::expected<T, etc::basic_error<Code>>`; see `etc.config` and `etc.json`
  for domains built this way.
- `basic_error` owns its message (`std::string`), so it is safe to return
  across any lifetime boundary.

## Files

- `error.cppm` — the whole module.
