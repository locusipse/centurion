export module centurion.log;

import std;

namespace centurion::log {

/** @brief Severity of one emitted record. */
enum class level {
  info,  /**< Routine operational milestone. */
  warn,  /**< Degraded but continuing behavior. */
  error, /**< Failed operation. */
};

/**
 * @brief Emit one fully formatted record to the backing sink.
 * @param severity Record severity.
 * @param message Formatted message text.
 */
auto emit(level severity, std::string_view message) -> void;

/**
 * @brief Log a routine operational message.
 *
 * A facade over the vendored logging library; consumers depend only on this
 * module, so the backing library is swappable. Messages format eagerly with
 * `std::format` semantics; the sink prepends timestamp and severity.
 *
 * @param format Compile-time checked format string.
 * @param args Format arguments.
 */
export template <typename... Args>
auto info(std::format_string<Args...> format, Args&&... args) -> void {
  emit(level::info, std::format(format, std::forward<Args>(args)...));
}

/**
 * @brief Log a degraded-but-continuing condition.
 * @param format Compile-time checked format string.
 * @param args Format arguments.
 */
export template <typename... Args>
auto warn(std::format_string<Args...> format, Args&&... args) -> void {
  emit(level::warn, std::format(format, std::forward<Args>(args)...));
}

/**
 * @brief Log a failed operation.
 * @param format Compile-time checked format string.
 * @param args Format arguments.
 */
export template <typename... Args>
auto error(std::format_string<Args...> format, Args&&... args) -> void {
  emit(level::error, std::format(format, std::forward<Args>(args)...));
}

} // namespace centurion::log
