export module centurion.error;

import std;

namespace centurion {

/**
 * @brief Satisfied by scoped enumeration types usable as a domain's error classification.
 *
 * Scoped-ness is enforced through convertibility: unscoped enumerators
 * implicitly convert to `int`, scoped ones don't.
 *
 * @tparam code_t Type to test.
 */
export template <class code_t>
concept error_code_type = std::is_enum_v<code_t> && !std::is_convertible_v<code_t, int>;

/**
 * @brief Shared carrier for one domain's classified errors.
 *
 * Each subsystem keeps its own documented `error_code` enum — the stable,
 * branchable half of the error discipline — and collapses its carrier class to
 * an alias of this template:
 * `export using error = centurion::basic_error<error_code>;`. The constructor
 * and accessor shapes match the per-domain classes this replaces, so call
 * sites and tests are unaffected by the migration.
 *
 * @tparam code_t Domain-specific error classification enum.
 */
export template <error_code_type code_t>
class basic_error {
  code_t               _code;
  std::string          _message;
  std::source_location _location;

public:
  /**
   * @brief Construct a classified error.
   * @param code Stable failure classification.
   * @param message Human-readable diagnostic context.
   * @param location Call site of the failure; captured automatically.
   */
  basic_error(code_t code, std::string message, std::source_location location = std::source_location::current())
      : _code(code), _message(std::move(message)), _location(location) {
  }

  /**
   * @brief Return the stable failure classification.
   * @return Domain error code.
   */
  [[nodiscard]] auto code() const noexcept -> code_t {
    return _code;
  }

  /**
   * @brief Return the human-readable diagnostic.
   * @return Message owned by this error.
   */
  [[nodiscard]] auto message() const noexcept -> std::string_view {
    return _message;
  }

  /**
   * @brief Return the source location where the error was created.
   * @return Reference to the captured location.
   */
  [[nodiscard]] auto location() const noexcept -> const std::source_location& {
    return _location;
  }
};

} // namespace centurion
