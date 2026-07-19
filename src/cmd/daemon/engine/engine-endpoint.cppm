export module centurion.daemon:endpoint;

import :error;

import std;

namespace centurion::daemon {

struct engine_configuration;

/**
 * @brief Resolve the loopback TCP port the listener should bind.
 * @param configuration Engine configuration; an explicit `listener_port_` wins outright.
 * @return Resolved port, or an `endpoint` error when the ~/.centurion layout or port discovery fails.
 */
export auto resolve_listener_port(const engine_configuration& configuration) -> std::expected<std::uint16_t, error>;

/**
 * @brief Resolve the loopback bearer token the listener should require.
 * @param configuration Engine configuration; an explicit `listener_token_` wins outright.
 * @return Resolved token, or an `endpoint` error when the ~/.centurion layout or token discovery fails.
 */
export auto resolve_listener_token(const engine_configuration& configuration) -> std::expected<std::string, error>;

/**
 * @brief Whether the container bind opt-in is set (ADR-0004).
 * @return `true` when `CENTURION_CONTAINER_BIND=1`, permitting a non-loopback bind.
 */
export auto container_bind_opt_in() -> bool;

} // namespace centurion::daemon
