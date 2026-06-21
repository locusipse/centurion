export module centurion.error;

import std;

namespace centurion {

/** @brief Error with a message, source location, and optional `std::error_code`. */
export class error {
  std::string                    _message;
  std::source_location           _location;
  std::optional<std::error_code> _code;

public:
  /**
   * @brief Construct an error from a message string.
   * @param message  Human-readable description of the error.
   * @param location Source location where the error was created.
   */
  explicit error(std::string message, std::source_location location = std::source_location::current())
      : _message(std::move(message)), _location(location) {
  }

  /**
   * @brief Construct an error from a `std::error_code`.
   * @param code     The error code; its message becomes the error message.
   * @param location Source location where the error was created.
   */
  explicit error(std::error_code code, std::source_location location = std::source_location::current())
      : _message(code.message()), _location(location), _code(code) {
  }

  /**
   * @brief Construct an error from an `errno` value.
   * @param errno_val The `errno` value (e.g. from a failed syscall).
   * @param location  Source location where the error was created.
   */
  explicit error(int errno_val, std::source_location location = std::source_location::current())
      : error(std::error_code(errno_val, std::system_category()), location) {
  }

  /**
   * @brief The human-readable error message.
   * @return Reference to the message string.
   */
  [[nodiscard]] auto message() const noexcept -> const std::string& {
    return _message;
  }

  /**
   * @brief The source location where the error was created.
   * @return Reference to the stored source location.
   */
  [[nodiscard]] auto location() const noexcept -> const std::source_location& {
    return _location;
  }

  /**
   * @brief The error code, if one was provided.
   * @return Reference to the optional code; empty when constructed from a bare message.
   */
  [[nodiscard]] auto code() const noexcept -> const std::optional<std::error_code>& {
    return _code;
  }
};

} // namespace centurion
