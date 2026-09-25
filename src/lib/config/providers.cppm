/**
 * @file
 * @brief Provider configuration: which vendor agent CLIs a host may launch, and how.
 *
 * One closed JSON document names each vendor the host supports (`claude`,
 * `codex`, or the test `fixture`) with the absolute command to run, where
 * its credential comes from, the vendor state directory the child is given,
 * the `PATH` it runs with, the CLI version range it accepts, and optional
 * defaults (plan 1045 task 6592, tech spec D5/D10/D12/D15).
 *
 * **Credential values never enter this module.** A credential is a
 * reference: `none` (the vendor authenticates from its state directory),
 * `env:NAME` (read from the daemon's environment at launch), or `file:PATH`
 * (read from an owner-only file at launch). The loaded configuration holds
 * the name or path, never the secret, so nothing derived from it (the
 * digest, a diagnostic, a log line) can carry one.
 *
 * Closed like the service-plane document: an unknown or duplicate key, an
 * unknown vendor, or a malformed value fails loading with a named
 * `invalid_configuration` error rather than being ignored. What this module
 * does NOT check is whether the command exists or its version is in range:
 * an absent or out-of-range CLI is a readiness state (`unavailable`, tech
 * spec D3/D15), not a configuration error.
 */
module;

export module centurion.config:providers;

import :error;
import std;

export namespace centurion::config {

/** @brief Where a vendor's credential comes from. */
enum class credential_source : std::uint8_t {
  none,        /**< No credential: the vendor authenticates from its state directory. */
  environment, /**< `env:NAME`: the daemon's environment variable `NAME`. */
  file,        /**< `file:PATH`: an owner-only regular file. */
};

/** @brief A credential REFERENCE. It never holds the credential's value. */
struct provider_credential {
  credential_source     source_{credential_source::none}; /**< Where the value is read from at launch. */
  std::string           variable_;                        /**< Variable name for `environment`, else empty. */
  std::filesystem::path file_;                            /**< Absolute path for `file`, else empty. */
};

/** @brief Accepted CLI versions: at least `at_least_`, strictly below `below_`. */
struct provider_version_range {
  std::string at_least_; /**< Inclusive lower bound, dotted numeric. */
  std::string below_;    /**< Exclusive upper bound, dotted numeric, greater than `at_least_`. */
};

/** @brief One configured vendor. */
struct provider_settings {
  std::string                              vendor_;           /**< `claude`, `codex`, or `fixture`. */
  std::filesystem::path                    command_;          /**< Absolute path of the vendor CLI. */
  provider_credential                      credential_;       /**< Where the credential comes from. */
  std::filesystem::path                    state_dir_;        /**< Vendor state directory handed to the child. */
  std::vector<std::filesystem::path>       path_;             /**< The child's `PATH`, in order. */
  provider_version_range                   version_range_;    /**< CLI versions this host accepts. */
  std::optional<std::string>               default_model_;    /**< Model used when a request names none. */
  std::optional<std::chrono::milliseconds> default_deadline_; /**< Deadline used when a request names none. */
  std::optional<bool> usage_trusted_; /**< Whether reported usage settles budgets; absent defers to the probe. */
};

/** @brief Every configured vendor, sorted by vendor name. */
struct provider_configuration {
  std::vector<provider_settings> providers_; /**< At most one entry per vendor. */
};

/**
 * @brief Load and validate a provider configuration document.
 * @param file Absolute path of a real (non-symlink) regular file.
 * @return The validated configuration, or a named `invalid_configuration` error.
 *
 * A `file:` credential is inspected here (owner-owned, uniquely linked,
 * regular, no group or other permission bits) but not read.
 */
auto load_provider_configuration(const std::filesystem::path& file) -> std::expected<provider_configuration, error>;

/**
 * @brief Validate a provider configuration document already read into memory.
 * @param text The document.
 * @return The validated configuration, or a named `invalid_configuration` error.
 */
auto parse_provider_configuration(std::string_view text) -> std::expected<provider_configuration, error>;

/**
 * @brief The configuration's contribution to the effective-configuration fingerprint.
 * @param configuration A validated configuration.
 * @return SHA-256 hex over a canonical rendering of every field.
 *
 * A credential contributes its source and variable name or file path, so
 * renaming the variable changes the digest. Its VALUE contributes nothing:
 * the configuration never holds it, so no value can change the digest.
 */
[[nodiscard]] auto provider_configuration_digest(const provider_configuration& configuration) -> std::string;

/**
 * @brief Find one vendor's settings.
 * @return The settings, or `nullptr` when the vendor is not configured.
 */
[[nodiscard]] auto find_provider(const provider_configuration& configuration, std::string_view vendor) noexcept
    -> const provider_settings*;

/**
 * @brief Compare two dotted numeric versions.
 * @return Negative, zero or positive as `left` is below, equal to or above
 *   `right`; `std::nullopt` when either is not dotted numeric. Missing
 *   components compare as zero, so `2` equals `2.0.0`.
 */
[[nodiscard]] auto compare_versions(std::string_view left, std::string_view right) -> std::optional<int>;

} // namespace centurion::config
