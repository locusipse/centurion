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

### Where records go

The console transport follows the conventional Unix split:

| Level | Stream |
|-------|--------|
| `trace`, `debug`, `info` | **stdout** (progress) |
| `warn`, `error`, `critical` | **stderr** (diagnostics) |

So a consumer can pipe stdout for data while diagnostics stay on the terminal,
and a process test can grep stderr for an error without also capturing stdout.
`is_diagnostic(level)` is the exported predicate, usable at compile time.

The split governs the console transport only. An installed `set_sink` observer
still receives **every** record at every level, whichever stream the transport
used — the split never hides a record from an observer. The line format is
unchanged and pinned: `[timestamp] [level] message`.

> **Behavior change in this release.** Before it, every level went through
> spdlog's default `stdout_color_mt` logger, so `error` and `critical` landed
> on **stdout**. Anyone redirecting streams — capturing stdout expecting to
> see errors there, or asserting that stderr is empty — must update. Consumers
> that only read records through `set_sink` are unaffected.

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
| `is_diagnostic(level)` | Whether the level routes to stderr (`warn` and above); `constexpr`. |

## Notes

- The sink observes records *in addition to* the spdlog transport, after the
  same level filter, at every level regardless of the stream split. Delivery is
  serialized against installation; the sink may be invoked from any logging
  thread.
- The transport uses two named loggers (stdout and stderr) rather than spdlog's
  default. Their pattern is set explicitly so the line format cannot drift with
  a spdlog default — a named logger under spdlog's `%+` would otherwise prefix
  every line with the logger name.
- spdlog is pinned to the same version as centurion's
  (1.17.0, URL + SHA256) so adoption requires no version negotiation.

## Files

- `log.cppm` — module interface.
- `log.cpp` — implementation unit; the only file that includes `<spdlog/spdlog.h>`.
