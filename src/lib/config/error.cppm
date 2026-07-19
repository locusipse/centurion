export module centurion.config:error;

import centurion.error;
import std;

namespace centurion::config {

/** @brief Stable classification for configuration- and layout-directory failures. */
export enum class error_code {
  invalid_configuration, /**< The config file exists but is malformed, or a value is out of range. */
  io,                    /**< A layout directory or file could not be read, created, or written. */
  unresolved_home,       /**< No home directory could be determined for the current user. */
};

/** @brief Classified error returned by the configuration/layout API. */
export using error = centurion::basic_error<error_code>;

} // namespace centurion::config
