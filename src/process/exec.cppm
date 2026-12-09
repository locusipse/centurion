/// @file
/// @brief The `process.exec` capability: runs one granted command in the run's worktree (ADR-0060, ADR-0087 section 2).
///
/// Centurion's implementation of the engine's capability interface over the supervisor. It enforces the grant on every
/// call, builds the child's environment from the grant and nothing else, and runs the blocking supervisor on a thread
/// of its own for each call, so that nothing blocks the Lua home thread. It is not a sandbox: a granted command is
/// trusted with the host.
export module centurion.process.exec;

import std;
import centurion.engine.capability;

namespace centurion::process::exec {

/// How the capability is built.
export struct options {
  /// How long a group has after SIGTERM before SIGKILL. Production uses five seconds; a test may shorten it.
  std::chrono::milliseconds grace_{5000};
};

/// Builds the capability, with default `once` and implementation `real`.
/// @param settings How it is built.
/// @return The capability, ready to register.
export [[nodiscard]] auto make_capability(options settings = {}) -> std::shared_ptr<engine::capability::capability>;

} // namespace centurion::process::exec
