/**
 * @file
 * @brief The workspace execution supervisor: run ONE external command under stated limits (ADR-0058).
 *
 * This is the primitive every command-running capability is built on. It
 * spawns a child with an explicit executable and argument vector, a closed
 * environment, a pinned working directory, its own process group and a
 * deadline, captures bounded output, and reports how the child ended.
 *
 * What it does NOT do is as load-bearing as what it does, so both are stated
 * here rather than left to a reader's assumption:
 *
 *  - **No shell, ever.** There is no command string and no interpretation of
 *    one. `executable_` is a path and `arguments_` is a vector; quoting,
 *    globbing, redirection and `;` have no meaning to this supervisor.
 *  - **No PATH resolution.** The executable must be absolute. A relative name
 *    is refused rather than searched, so what runs can never depend on the
 *    daemon's environment or on a directory an attacker can prepend.
 *  - **No environment inheritance.** The child's environment is exactly what
 *    the caller lists. The daemon's own variables — including any credential
 *    it holds — are not passed through.
 *  - **The working directory is NOT a filesystem boundary.** Pinning the cwd
 *    to a workspace root is a convenience for the command. In the host-native
 *    topology the child runs as the daemon's uid and can write outside that
 *    root regardless of where it started. Nothing here claims otherwise, and
 *    nothing in this milestone delivers enforced filesystem confinement.
 *
 * The strongest containment claim this makes about a running child is the
 * closed environment; everything else here bounds what is STARTED and how it
 * is ENDED, not what it may touch once running.
 *
 * Every fallible boundary returns `std::expected`; no exception crosses it.
 */
export module centurion.exec;

export import :encoding;

import std;

