# etc.config

Compile-time configuration schema plus a tiered runtime loader: typed,
validated entries declared as one `constexpr` value; overrides applied from
JSON files, environment variables, and invocation values (later sources win);
frozen into an immutable view with compile-time-checked typed access.

## Import

```cpp
import etc.config;
```

CMake target: `etc::config`. Links `etc::error` (`PUBLIC`) and `etc::json`
(`PRIVATE`, JSON override parsing).

## Usage

Declare the schema once, as a `constexpr` value. Each entry fixes its key, its
type (via the default), and optionally a description and validator:

```cpp
import etc.config;
import std;

namespace cfg = etc::config;

constexpr auto app_schema = cfg::schema{
    cfg::entry{.key_         = "daemon.port",
               .default_     = cfg::value{std::int64_t{47932}},
               .description_ = "Loopback TCP port.",
               .validator_   = [](const cfg::value& candidate) -> bool {
                 const auto port = std::get<std::int64_t>(candidate);
                 return port > 0 && port <= 65535;
               }},
    cfg::entry{.key_ = "daemon.log_level", .default_ = cfg::value{std::string_view{"info"}}},
    cfg::entry{.key_ = "daemon.replay", .default_ = cfg::value{true}},
    cfg::entry{.key_ = "model.temperature", .default_ = cfg::value{0.7}},
};
```

Load in tiers — every `apply_*` returns
`std::expected<void, cfg::error>` and rejects unknown keys, type mismatches,
and validator failures with a diagnostic naming the offending key:

```cpp
cfg::builder<app_schema> assembling;

auto file = assembling.apply_json_file(config_path);           // source::file
auto env  = assembling.apply_environment("MYAPP");             // source::environment, MYAPP_DAEMON_PORT etc.
auto cli  = assembling.set("daemon.port", std::int64_t{48100}); // source::invocation

const auto config = std::move(assembling).freeze();            // immutable view
```

Read with compile-time key resolution — a typo'd key or wrong assumed type is
a build error, and each value reports which tier supplied it:

```cpp
std::int64_t     port  = config.get<"daemon.port">();
std::string_view level = config.get<"daemon.log_level">();
cfg::source      from  = config.origin<"daemon.port">();        // built_in/file/environment/invocation
```

## Key surface

| Name | Description |
|------|-------------|
| `schema<n>` / `entry` | The `constexpr` declaration: dotted key, typed default, optional description and validator. `is_valid()` gates malformed schemas. |
| `value` | Schema-side variant: `bool`, `std::int64_t`, `double`, `std::string_view`. |
| `builder<schema>` | Mutable accumulator: `apply_json`, `apply_json_file`, `apply_environment(prefix, lookup)`, `set`, `set_text`; `freeze() &&` produces the view. |
| `view<schema>` | Immutable result: `get<"key">()` (compile-time key + concrete type), `origin<"key">()`. |
| `source` | Override tiers: `built_in < file < environment < invocation`. |
| `error_code` / `error` | The domain's classified errors (`etc::basic_error`). |

## Notes

- Keys are dotted lower-case (`daemon.port`); JSON override files mirror that
  as nested objects (`{"daemon": {"port": 48100}}`). Arrays and `null` are
  rejected — they are not configuration values.
- Environment lookup is injectable (`environment_lookup`) so tests fake the
  environment without touching the process.
- `apply_environment` maps `daemon.port` to `<PREFIX>_DAEMON_PORT` and parses
  the text to the entry's declared type.

## Files

- `config.cppm` — primary interface, re-exporting the partitions.
- `schema.cppm` — `:schema` partition (compile-time declaration).
- `loader.cppm` / `loader.cpp` — `:loader` partition (builder, view, tiers).
- `error.cppm` — `:error` partition (domain error).
