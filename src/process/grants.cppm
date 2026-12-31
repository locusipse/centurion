/// @file
/// @brief The grant limits of `process.exec` and `clock`, parsed and checked.
///
/// A grant's limits are checked twice: by the wrapped grant policy when a root run starts (`check_grants`), and by the
/// capability on every call (`parse_exec_limits`). Every refusal is a message for `invalid_grant`. Unknown keys are
/// refused, and so is anything a later version might mean.
export module centurion.process.grants;

import std;
import centurion.engine.json;
import centurion.engine.store;

namespace centurion::process::grants {

/// The capability's name.
export inline constexpr std::string_view exec_name = "process.exec";
/// The clock capability's name.
export inline constexpr std::string_view clock_name = "clock";

/// The most programs a grant may list.
export inline constexpr std::size_t max_programs = 64;
/// The longest `max_deadline_ms`: one day.
export inline constexpr std::uint64_t max_deadline_ms = 86'400'000;
/// The most `max_output_bytes` a stream may be given: 4 MiB.
export inline constexpr std::uint64_t max_output_ceiling = std::uint64_t{4} * 1024U * 1024U;
/// The shortest secret value the capability will scrub; a shorter one fails the call.
export inline constexpr std::size_t min_secret_bytes = 8;

/// One granted program.
export struct program {
  std::string entry_; ///< The entry as the grant wrote it: an absolute path, or a script's `<label>:./<path>`.
  /// Of an absolute path, its `realpath` at the time the limits were parsed: what `execve` runs. Of a script, the
  /// relative `./<path>`, which the capability looks up in the folder each call runs in.
  std::filesystem::path real_;
};

/// The environment a grant allows.
export struct env_limits {
  std::vector<std::string> allow_;  ///< Names the call's input may set.
  std::vector<std::string> pass_;   ///< Names copied from Centurion's environment when set there.
  std::vector<std::string> secret_; ///< A subset of `pass_`: copied, and scrubbed from the output.
};

/// The limits of a `process.exec` grant, checked against the file system as they stood when they were parsed.
export struct exec_limits {
  std::filesystem::path     worktree_; ///< `realpath` of a static worktree: an existing directory, never a root.
  bool                      worktree_per_root_run_{false}; ///< `{"root_run": true, "repository": ...}`.
  std::filesystem::path     repository_;   ///< With `worktree_per_root_run_`: the repository the run's worktree must belong to.
  std::vector<program>      programs_;     ///< One to `max_programs` entries.
  env_limits                env_;          ///< The environment.
  std::chrono::milliseconds max_deadline_; ///< The longest a call may run.
  std::size_t               max_output_bytes_; ///< The most encoded bytes kept of each stream.
};

/// Whether @p name can be an environment variable name: a letter or `_`, then letters, digits and `_`.
/// @param name The candidate.
/// @return `true` when valid.
export [[nodiscard]] auto valid_env_name(std::string_view name) -> bool;

/// Whether @p name is set by `process.exec` itself for every call, so that no grant may pass, allow or keep it secret:
/// `HOME`, which is the run's own directory, `GIT_CONFIG_NOSYSTEM`, which keeps git from reading the host's configuration,
/// and `CENTURION_POOL_LEASE` and `CENTURION_POOL_DATABASE`, which say what the step holds of the host's pools.
/// @param name The variable's name.
/// @return `true` when it is the run's own.
export [[nodiscard]] auto is_run_owned_name(std::string_view name) -> bool;

/// Whether @p name is a vendor credential: `ANTHROPIC_*`, `CLAUDE_*`, `OPENAI_*` or `CODEX_*`, in any case.
/// @param name The variable's name.
/// @return `true` when it matches.
export [[nodiscard]] auto is_credential_name(std::string_view name) -> bool;

/// Whether @p path names a vendor agent: any component is `claude`, `codex`, `claude-code`, `@anthropic-ai` or
/// `@openai`, or the last starts with `claude-` or `codex-`, compared without regard to case. It looks at the text of
/// the path only; a caller checks both the entry and its `realpath`.
/// @param path The path.
/// @return `true` when it is refused.
export [[nodiscard]] auto is_vendor_agent_path(std::filesystem::path const& path) -> bool;

/// Reads and checks a `process.exec` grant's limits.
/// @param limits The grant's limits.
/// @return The limits with every path resolved, or why the grant is refused.
export [[nodiscard]] auto parse_exec_limits(engine::json::value limits) -> std::expected<exec_limits, std::string>;

/// Why a root run's worktree was refused: `worktree_missing` or `worktree_mismatch`. Neither is retryable.
export struct worktree_refusal {
  std::string code_;    ///< `worktree_missing` or `worktree_mismatch`.
  std::string message_; ///< A fixed text that names no path.
};

/// Checks the worktree a root-run grant resolved to, as `agent.run` checks the one it creates. The
/// candidate must be a real directory (not a symlink) that is not a filesystem root; its `.git` must be a regular file
/// that names a linked work tree's admin directory; that directory's `gitdir` file must point back at this `.git`; and its
/// `commondir` must resolve to the git common directory of `limits.repository_`. It reads files and runs no program.
/// @param limits Parsed limits with `worktree_per_root_run_` set.
/// @param candidate The path the host resolved for the root run.
/// @return The worktree's `realpath`, or `worktree_missing` (nothing there yet) or `worktree_mismatch` (not a work tree of the repository).
export [[nodiscard]] auto verify_root_run_worktree(exec_limits const& limits, std::filesystem::path const& candidate)
    -> std::expected<std::filesystem::path, worktree_refusal>;

/// Finds the program `argv[0]` names: an exact entry, or a bare name equal to the basename of exactly one entry that is
/// an absolute path. It never looks in `PATH`.
/// @param limits The parsed limits.
/// @param argv0 The first argument.
/// @return The `realpath` to execute, a script's relative path, or why no single entry matches.
export [[nodiscard]] auto resolve_program(exec_limits const& limits, std::string_view argv0)
    -> std::expected<std::filesystem::path, std::string>;

/// Checks a `clock` grant's limits.
/// @param limits The grant's limits.
/// @return Success when they are `{}`, or why not.
export [[nodiscard]] auto validate_clock_limits(engine::json::value limits) -> std::expected<void, std::string>;

/// The grant check Centurion adds to the runtime's policy: every `process.exec` and `clock` grant must be valid. Other
/// grants are not its concern.
/// @param grants A root run's requested grants.
/// @return Success, or the first refusal, naming the capability.
export [[nodiscard]] auto check_grants(std::span<const engine::store::capability_grant> grants)
    -> std::expected<void, std::string>;

} // namespace centurion::process::grants