export namespace centurion::exec {

/** @brief Why a command could not be supervised at all. */
enum class error_code : std::uint8_t {
  invalid_request, /**< The request violates a stated precondition (relative executable, absent root, empty argv). */
  spawn_failed,    /**< The child could not be started. */
  supervisor,      /**< The supervisor's own machinery failed (loop, pipes, timers). */
};

/** @brief A classified supervision failure. */
struct error {
  error_code  code_{};  /**< Stable classification. */
  std::string message_; /**< Diagnostic naming what was wrong. */
};

/** @brief One environment entry handed to the child. */
struct environment_entry {
  std::string name_;  /**< Variable name. */
  std::string value_; /**< Variable value. */
};

/** @brief One ceiling a child may be started under. */
enum class resource_limit : std::uint8_t {
  cpu_time,      /**< `RLIMIT_CPU`: CPU seconds, after which the kernel signals the child. */
  address_space, /**< `RLIMIT_AS`: virtual address space. */
  descriptors,   /**< `RLIMIT_NOFILE`: open file descriptors. */
  processes,     /**< `RLIMIT_NPROC`: processes. See the caveat on `resource_limits`. */
};

/**
 * @brief Ceilings applied to the child between fork and exec.
 *
 * An unset field means "do not touch that limit", which is not the same as
 * "unlimited": the child inherits whatever the daemon had.
 *
 * **`processes_` is not a per-child ceiling.** `RLIMIT_NPROC` is enforced per
 * REAL UID on both Linux and macOS, so it bounds every process that user is
 * running, not just this child's descendants. It still blunts a fork bomb, and
 * it is stated here rather than left for a reader to assume otherwise.
 *
 * **`address_space_bytes_` is opt-in** and unset by default. A ceiling on
 * virtual address space is measured in mappings rather than in memory actually
 * used, so a runtime that reserves a large arena up front dies under a limit
 * that sounds generous. macOS refuses `RLIMIT_AS` outright with `EINVAL`, and
 * it is reported as not applied there rather than silently ignored.
 */
struct resource_limits {
  std::optional<std::chrono::seconds> cpu_time_;            /**< CPU seconds. */
  std::optional<std::uint64_t>        address_space_bytes_; /**< Virtual address space, opt-in. */
  std::optional<std::uint64_t>        descriptors_;         /**< Open file descriptors. */
  std::optional<std::uint64_t>        processes_;           /**< Processes per real UID; see above. */
};

/** @brief What sort of workload a child is, which decides its default ceilings. */
enum class workload_kind : std::uint8_t {
  command,        /**< A workflow's own command: short, single-purpose, few descriptors. */
  provider_agent, /**< A headless provider agent: spawns tools and opens many connections. */
};

/**
 * @brief The default ceilings for a kind of workload.
 * @param kind What sort of child this is.
 * @return Ceilings suited to it.
 *
 * A `provider_agent` gets higher process and descriptor ceilings than a plain
 * command, because spawning tools and holding many connections is its normal
 * behaviour rather than a symptom. Neither kind sets an address-space ceiling:
 * that stays opt-in for the reason given on `resource_limits`.
 *
 * This enum is deliberately separate from the store's `command_kind`. The two
 * describe the same distinction for different purposes, and `centurion.exec`
 * must not depend on the store to run a process.
 */
[[nodiscard]] auto default_limits(workload_kind kind) noexcept -> resource_limits;

/** @brief Whether a ceiling was actually established on the child. */
struct limit_outcome {
  resource_limit limit_{};   /**< Which ceiling. */
  bool           applied_{}; /**< Whether the kernel accepted it for this child. */
};

/** @brief What to run, where, with what, and for how long. */
struct command_request {
  /** Absolute path to the executable. A relative path is refused, never searched. */
  std::filesystem::path executable_;
  /** Arguments after argv[0]; passed literally, never parsed. */
  std::vector<std::string> arguments_;
  /** The child's working directory, pinned from an existing directory. NOT a confinement boundary. */
  std::filesystem::path working_directory_;
  /** The child's COMPLETE environment. Nothing is inherited from the daemon. */
  std::vector<environment_entry> environment_;
  /** How long the child may run before the supervisor ends its process group. */
  std::chrono::milliseconds deadline_{std::chrono::seconds{60}};
  /** How long the group has to exit after `SIGTERM` before `SIGKILL`. */
  std::chrono::milliseconds termination_grace_{std::chrono::seconds{5}};
  /** Maximum bytes retained per stream; beyond it output is dropped and marked truncated. */
  std::size_t output_limit_{1U << 20U};
  /** Ceilings established on the child between fork and exec. */
  resource_limits limits_;
};

/** @brief How the child ended. */
enum class disposition : std::uint8_t {
  exited,    /**< The child exited on its own, with `exit_status_`. */
  signalled, /**< The child was terminated by a signal it did not choose. */
  timed_out, /**< The deadline expired and the supervisor ended the process group. */
};

/** @brief What one supervised command produced. */
struct command_outcome {
  disposition               disposition_{};        /**< How it ended. */
  int                       exit_status_{};        /**< Exit status when it exited. */
  int                       termination_signal_{}; /**< Signal that ended it, when one did. */
  std::string               standard_output_;      /**< Captured stdout, up to the limit. */
  std::string               standard_error_;       /**< Captured stderr, up to the limit. */
  bool                      output_truncated_{};   /**< Whether stdout hit the limit. */
  bool                      error_truncated_{};    /**< Whether stderr hit the limit. */
  std::chrono::milliseconds duration_{};           /**< Wall time from spawn to reap. */
  /**
   * @brief What became of each ceiling the request asked for.
   *
   * Only limits the request actually set appear. A limit the kernel refused is
   * present with `applied_` false rather than absent, because "we did not ask"
   * and "we asked and could not" are different facts about how contained this
   * child really was, and only the record can tell them apart afterwards.
   */
  std::vector<limit_outcome> limits_;
};

/**
 * @brief Validate a request against the preconditions this supervisor states.
 *
 * Exposed separately so a caller can refuse a bad request before committing
 * anything durable, and so the rules are testable without spawning.
 * @param request The request to check.
 * @return Nothing, or the first violated precondition.
 */
[[nodiscard]] auto validate(const command_request& request) -> std::expected<void, error>;

/**
 * @brief Run one command to completion, a deadline, or a spawn failure.
 *
 * Blocks the calling thread for the child's lifetime on a loop of its own, so
 * it composes with any threading model without imposing one. The child runs in
 * its OWN process group: a deadline or a cancellation ends the whole group
 * (`SIGTERM`, a bounded grace, then `SIGKILL`), because a command that spawned
 * children of its own would otherwise leave them running after the supervisor
 * reported the command finished.
 * @param request What to run.
 * @return How it ended, or why it could not be supervised.
 */
[[nodiscard]] auto run(const command_request& request) -> std::expected<command_outcome, error>;

} // namespace centurion::exec
