export module centurion.daemon:support;

import centurion.store;
import std;

namespace centurion::daemon {

/**
 * @brief Current UTC wall-clock instant at millisecond resolution.
 *
 * The single clock reading used by supervision, recovery, and agent execution
 * so a run's timestamps come from one source.
 *
 * @return Millisecond-truncated `store::timestamp` for now.
 */
export auto utc_now() -> store::timestamp {
  return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
}

} // namespace centurion::daemon
