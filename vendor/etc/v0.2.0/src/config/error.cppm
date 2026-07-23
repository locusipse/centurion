export module etc.config:error;

import etc.error;
import std;

namespace etc::config {

/** @brief Stable classification for configuration failures. */
export enum class error_code {
  invalid_configuration, /**< A document is malformed, a key is unknown, or a value is out of range. */
  io,                    /**< A configuration file could not be read. */
};

/** @brief Classified error returned by the configuration API. */
export using error = etc::basic_error<error_code>;

} // namespace etc::config
