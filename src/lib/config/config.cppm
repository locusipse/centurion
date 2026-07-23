export module centurion.config;

export import :error;
export import :service_plane;

import std;

namespace centurion::config {

/**
 * @brief Resolved `~/.centurion/` configuration- and credential-directory layout.
 *
 * `~/.centurion/` is the host-side configuration and credential directory
 * defined by ADR-0003 and the GAP-011/GAP-019 layout decision it pulls
 * forward. It is bind-mounted into the `centuriond` container and is a
 * public, documented surface (see README.md "Configuration and credentials").
 *
 * This slice wires exactly two files under that directory: `config`, a JSON
 * settings file forming the "user" tier of the GAP-011 precedence order
 * (`built-in < system < user < project < invocation`), and `token`, the
 * daemon-written loopback bearer-token file (question 814). The "system" and
 * "project" tiers of the general GAP-011 order have no defined path yet and
 * are not part of this slice; only built-in defaults, this user-level file,
 * and an environment-variable override are resolved today (see
 * `resolve_endpoint_port`).
 */
export struct paths {
  std::filesystem::path home_;          /**< `~/.centurion` directory. */
  std::filesystem::path config_;        /**< `~/.centurion/config`; JSON settings file. */
  std::filesystem::path token_;         /**< `~/.centurion/token`; daemon-written loopback bearer token. */
  std::filesystem::path service_plane_; /**< `~/.centurion/service-plane.json`; restart-bound service policy. */
  std::filesystem::path runtime_;       /**< `~/.centurion/runtime`; owner-only local-socket directory. */
};

/**
 * @brief Resolve the `~/.centurion/` layout paths for the current user.
 * @param directory_override Overrides the resolved `~/.centurion` directory itself; primarily for tests. Empty resolves it from `$HOME` (or `$USERPROFILE` when `$HOME` is unset).
 * @return Resolved layout paths, or `unresolved_home` when no home directory is configured and no override was supplied.
 */
export auto resolve_paths(std::optional<std::filesystem::path> directory_override = std::nullopt) -> std::expected<paths, error>;

/**
 * @brief Create `~/.centurion/` with owner-only permissions if it does not already exist.
 * @param layout Resolved layout paths.
 * @return Success (including when the directory already exists), or a classified `io` error.
 */
export auto ensure_directory(const paths& layout) -> std::expected<void, error>;

/** @brief Settings read from `~/.centurion/config`, the layout's user-tier override file. */
export struct file_settings {
  std::optional<std::uint16_t> port_; /**< `"port"`; overrides `default_endpoint_port` when present. */
};

/**
 * @brief Load and parse `~/.centurion/config` if present.
 * @param layout Resolved layout paths.
 * @return Empty settings when the file is absent (built-in defaults apply in full); parsed settings when present; or `invalid_configuration` for malformed JSON, a non-object root, or an out-of-range/non-integer `"port"`. Never falls back silently on a malformed file.
 */
export auto load_file_settings(const paths& layout) -> std::expected<file_settings, error>;

/** @brief Well-known default loopback TCP port shared by the daemon and the CLI (question 808, decision 683). */
export constexpr std::uint16_t default_endpoint_port = 47932;

/** @brief Environment variable overriding the daemon's loopback endpoint port. */
export constexpr const char* endpoint_port_environment_variable = "CENTURION_PORT";

/**
 * @brief Resolve the daemon's loopback TCP endpoint port.
 *
 * Applies the GAP-011 precedence order narrowed to this slice's three
 * concrete tiers (tech-spec 468 decision "CLI endpoint discovery"):
 * `default_endpoint_port` < `~/.centurion/config`'s `"port"` <
 * `CENTURION_PORT`. A malformed config file or an invalid environment value
 * is a classified error, never a silent fallback to a lower tier. This
 * mechanism is shared by the daemon's listener binding and the CLI's
 * transport client (both land in M4); it is exercised standalone here.
 *
 * @param layout Resolved `~/.centurion/` layout paths.
 * @param environment_value_override Injected stand-in for `$CENTURION_PORT` (tests); empty reads the real process environment.
 * @return Resolved port, or an `invalid_configuration` error.
 */
export auto resolve_endpoint_port(const paths& layout, std::optional<std::string> environment_value_override = std::nullopt)
    -> std::expected<std::uint16_t, error>;

/**
 * @brief Read the daemon-written loopback bearer token, generating one if absent.
 *
 * Defines the token file's location, format (a single hex-encoded 256-bit
 * value, no trailing structure), and owner-only permission for the
 * `~/.centurion/` layout (ADR-0003, question 814: "the daemon generates the
 * token if absent and reads it on startup"). Wiring this into the daemon's
 * actual startup sequence and presenting it on every loopback TCP call is
 * the loopback-TCP-transport slice's responsibility (M4); this primitive
 * only establishes the durable file both sides will read.
 *
 * @param layout Resolved layout paths; `home_` must already exist (see `ensure_directory`).
 * @return The token (existing or freshly generated), or a classified `io`/`invalid_configuration` error.
 */
export auto ensure_bearer_token(const paths& layout) -> std::expected<std::string, error>;

} // namespace centurion::config
