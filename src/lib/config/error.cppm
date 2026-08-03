/**
 * @file
 * @brief Defines errors shared by the configuration module partitions.
 *
 * The partition gives configuration parsing and filesystem validation one stable error vocabulary without exposing
 * implementation-specific JSON or operating-system failures to callers.
 * @see centurion.config
 * @see centurion.config:service_plane
 */
export module centurion.config:error;

import etc.error;
import std;

namespace centurion::config {

/** @brief Stable classification for configuration- and layout-directory failures. */
export enum class error_code {
  invalid_configuration, /**< The config file exists but is malformed, or a value is out of range. */
  io,                    /**< A layout directory or file could not be read, created, or written. */
  unresolved_home,       /**< No home directory could be determined for the current user. */
};

/** @brief Classified error returned by the configuration/layout API. */
export using error = etc::basic_error<error_code>;

} // namespace centurion::config
