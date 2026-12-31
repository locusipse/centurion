/// @file
/// @brief The `process.exec` capability: runs one granted command in the run's worktree.
///
/// Centurion's implementation of the engine's capability interface over the supervisor. It enforces the grant on every
/// call, builds the child's environment from the grant plus two variables of its own, and runs the blocking supervisor on
/// a thread of its own for each call, so that nothing blocks the Lua home thread. It is not a sandbox: a granted command is
/// trusted with the host.
///
/// A host with pools adds `CENTURION_POOL_DATABASE` and, for a step that holds slots, `CENTURION_POOL_LEASE`, which no
/// grant may set either.
///
/// The two variables are `HOME`, the root run's own directory beside its worktree (made empty with mode 0700 on the run's
/// first call, kept for its later ones), and `GIT_CONFIG_NOSYSTEM=1`. A grant names neither, so a command never reaches
/// the operator's keys, git configuration, credential helpers or logins through them.
export module centurion.process.exec;

import std;
import centurion.capability;
import centurion.pool_lease;

namespace centurion::process::exec {

/// How the capability is built.
export struct options {
  /// How long a group has after SIGTERM before SIGKILL. Production uses five seconds; a test may shorten it.
  std::chrono::milliseconds grace_{5000};
  /// The worktree path of a root run, by its id, or none when this runtime cannot name one. The run's `HOME` is made beside
  /// it, so a call of a run it cannot name is `home_unavailable`, whichever form the grant's worktree takes. A grant
  /// with `worktree: {"root_run": true, "repository": ...}` needs it. The path is checked on every call: it is missing
  /// (`worktree_missing`) until the run's first agent call makes it, and a path that is not a work tree of the granted
  /// repository is `worktree_mismatch`.
  std::function<std::optional<std::filesystem::path>(std::string_view)> worktree_for_root_run_{};
  /// What a step's command gets to take part in the host's pools: the database's name and, when the step holds slots, a
  /// lease of them that lives as long as the call. None adds nothing.
  pool_lease::provider pools_{};
  /// Which attempt of its step an activity is running, from 1, or none when that cannot be read. A held call of a later
  /// attempt waits until its folder is free. Not set, every call counts as a first attempt.
  std::function<std::optional<std::uint64_t>(std::string_view activity_id)> attempt_of_{};
  /// What takes a lock on the held folder, as `flock` does, `errno` and all. Not set, `flock`; a test stands for a file
  /// system here.
  std::function<int(int descriptor, int operation)> lock_{};
};

/// Builds the capability, with default `once` and implementation `real`. Only an installed bundle may call it: a call from a
/// generated workflow, such as a script run, fails with `exec_admission_refused`.
/// @param settings How it is built.
/// @return The capability, ready to register.
export [[nodiscard]] auto make_capability(options settings = {}) -> std::shared_ptr<capability::declared_capability>;

} // namespace centurion::process::exec
