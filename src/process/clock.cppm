/// @file
/// @brief The `clock` capability: the wall time and a monotonic reading.
export module centurion.process.clock;

import std;
import centurion.capability;

namespace centurion::process::clock {

/// Builds the capability, with default `run_again`. It is open to every origin, for a reason it records: whether a generated
/// workflow may read the clock is undecided.
/// @return The capability, ready to register. It takes `{}` as limits and as input and returns `wall_ms`, UTC
///         milliseconds since the epoch, and `monotonic_ms`, steady-clock milliseconds, comparable only within one process.
export [[nodiscard]] auto make_capability() -> std::shared_ptr<capability::declared_capability>;

} // namespace centurion::process::clock
