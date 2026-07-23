export module centurion.daemon:endpoint;

import std;

namespace centurion::daemon {

/**
 * @brief Whether the container bind opt-in is set (ADR-0004).
 * @return `true` when `CENTURION_CONTAINER_BIND=1`, permitting a non-loopback bind.
 */
export auto container_bind_opt_in() -> bool;

} // namespace centurion::daemon
