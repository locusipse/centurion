/// @file
/// @brief The contract of the agent activity (ADR-0085): schemas, grant limits, call input, the headless Claude Code
/// argv, and the bounded answer parsed from its stdout.
///
/// Everything here is pure: no process, no filesystem except `verify_repository`, no clock. It builds on every
/// platform, with or without the Impulsor session library. The runner (`agent_run`) and the capability apply it.
export module centurion.host.agent_contract;

import std;

namespace centurion::host::agent_contract {

/// The capability a bundle is granted to call `centurion.agent@1`.
export inline constexpr std::string_view capability_name = "agent.run";
/// The implementation label recorded with every call.
export inline constexpr std::string_view implementation = "agent.run/claude-headless@1";
/// The lowest Claude Code version whose flags this contract uses.
export inline constexpr std::string_view minimum_claude_version = "2.1.337";

// Bounds of the contract, also stated in the schemas and in ADR-0085 section 8.
/// Prompt bytes, at most.
export inline constexpr std::size_t max_prompt_bytes = 65'536;
/// System text bytes, at most.
export inline constexpr std::size_t max_system_bytes = 16'384;
/// Minified answer-schema bytes, at most.
export inline constexpr std::size_t max_schema_bytes = 16'384;
/// Minified input bytes, at most.
export inline constexpr std::size_t max_input_bytes = 131'072;
/// Captured stdout bytes, at most.
export inline constexpr std::size_t max_stdout_bytes = 1'048'576;
/// Answer bytes, at most (minified for a structured answer).
export inline constexpr std::size_t max_answer_bytes = 65'536;
/// Encoded result bytes, at most.
export inline constexpr std::size_t max_result_bytes = 98'304;
/// Evidence cast bytes, at most.
export inline constexpr std::size_t max_cast_bytes = 32'768;
/// Permission denials copied into a result, at most.
export inline constexpr std::size_t max_denials = 32;
/// Models in a grant, at most.
export inline constexpr std::size_t max_models = 16;
/// Characters of a model name, at most.
export inline constexpr std::size_t max_model_chars = 64;
/// The shortest call deadline in milliseconds.
export inline constexpr std::uint64_t min_deadline_ms = 1'000;
/// The longest call deadline in milliseconds, below the default run admission deadline.
export inline constexpr std::uint64_t max_deadline_ms = 1'500'000;
/// The greatest per-call budget a grant may name, in US dollars.
export inline constexpr double max_budget_usd = 20.0;
/// Bytes of a repository path, at most.
export inline constexpr std::size_t max_repository_len = 4'096;

/// The canonical (minified) input schema of `centurion.agent@1`. Its SHA-256 is the descriptor's input digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto input_schema_json() -> std::string_view;
/// The canonical result schema. Its SHA-256 is the descriptor's result digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto result_schema_json() -> std::string_view;
/// The canonical schema of the `agent.run` grant limits. Its SHA-256 is the capability's limits digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto limits_schema_json() -> std::string_view;
/// The lowercase SHA-256 of `input_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto input_schema_sha256() -> std::string;
/// The lowercase SHA-256 of `result_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto result_schema_sha256() -> std::string;
/// The lowercase SHA-256 of `limits_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto limits_schema_sha256() -> std::string;

/// The closed grant limits of `agent.run`, after validation.
export struct limits {
  std::string              repository_;         ///< Absolute, normalized path of the repository the worktree is cut from.
  std::vector<std::string> vendors_;            ///< Allowed vendors. Only "claude" in v1.
  std::vector<std::string> models_;             ///< Allowed models, 1 to 16 entries.
  std::vector<std::string> efforts_;            ///< Allowed effort levels.
  std::vector<std::string> tools_;              ///< Allowed tools, a subset of Read, Grep, Glob, Edit, Write.
  double                   max_budget_usd_{0};  ///< Greatest per-call budget, above 0 and at most 20.
  std::uint64_t            max_deadline_ms_{0}; ///< Greatest per-call deadline, 1,000 to 1,500,000.
};

/// One call's input, after validation against its grant.
export struct input {
  std::string                vendor_;            ///< "claude".
  std::string                prompt_;            ///< The whole prompt: UTF-8, no NUL.
  std::string                model_;             ///< A granted model name.
  std::string                effort_;            ///< A granted effort level.
  std::vector<std::string>   tools_;             ///< Granted tools, in call order, unique.
  std::optional<std::string> schema_;            ///< The answer schema, minified.
  std::optional<std::string> system_;            ///< Text appended to the system prompt.
  double                     max_budget_usd_{0}; ///< Per-call budget in US dollars.
  std::uint64_t              deadline_ms_{0};    ///< Per-call deadline.
};

/// Checks the lexical form of a grant's repository path: a non-empty UTF-8 string of at most 4,096 bytes without control
/// characters, absolute, normalized and naming a directory (no `.` or `..` part, no trailing slash). It never touches the
/// filesystem. `agent.run` and `workspace.changes` grants share it.
/// @param text The grant's `repository` member.
/// @return The path as given, or a fixed reason that never repeats the caller's text.
export [[nodiscard]] auto repository_path(std::string_view text) -> std::expected<std::string, std::string>;

/// Validates grant limits against their closed schema and the host ceilings. The check is lexical: it never touches
/// the filesystem, so it is safe in a grant policy. `verify_repository` checks the disk.
/// @param limits_json The grant's limits object.
/// @return The limits, or a fixed reason that never repeats the caller's text.
export [[nodiscard]] auto validate_limits(std::string_view limits_json) -> std::expected<limits, std::string>;

/// Checks that a validated repository path names a non-bare git work tree and equals its own real path.
/// @param repository The `repository_` of validated limits.
/// @return Success, or a fixed reason.
export [[nodiscard]] auto verify_repository(std::filesystem::path const& repository) -> std::expected<void, std::string>;

/// Validates one call's input: closed schema, every bound, and the grant. A refusal is `agent_input_refused`.
/// @param input_json The activity's input object.
/// @param granted The validated grant limits.
/// @return The input with defaults applied, or a fixed reason.
export [[nodiscard]] auto validate_input(std::string_view input_json, limits const& granted) -> std::expected<input, std::string>;

/// Builds the exact argv for one headless call, in the order of ADR-0085 section 4. No element goes through a shell.
/// A value that can begin with '-' uses the single-element `--flag=value` form, and `--` precedes the prompt.
/// @param executable The absolute path of `claude`.
/// @param call A validated input.
/// @return The argv, `executable` first.
export [[nodiscard]] auto argv(std::string_view executable, input const& call) -> std::vector<std::string>;

/// How a call ended. The workflow, not the activity, decides what a non-completed outcome means.
export enum class outcome {
  completed,        ///< The agent answered.
  blocked,          ///< The agent asked for a tool the call did not allow.
  vendor_failed,    ///< The vendor reported an error.
  schema_unmet,     ///< No answer matching the schema.
  invalid_stdout,   ///< The vendor's stdout was not one result object.
  output_limit,     ///< Stdout was over 1 MiB.
  answer_limit,     ///< The answer was over its bound.
  nonzero_exit,     ///< The vendor exited non-zero without a more specific outcome.
  timed_out,        ///< The call's deadline passed.
  cancelled,        ///< The attempt was cancelled.
  evidence_failure, ///< The recording could not be kept.
  launch_failure,   ///< The call never started.
};

/// Why a call never started.
export enum class launch_reason {
  profile_unavailable, ///< The build has no Impulsor session library.
  claude_not_found,    ///< No absolute `claude` was found.
  claude_version,      ///< `claude --version` is below the minimum.
  worktree_failed,     ///< The worktree could not be created.
  worktree_mismatch,   ///< An existing worktree belongs to another repository.
};

/// The result field name of an outcome.
/// @param value The outcome.
/// @return A stable name such as `completed`.
export [[nodiscard]] auto name(outcome value) -> std::string_view;
/// The result field value of a launch reason.
/// @param value The reason.
/// @return A stable name such as `claude_not_found`.
export [[nodiscard]] auto name(launch_reason value) -> std::string_view;

/// Token counts copied from the vendor's `usage`.
export struct usage_counts {
  std::optional<std::uint64_t> input_tokens_{};       ///< Input tokens.
  std::optional<std::uint64_t> output_tokens_{};      ///< Output tokens.
  std::optional<std::uint64_t> cache_read_tokens_{};  ///< Input served from cache.
  std::optional<std::uint64_t> cache_write_tokens_{}; ///< Input written to cache.
};

/// The worktree a call ran in.
export struct workspace_info {
  std::string path_;        ///< The worktree directory.
  std::string base_commit_; ///< The 40-hex commit it was cut from.
};

/// The evidence cast of a call.
export struct recording_info {
  std::string path_;   ///< The cast file.
  std::string sha256_; ///< The cast's SHA-256.
};

/// The activity's result. `parse` fills the vendor part; the runner fills the rest.
export struct result {
  outcome                       outcome_{outcome::invalid_stdout}; ///< How the call ended.
  std::optional<workspace_info> workspace_{};                      ///< Absent only on an early launch_failure.
  std::optional<std::string>    answer_{};                         ///< The text answer, when completed without a schema.
  std::optional<std::string>    structured_{};                     ///< The minified object, when completed with a schema.
  std::optional<std::string>    model_{};                          ///< The model the vendor reports using.
  std::optional<std::string>    session_id_{};                     ///< The vendor's session id.
  std::optional<std::uint64_t>  num_turns_{};                      ///< Turns the vendor took.
  std::optional<std::uint64_t>  duration_ms_{};                    ///< The vendor's duration.
  std::optional<usage_counts>   usage_{};                          ///< Token counts.
  std::optional<double>         cost_usd_{};                       ///< The vendor's cost in US dollars.
  std::vector<std::string>      permission_denials_{};             ///< Tool names, at most 32.
  std::optional<int>            exit_code_{};                      ///< The vendor's exit status.
  std::optional<launch_reason>  reason_{};                         ///< Why a launch_failure never started.
  std::optional<recording_info> recording_{};                      ///< The evidence cast.
};

/// Classifies one `claude -p --output-format json` stdout. The first applicable outcome in this order wins: stdout
/// over 1 MiB, not one result object, a permission denial, a missing structured answer, a vendor failure, a non-zero
/// exit, an answer over its bound, completed. A missing structured answer counts only for a successful result: a vendor
/// failure keeps its own outcome. `stop_reason` is ignored. The raw stdout, `credential_expires_at`, and the result text
/// under a schema are never copied.
/// @param stdout_bytes The whole captured stdout.
/// @param had_schema Whether the call passed `--json-schema`.
/// @param exit_code The vendor's exit status, when it exited.
/// @return The vendor part of the result.
export [[nodiscard]] auto parse(std::string_view stdout_bytes, bool had_schema, std::optional<int> exit_code = std::nullopt)
    -> result;

/// Renders a result as its canonical minified JSON, adding `vendor` and `implementation`. A result whose encoding
/// exceeds 96 KiB (escaping can grow an answer) loses its answer and becomes `answer_limit`.
/// @param value The result.
/// @return The JSON text of at most 98,304 bytes, or a fixed reason.
export [[nodiscard]] auto to_json(result value) -> std::expected<std::string, std::string>;

} // namespace centurion::host::agent_contract
