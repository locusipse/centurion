/// @file
/// @brief The `clock` capability: the wall time and a monotonic reading (ADR-0087 section 3).
export module centurion.process.clock;

import std;
import centurion.engine.capability;

namespace centurion::process::clock {

/// Builds the capability, with default `run_again`.
/// @return The capability, ready to register. It takes `{}` as limits and as input and returns `wall_ms`, UTC
///         milliseconds since the epoch, and `monotonic_ms`, steady-clock milliseconds, comparable only within one process.
export [[nodiscard]] auto make_capability() -> std::shared_ptr<engine::capability::capability>;

} // namespace centurion::process::clock
