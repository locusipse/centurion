# etc.log

Logging with compile-time-checked format strings, wrapping
[spdlog](https://github.com/gabime/spdlog) behind a module interface that
never leaks the header.

## Import

```cpp
import etc.log;
```

CMake target: `etc::log`. Links spdlog (pinned release archive, `PRIVATE` —
consumers never see its headers).

## Usage

```cpp
import etc.log;

etc::log::set_level(etc::log::level::debug);

etc::log::info("engine started (db: {})", db_path.string());
etc::log::warn("retry {} of {}", attempt, max_attempts);
etc::log::error("connect failed: {}", failure.message());
```

Format strings are `std::format_string`s, so a malformed format or an
argument-count mismatch fails to compile.

### Structured logging

Every level also accepts a message plus typed key/value fields:

```cpp
etc::log::info("user logged in", {{"user", name}, {"port", 8080}, {"ratio", 0.5}});
```

The transport line renders fields logfmt-style (`user logged in user=bob
port=8080 ratio=0.5`); the sink receives them as data (`record::fields_`);
and `to_json(record)` renders the NDJSON line collectors ingest, escaped by
the `etc.json` writer:

```cpp
etc::log::set_sink([&](etc::log::record const& observed) {
  stream << etc::log::to_json(observed) << '\n';
  // {"level":"info","message":"user logged in","user":"bob","port":8080,"ratio":0.5}
});
```

Field values are `bool`, `std::int64_t`, `std::uint64_t`, `double`, or
borrowed `std::string_view`; a non-finite double renders as its textual form
in a JSON string. Keys `"level"` and `"message"` are reserved by the JSON
shape.

### Observing records in tests

`set_sink` installs an observer that receives every level-filtered record —
tests assert on log output without scraping stderr:

```cpp
std::vector<std::string> seen;
etc::log::set_sink([&](etc::log::record const& observed) {
  seen.emplace_back(observed.message_);
});

etc::log::info("hello {}", 42);   // seen == {"hello 42"}

etc::log::set_sink({});           // remove; backend logging continues
```

The record's `message_` view borrows the emitting call's storage — copy it if
it must outlive the callback.

## Key surface

| Name | Description |
|------|-------------|
| `level` | `trace, debug, info, warn, error, critical`. |
| `set_level(level)` | Global minimum; records below it are dropped (backend and sink alike). |
| `trace/debug/info/warn/error/critical(fmt, args...)` | Formatted emission at each level. |
| `trace/debug/.../critical(message, {fields})` | Structured emission: message plus typed key/values. |
| `set_sink(fn)` | Install/remove an observer of formatted, level-filtered records. |
| `emit(level, message[, fields])` | Direct emission; the templates fold through this. |
| `record` / `field` / `field_value` | One observed record: `level_`, `message_`, `fields_` (all borrowed). |
| `to_json(record)` | Render one record as an NDJSON-style JSON line. |
| `level_name(level)` | The level's canonical lower-case spelling. |

## Notes

- The sink observes records *in addition to* the spdlog transport, after the
  same level filter. Delivery is serialized against installation; the sink may
  be invoked from any logging thread.
- spdlog is pinned to the same version as centurion's
  (1.17.0, URL + SHA256) so adoption requires no version negotiation.

## Files

- `log.cppm` — module interface.
- `log.cpp` — implementation unit; the only file that includes `<spdlog/spdlog.h>`.
