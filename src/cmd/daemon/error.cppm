export module centurion.daemon.error;

import std;

namespace centurion::daemon {

/** @brief Daemon engine error with source location and an optional error code. */
export class error {
  std::string                    _message;
  std::source_location           _location;
  std::optional<std::error_code> _code;

public:
  /**
   * @brief Construct an error from a message string.
   * @param message Human-readable description of the error.
   * @param location Source location where the error was created.
   */
  explicit error(std::string message, std::source_location location = std::source_location::current())
      : _message(std::move(message)), _location(location) {
  }

  /**
   * @brief Construct an error from an error code.
   * @param code The error code whose message becomes the error message.
   * @param location Source location where the error was created.
   */
  explicit error(std::error_code code, std::source_location location = std::source_location::current())
      : _message(code.message()), _location(location), _code(code) {
  }

  /**
   * @brief Construct an error from an `errno` value.
   * @param errno_value The `errno` value from a failed system call.
   * @param location Source location where the error was created.
   */
  explicit error(int errno_value, std::source_location location = std::source_location::current())
      : error(std::error_code(errno_value, std::system_category()), location) {
  }

  /**
   * @brief Return the human-readable error message.
   * @return Reference to the stored message.
   */
  [[nodiscard]] auto message() const noexcept -> const std::string& {
    return _message;
  }

  /**
   * @brief Return the source location where the error was created.
   * @return Reference to the stored source location.
   */
  [[nodiscard]] auto location() const noexcept -> const std::source_location& {
    return _location;
  }

  /**
   * @brief Return the optional error code.
   * @return Reference to the stored optional code.
   */
  [[nodiscard]] auto code() const noexcept -> const std::optional<std::error_code>& {
    return _code;
  }
};

} // namespace centurion::daemon
