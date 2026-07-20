export module etc.log;

import std;

namespace etc::log {

/**
 * @brief Severity of a log record, ordered from most to least verbose.
 */
export enum class level { trace, debug, info, warn, error, critical };

/**
 * @brief Whether a level is routed to stderr rather than stdout.
 *
 * The console transport follows the conventional Unix split: `warn`, `error`,
 * and `critical` are diagnostics and go to **stderr**; `trace`, `debug`, and
 * `info` are progress and go to **stdout**. A consumer can therefore pipe
 * stdout for data while diagnostics stay on the terminal, and a process test
 * can grep stderr for an error without also capturing stdout.
 *
 * The split governs only the console transport. An installed sink
 * (@ref set_sink) still observes every record at every level regardless of
 * which stream the transport used.
 *
 * @param severity Level to classify.
 * @return True when the level is written to stderr.
 */
export [[nodiscard]] constexpr auto is_diagnostic(level severity) -> bool {
  return severity >= level::warn;
}

/**
 * @brief The lower-case name of a level, e.g. `"warn"`.
 * @param severity Level to name.
 * @return A static view of the level's canonical spelling.
 */
export [[nodiscard]] constexpr auto level_name(level severity) -> std::string_view {
  switch (severity) {
  case level::trace:
    return "trace";
  case level::debug:
    return "debug";
  case level::info:
    return "info";
  case level::warn:
    return "warn";
  case level::error:
    return "error";
  case level::critical:
    return "critical";
  }
  return "info";
}

/**
 * @brief The typed value of one structured field.
 *
 * String values are borrowed views; everything else is stored by value. An
 * `int` literal lands as `std::int64_t`, a string literal as
 * `std::string_view` (the variant's converting constructor under P0608 never
 * selects `bool` for either).
 */
export using field_value = std::variant<bool, std::int64_t, std::uint64_t, double, std::string_view>;

/**
 * @brief One structured key/value attached to a log record.
 *
 * Both the key and any string value borrow the emitting call's storage and
 * are valid only for the duration of the sink invocation.
 */
export struct field {
  /** @brief Field name; conventionally lower_snake_case. */
  std::string_view key_{};
  /** @brief Typed field value. */
  field_value value_{};
};

/**
 * @brief One observable log record: severity, message, and structured fields.
 *
 * Delivered to an installed sink (see @ref set_sink) after level filtering,
 * exactly as the backend emits it minus transport formatting (timestamps,
 * colors). The message and field views borrow the emitting call's storage and
 * are valid only for the duration of the sink invocation; copy what must
 * outlive the callback.
 */
export struct record {
  /** @brief Severity the record was emitted at. */
  level level_{level::info};
  /** @brief The fully formatted message text; borrowed for the callback. */
  std::string_view message_{};
  /** @brief Structured fields in emission order; borrowed for the callback. */
  std::span<field const> fields_{};
};

/**
 * @brief Set the global minimum level; records below it are dropped.
 *
 * This module is the level's single authority: it filters here and mirrors
 * the value into the spdlog backend. Setting spdlog's level directly (another
 * library, `SPDLOG_LEVEL`) is unsupported — the module's filter would not
 * follow it.
 *
 * @param minimum Least severe level still emitted.
 */
export auto set_level(level minimum) -> void;

/**
 * @brief Install an observer invoked for every emitted record.
 *
 * The sink observes records after level filtering, in addition to the backend
 * transport, so tests can assert on log output without scraping the console.
 * It receives every record at every level, including those the transport
 * routed to stderr (see @ref is_diagnostic) — the stream split never hides a
 * record from an observer. An
 * empty function removes the current sink. The sink may be invoked from any
 * thread that logs; installation is serialized against delivery. The sink is
 * invoked outside the module's lock, so it may itself log or replace the sink
 * — an unconditionally-logging sink still recurses forever, which is the
 * caller's loop to break. A record emitted concurrently with `set_sink` may
 * be delivered to the outgoing sink.
 *
 * @param sink Callback receiving each emitted record, or empty to remove.
 */
export auto set_sink(std::function<void(record const&)> sink) -> void;

/**
 * @brief Emit one record with structured fields.
 *
 * The transport line renders the fields logfmt-style after the message
 * (`message key=value …`) as a readable best effort; the sink receives them
 * as data, and @ref to_json renders them with full fidelity.
 *
 * @param severity Severity to emit at.
 * @param message The message text.
 * @param fields Structured fields, emitted in order.
 */
export auto emit(level severity, std::string_view message, std::span<field const> fields) -> void;

/**
 * @brief Emit one pre-formatted record without fields.
 *
 * The formatting templates below fold their arguments and forward here; this
 * is also the injection point the exported templates need visible.
 *
 * @param severity Severity to emit at.
 * @param message The formatted message text.
 */
export auto emit(level severity, std::string_view message) -> void;

/**
 * @brief Render one record as a single-line JSON object.
 *
 * The shape is `{"level":"…","message":"…", <fields in order>}` — the NDJSON
 * line shape structured-log collectors ingest. Strings are escaped per
 * RFC 8259 by the `etc.json` writer. A non-finite double field is rendered as
 * its textual form in a JSON string (dropping the whole line would lose
 * more). A field keyed `"level"` or `"message"` produces a duplicate name;
 * consumers conventionally take the last, but avoid those keys.
 *
 * @param observed The record to render, typically inside a sink.
 * @return The JSON line, without a trailing newline.
 */
export [[nodiscard]] auto to_json(record const& observed) -> std::string;

/**
 * @brief Log a formatted message at trace level.
 * @tparam args_t Format argument types.
 * @param fmt Compile-time-checked format string.
 * @param args Format arguments.
 */
export template <typename... args_t>
auto trace(std::format_string<args_t...> fmt, args_t&&... args) -> void {
  emit(level::trace, std::format(fmt, std::forward<args_t>(args)...));
}

/**
 * @brief Log a formatted message at debug level.
 * @tparam args_t Format argument types.
 * @param fmt Compile-time-checked format string.
 * @param args Format arguments.
 */
export template <typename... args_t>
auto debug(std::format_string<args_t...> fmt, args_t&&... args) -> void {
  emit(level::debug, std::format(fmt, std::forward<args_t>(args)...));
}

/**
 * @brief Log a formatted message at info level.
 * @tparam args_t Format argument types.
 * @param fmt Compile-time-checked format string.
 * @param args Format arguments.
 */
export template <typename... args_t>
auto info(std::format_string<args_t...> fmt, args_t&&... args) -> void {
  emit(level::info, std::format(fmt, std::forward<args_t>(args)...));
}

/**
 * @brief Log a formatted message at warn level.
 * @tparam args_t Format argument types.
 * @param fmt Compile-time-checked format string.
 * @param args Format arguments.
 */
export template <typename... args_t>
auto warn(std::format_string<args_t...> fmt, args_t&&... args) -> void {
  emit(level::warn, std::format(fmt, std::forward<args_t>(args)...));
}

/**
 * @brief Log a formatted message at error level.
 * @tparam args_t Format argument types.
 * @param fmt Compile-time-checked format string.
 * @param args Format arguments.
 */
export template <typename... args_t>
auto error(std::format_string<args_t...> fmt, args_t&&... args) -> void {
  emit(level::error, std::format(fmt, std::forward<args_t>(args)...));
}

/**
 * @brief Log a formatted message at critical level.
 * @tparam args_t Format argument types.
 * @param fmt Compile-time-checked format string.
 * @param args Format arguments.
 */
export template <typename... args_t>
auto critical(std::format_string<args_t...> fmt, args_t&&... args) -> void {
  emit(level::critical, std::format(fmt, std::forward<args_t>(args)...));
}

// ---------------------------------------------------------------------------
// Structured emission: a plain message plus typed key/value fields, e.g.
//   etc::log::info("user logged in", {{"user", name}, {"port", 8080}});
// The braced field list never matches the format templates (a braced list
// cannot deduce a template parameter), so the two families coexist.
// ---------------------------------------------------------------------------

/** @brief Log a message with structured fields at trace level. */
export inline auto trace(std::string_view message, std::initializer_list<field> fields) -> void {
  emit(level::trace, message, std::span<field const>{fields.begin(), fields.size()});
}
/** @brief Log a message with structured fields at debug level. */
export inline auto debug(std::string_view message, std::initializer_list<field> fields) -> void {
  emit(level::debug, message, std::span<field const>{fields.begin(), fields.size()});
}
/** @brief Log a message with structured fields at info level. */
export inline auto info(std::string_view message, std::initializer_list<field> fields) -> void {
  emit(level::info, message, std::span<field const>{fields.begin(), fields.size()});
}
/** @brief Log a message with structured fields at warn level. */
export inline auto warn(std::string_view message, std::initializer_list<field> fields) -> void {
  emit(level::warn, message, std::span<field const>{fields.begin(), fields.size()});
}
/** @brief Log a message with structured fields at error level. */
export inline auto error(std::string_view message, std::initializer_list<field> fields) -> void {
  emit(level::error, message, std::span<field const>{fields.begin(), fields.size()});
}
/** @brief Log a message with structured fields at critical level. */
export inline auto critical(std::string_view message, std::initializer_list<field> fields) -> void {
  emit(level::critical, message, std::span<field const>{fields.begin(), fields.size()});
}

} // namespace etc::log
