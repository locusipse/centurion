/// @file
/// @brief The grant limits of `process.exec` and `clock`, parsed and checked (ADR-0060 section 5, ADR-0087 sections 2 to 4).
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
  std::string           entry_; ///< The entry as the grant wrote it: an absolute path.
  std::filesystem::path real_;  ///< Its `realpath` at the time the limits were parsed: what `execve` runs.
};

/// The environment a grant allows.
export struct env_limits {
  std::vector<std::string> allow_;  ///< Names the call's input may set.
  std::vector<std::string> pass_;   ///< Names copied from Centurion's environment when set there.
  std::vector<std::string> secret_; ///< A subset of `pass_`: copied, and scrubbed from the output.
};

/// The limits of a `process.exec` grant, checked against the file system as they stood when they were parsed.
export struct exec_limits {
  std::filesystem::path     worktree_;         ///< `realpath` of the worktree: an existing directory, never a root.
  std::vector<program>      programs_;         ///< One to `max_programs` entries.
  env_limits                env_;              ///< The environment.
  std::chrono::milliseconds max_deadline_;     ///< The longest a call may run.
  std::size_t               max_output_bytes_; ///< The most encoded bytes kept of each stream.
};

/// Whether @p name can be an environment variable name: a letter or `_`, then letters, digits and `_`.
/// @param name The candidate.
/// @return `true` when valid.
export [[nodiscard]] auto valid_env_name(std::string_view name) -> bool;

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

/// Finds the program `argv[0]` names: an exact entry, or a bare name equal to the basename of exactly one entry. It
/// never looks in `PATH`.
/// @param limits The parsed limits.
/// @param argv0 The first argument.
/// @return The `realpath` to execute, or why no single entry matches.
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
