/// @file
/// @brief The contract of the agent activity: schemas, grant limits, call input, the
/// headless Claude Code argv, and the bounded answer parsed from its stdout.
///
/// Two activity versions share the one capability `agent.run`. `centurion.agent@1` keeps its
/// schemas and digests. `centurion.agent@2` adds `contract = 2` to its input, and the capability applies version 2's
/// rules to such an input. The capability accepts version 1's grant limits and normalizes them to version 2's.
///
/// Everything here is pure: no process, no filesystem except `verify_repository`, no clock. It builds on every
/// platform, with or without the Impulsor session library. The runner (`agent_run`) and the capability apply it.
export module centurion.capabilities.agent_contract;

import std;
import centurion.capabilities.session_stdout;

namespace centurion::capabilities::agent_contract {

/// The capability a bundle is granted to call `centurion.agent@1`.
export inline constexpr std::string_view capability_name = "agent.run";
/// The implementation label recorded with every version 1 call.
export inline constexpr std::string_view implementation = "agent.run/claude-headless@1";
/// The implementation label of a version 2 Claude call.
export inline constexpr std::string_view claude_implementation_v2 = "agent.run/claude-headless@2";
/// The implementation label of a version 2 Codex call.
export inline constexpr std::string_view codex_implementation = "agent.run/codex-exec@1";
/// The implementation label of a call under @p contract (1, 2 or 3) by @p vendor: version 1 is Claude's first headless
/// runner, a version 2 or 3 call is Claude's second or Codex's exec runner.
/// @param contract The activity's contract version; 1 when the input names none.
/// @param vendor `claude` or `codex`.
/// @return The label the effect row and the result's `implementation` carry.
export [[nodiscard]] constexpr auto implementation_label(std::uint64_t contract, std::string_view vendor) -> std::string_view {
  if (contract < 2) {
    return implementation;
  }
  return vendor == "codex" ? codex_implementation : claude_implementation_v2;
}
/// The capability's contract version: it serves the three activity versions. Version 3 of the activity only widens
/// the capability's schemas by a third branch, so the recorded capability version stays the one earlier rows carry.
export inline constexpr std::uint32_t capability_version = 2;
/// The lowest Claude Code version whose flags this contract uses.
export inline constexpr std::string_view minimum_claude_version = "2.1.337";
/// The Claude Code version that last passed the live check (`make live-check-claude`): how a call with
/// commands is sandboxed and which commands Claude Code allows by itself were confirmed on it.
/// The companion check warns when the installed version differs; it is bumped in a commit after a passing live check.
export inline constexpr std::string_view claude_live_checked_version = "2.1.341";
/// Every flag the Claude runner can pass, by name (`--flag` or the name before `=`). The companion check fails when
/// the installed `claude --help` lists one no more.
export inline constexpr auto claude_runner_flags = std::to_array<std::string_view>(
    {"--input-format", "--output-format", "--verbose", "--model", "--effort", "--permission-mode", "--permission-prompts",
     "--restricted", "--strict-mcp-config", "--mcp-config", "--setting-sources", "--disable-slash-commands",
     "--no-session-persistence", "--max-budget-usd", "--tools", "--allowedTools", "--settings", "--append-system-prompt",
     "--json-schema"});
/// The lowest Codex CLI version whose flags the Codex runner uses: a floor, not a pin.
export inline constexpr std::string_view minimum_codex_version = "0.180.0";
/// The Codex features on by default that every Codex call turns off by name with `--disable`, in argv order.
/// Apps and plugins, browser and computer use, image generation, hooks, sub-agents, the shared
/// background server, memory imported from other agents, and (from 0.180.0, hence the floor) remote feature gates, which load
/// gates from a remote service and log events.
export inline constexpr auto codex_disabled_features = std::array<std::string_view, 16>{"apps",
                                                                                        "plugins",
                                                                                        "remote_plugin",
                                                                                        "plugin_sharing",
                                                                                        "skill_mcp_dependency_install",
                                                                                        "browser_use",
                                                                                        "browser_use_external",
                                                                                        "browser_use_full_cdp_access",
                                                                                        "in_app_browser",
                                                                                        "computer_use",
                                                                                        "image_generation",
                                                                                        "hooks",
                                                                                        "multi_agent",
                                                                                        "daemon_auto_start",
                                                                                        "external_agent_memory_import",
                                                                                        "statsig_gates"};

// Bounds of the contract, also stated in the schemas.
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
/// Bytes of a vendor event stream, at most: every Codex call reads one.
export inline constexpr std::size_t max_stream_bytes = 8U * 1'048'576U;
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
/// Command prefixes in a Claude commands grant, at most.
export inline constexpr std::size_t max_command_prefixes = 32;
/// Tokens of one command prefix, at most.
export inline constexpr std::size_t max_prefix_tokens = 8;
/// Characters of one prefix token, at most.
export inline constexpr std::size_t max_prefix_token_chars = 128;
/// The shortest per-command timeout a grant may name, in milliseconds.
export inline constexpr std::uint64_t min_command_ms = 1'000;
/// The longest per-command timeout a grant may name, in milliseconds.
export inline constexpr std::uint64_t max_command_ms = 1'500'000;
/// The greatest per-run Codex token ceiling a grant may name.
export inline constexpr std::uint64_t max_run_tokens = 1'000'000'000;
/// Encoded bytes of a result's commands list, at most.
export inline constexpr std::size_t max_commands_bytes = 24'576;
/// Commands recorded in a version 2 result, at most.
export inline constexpr std::size_t max_commands = 64;
/// The most `read_dirs` a version 3 grant may name.
export inline constexpr std::size_t max_read_dirs = 8;

/// The greatest `isolated_worktrees` a version 3 grant may name.
export inline constexpr std::uint64_t max_isolated_worktrees = 64;

/// The most tool uses other than Bash a version 2 Claude result lists.
export inline constexpr std::size_t max_tools = 128;
/// Bytes of one recorded command's text, at most.
export inline constexpr std::size_t max_command_bytes = 512;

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

/// The canonical input schema of `centurion.agent@2`, as the caller writes it: it has no `contract` key, which the
/// activity's code adds. Its SHA-256 is the version 2 activity's input digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto input_schema_v2_json() -> std::string_view;
/// The canonical result schema of `centurion.agent@2`. Its SHA-256 is the version 2 activity's result digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto result_schema_v2_json() -> std::string_view;
/// The canonical schema of version 2's `agent.run` grant limits, keyed by vendor.
/// @return The schema's canonical text.
export [[nodiscard]] auto limits_schema_v2_json() -> std::string_view;
/// The lowercase SHA-256 of `input_schema_v2_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto input_schema_v2_sha256() -> std::string;
/// The lowercase SHA-256 of `result_schema_v2_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto result_schema_v2_sha256() -> std::string;
/// The lowercase SHA-256 of `limits_schema_v2_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto limits_schema_v2_sha256() -> std::string;

/// The canonical input schema of `centurion.agent@3`: version 2's plus `isolation`, without the `contract` key the
/// activity's code adds. Its SHA-256 is the version 3 activity's input digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto input_schema_v3_json() -> std::string_view;
/// The canonical result schema of `centurion.agent@3`: version 2's, whose workspace may add `isolated`, `kept`,
/// `head_commit` and `ref`.
/// @return The schema's canonical text.
export [[nodiscard]] auto result_schema_v3_json() -> std::string_view;
/// The canonical schema of version 3's grant limits: version 2's plus `isolated_worktrees` and `read_dirs`.
/// @return The schema's canonical text.
export [[nodiscard]] auto limits_schema_v3_json() -> std::string_view;
/// The lowercase SHA-256 of `input_schema_v3_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto input_schema_v3_sha256() -> std::string;
/// The lowercase SHA-256 of `result_schema_v3_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto result_schema_v3_sha256() -> std::string;
/// The lowercase SHA-256 of `limits_schema_v3_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto limits_schema_v3_sha256() -> std::string;

/// The capability's input schema: a version 1 input, or a version 2 or 3 input with its `contract`.
/// @return The schema's canonical text.
export [[nodiscard]] auto capability_input_schema_json() -> std::string;
/// The capability's result schema: a version 1, 2 or 3 result.
/// @return The schema's canonical text.
export [[nodiscard]] auto capability_result_schema_json() -> std::string;
/// The capability's limits schema: version 1's, 2's or 3's limits.
/// @return The schema's canonical text.
export [[nodiscard]] auto capability_limits_schema_json() -> std::string;

/// Lists keyed by vendor, in the grant's vendor order.
export using vendor_lists = std::vector<std::pair<std::string, std::vector<std::string>>>;

/// The list of @p vendor in @p lists.
/// @param lists Lists keyed by vendor.
/// @param vendor A vendor name.
/// @return The vendor's list, or an empty list when the vendor has none.
export [[nodiscard]] auto for_vendor(vendor_lists const& lists, std::string_view vendor) -> std::vector<std::string> const&;

/// The commands a grant allows Claude.
export struct claude_commands {
  std::vector<std::vector<std::string>> prefixes_;       ///< 1 to 32 argv prefixes of 1 to 8 tokens.
  std::optional<std::uint64_t>          max_command_ms_; ///< The per-command timeout, 1,000 to 1,500,000.
};

/// The closed grant limits of `agent.run`, after validation, in version 2's shape. Version 1's limits are normalized to
/// it: `vendors` ["claude"], models and efforts keyed `claude`, no commands and no token ceiling.
export struct limits {
  std::string                    repository_;         ///< Absolute, normalized path of the repository the worktree is cut from.
  std::vector<std::string>       vendors_;            ///< Allowed vendors: "claude", "codex" or both.
  vendor_lists                   models_;             ///< Allowed models per vendor, 1 to 16 entries each.
  vendor_lists                   efforts_;            ///< Allowed effort levels per vendor.
  std::vector<std::string>       tools_;              ///< Allowed tools, a subset of Read, Grep, Glob, Edit, Write.
  std::optional<double>          max_budget_usd_{};   ///< Greatest per-call budget, above 0 and at most 20; only with claude.
  std::uint64_t                  max_deadline_ms_{0}; ///< Greatest per-call deadline, 1,000 to 1,500,000.
  std::optional<claude_commands> claude_commands_{};  ///< Claude's commands, when granted.
  bool                           codex_commands_{false};  ///< Codex's `any_in_sandbox`, when granted.
  std::optional<std::uint64_t>   codex_max_run_tokens_{}; ///< The per-run Codex token ceiling, when granted.
  std::uint32_t                  isolated_worktrees_{0};  ///< Version 3: isolated worktrees one root run may make, 0 to 64.
  /// Version 3: 1 to 8 absolute, normalized directories apart from the repository that Claude calls may read and
  /// never write; empty when the grant names none.
  std::vector<std::string> read_dirs_{};
  std::uint32_t            shape_{1}; ///< The version whose shape the grant was written in.
};

/// One call's input, after validation against its grant.
export struct input {
  std::uint32_t              contract_{1};       ///< 1, 2 or 3: the `centurion.agent@N` the call came through.
  std::string                vendor_;            ///< "claude", or "codex" in version 2.
  std::string                prompt_;            ///< The whole prompt: UTF-8, no NUL.
  std::string                model_;             ///< A granted model name.
  std::string                effort_;            ///< A granted effort level.
  std::vector<std::string>   tools_;             ///< Granted tools, in call order, unique.
  std::optional<std::string> schema_;            ///< The answer schema, minified.
  std::optional<std::string> system_;            ///< Text appended to the system prompt.
  double                     max_budget_usd_{0}; ///< Per-call budget in US dollars; 0 for Codex, which has none.
  std::uint64_t              deadline_ms_{0};    ///< Per-call deadline.
  bool                       commands_{false};   ///< Whether the call may run commands (version 2).
  bool                       isolation_{false};  ///< Version 3: the call runs in a worktree of its own.
  /// A Claude call with commands: the grant's argv prefixes, each becoming one `Bash(<prefix>:*)` rule.
  std::vector<std::vector<std::string>> command_prefixes_{};
  /// A Claude call with commands: the per-command timeout, the grant's `max_command_ms` or else the call's deadline.
  std::uint64_t command_ms_{0};
  /// A call under a grant with `read_dirs`: the directories it may read and never write.
  std::vector<std::string> read_dirs_{};
};

/// Names what an agent call's admission refused, from the refusal's reason: `vendor`, `model`, `effort`, `tools`, `budget`,
/// `deadline`, `commands`, `run_tokens`, `isolated_worktrees` or `read_dirs`, and `other` for a reason about the input's
/// shape (its fields, prompt, schema or system text). A name, never the reason's text, is what telemetry keeps.
/// @param reason A refusal's reason, as `validate_input` or the runner gives it.
/// @return The name.
export [[nodiscard]] auto refusal_of(std::string_view reason) -> std::string_view;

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

/// Checks a Codex answer schema against the strict subset OpenAI accepts: the root is an object schema; every
/// object schema lists all its properties in `required` and sets `additionalProperties` to false; the keywords are
/// `type`, `properties`, `required`, `additionalProperties`, `items`, `enum`, `const`, `anyOf`, `description`, `$defs`
/// and `$ref`.
/// @param schema_json The minified schema.
/// @return Nothing when the schema is within the subset, else the JSON pointer (RFC 6901) of the first violation.
export [[nodiscard]] auto strict_schema_violation(std::string_view schema_json) -> std::optional<std::string>;

/// Validates one call's input: closed schema, every bound, and the grant. A refusal is `agent_input_refused`.
/// An input without `contract` follows version 1's rules exactly; one with `contract` 2 follows version 2's, and one with
/// `contract` 3 version 2's plus `isolation`, which needs a version 3 grant with `isolated_worktrees` above 0.
/// A Codex schema outside the strict subset is refused with the reason
/// `schema_not_strict:<JSON pointer>`.
/// @param input_json The activity's input object.
/// @param granted The validated grant limits.
/// @return The input with defaults applied, or a fixed reason.
export [[nodiscard]] auto validate_input(std::string_view input_json, limits const& granted) -> std::expected<input, std::string>;

/// The paths a Claude call with commands may and may not write besides the worktree.
export struct claude_sandbox_paths {
  std::filesystem::path              write_{};      ///< The call's directory, where its TMPDIR and caches point.
  std::vector<std::filesystem::path> deny_write_{}; ///< Each directory under Claude Code's temporary tree at the start.
  std::vector<std::filesystem::path>
      deny_read_{}; ///< What the call's commands may not read: the state stores' root and the other runs' worktrees.
};

/// The `--settings` a Claude call with commands passes: the sandbox on, no
/// unsandboxed escape, no automatic approval of sandboxed commands outside the rules, no allowed network domain, no
/// Unix socket and no local binding, and the filesystem's `allowWrite` (the call's directory, when given), `denyWrite`
/// and, when there are any, `denyRead` (each in the order given). Key paths as Claude Code 2.1.341 names them; `denyRead`
/// has not been seen against a live Claude Code.
/// @param paths The call's directory and the directories to deny.
/// @return The settings JSON, compact.
export [[nodiscard]] auto claude_sandbox_settings(claude_sandbox_paths const& paths) -> std::string;

/// The runner flags (`claude_runner_flags`) that @p help, the output of `claude --help`, does not list, in that order.
/// @param help The help text.
/// @return The missing flags; empty when every flag is listed.
export [[nodiscard]] auto missing_claude_flags(std::string_view help) -> std::vector<std::string_view>;

/// Whether @p version, the output of `claude --version` (`2.1.341 (Claude Code)`), is the version that last passed
/// the live check, `claude_live_checked_version`.
/// @param version The version text.
/// @return True for exactly that version.
export [[nodiscard]] auto claude_version_live_checked(std::string_view version) -> bool;

/// Builds the exact argv for one headless call, in a fixed order. No element goes through a shell.
/// A value that can begin with '-' uses the single-element `--flag=value` form, and `--` precedes the prompt. A version 2
/// call with commands reads `--output-format stream-json --verbose`, adds `Bash` to `--tools` and
/// one `Bash(<prefix joined by spaces>:*)` rule per granted prefix to `--allowedTools`, passes
/// `--settings` with `claude_sandbox_settings(paths)`, and appends the commands note to the
/// system prompt, after the author's `system` and a blank line; every other call's argv is version 1's.
/// `--allowedTools` names `Read(./**)` for Read, Grep or Glob and `Edit(./**)` for Edit or Write, each once.
/// @param executable The absolute path of `claude`.
/// @param call A validated input.
/// @param paths The sandbox's write paths, for a call with commands.
/// @return The argv, `executable` first.
export [[nodiscard]] auto argv(std::string_view executable, input const& call, claude_sandbox_paths const& paths = {})
    -> std::vector<std::string>;

/// What a Codex call may do with its worktree: `read-only` when its tools are a subset of
/// Read, Grep and Glob and it does not ask for commands, else `workspace-write`. The worktree is `read` in the
/// first case and `write` in the second, in the call's permission profile.
/// @param call A validated Codex input.
/// @return `read-only` or `workspace-write`.
export [[nodiscard]] auto codex_sandbox(input const& call) -> std::string_view;

/// The name of the permission profile every Codex call runs under.
export inline constexpr std::string_view codex_profile_name = "centurion";

/// The `PATH` an agent's vendor program and its commands are started with, which a bare command word is looked up on.
export inline constexpr std::string_view command_path = "/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin";

/// The standard tool folders every Codex call's permission profile reads, so a call can run git, a compiler and make:
/// the system, Homebrew's and the local prefixes and the Command Line Tools. A fixed list of the host, shown with the
/// grant before a translated run and recorded in each Codex call's result.
export inline constexpr auto codex_tool_directories =
    std::to_array<std::string_view>({"/usr", "/opt/homebrew", "/usr/local", "/Library/Developer/CommandLineTools"});

/// The paths besides the worktree and the grant's read-only directories that a Codex call's permission profile names.
/// An empty path is left out.
export struct codex_paths {
  std::filesystem::path tmpdir_{};      ///< The call's own TMPDIR, `write`.
  std::filesystem::path git_dir_{};     ///< The repository's git common directory, `read` for every call.
  std::filesystem::path install_dir_{}; ///< The directory of the Codex executable, `read`.
  /// The directory of the leases of pool slots, `read`, for a call that holds slots: a command of the call reads the
  /// lease to use them.
  std::filesystem::path pool_leases_{};
};

/// A TOML basic string holding @p text: quoted, with `"`, `\` and control characters escaped. Codex parses a `-c`
/// value as TOML, so this is how text reaches a configuration key as text.
/// @param text UTF-8 text.
/// @return The quoted string.
export [[nodiscard]] auto toml_string(std::string_view text) -> std::string;

/// The file system of a Codex call's permission profile, as a TOML inline table: `:minimal` `read`; the worktree
/// `write` (`read` when @p writes is false); each of @p read_dirs `read`; the paths of @p paths as their members say;
/// the `codex_tool_directories` `read`; `/opt/homebrew/var`, where Homebrew keeps database data, `none`; `/tmp`, `/private/tmp`,
/// `/var/tmp` and
/// `/private/var/tmp` `none`, because `:minimal` leaves them open. A path named twice
/// keeps its widest access. Paths are quoted with `toml_string`. Everything else on the disk but `:minimal`'s system paths is
/// denied, and the network is off.
/// @param writes Whether the worktree is writable.
/// @param worktree The call's worktree.
/// @param read_dirs The grant's read-only directories.
/// @param paths The other paths.
/// @return The inline table, such as `{":minimal"="read", "/w"="write"}`.
export [[nodiscard]] auto codex_filesystem_profile(bool writes, std::filesystem::path const& worktree,
                                                   std::vector<std::string> const& read_dirs, codex_paths const& paths)
    -> std::string;

/// The `-c` pairs that define the call's permission profile and make it the default: `-c
/// permissions.centurion.filesystem={...}` and `-c default_permissions="centurion"`.
/// @param writes Whether the worktree is writable.
/// @param worktree The call's worktree.
/// @param read_dirs The grant's read-only directories.
/// @param paths The other paths.
/// @return Four arguments.
export [[nodiscard]] auto codex_profile_config(bool writes, std::filesystem::path const& worktree,
                                               std::vector<std::string> const& read_dirs, codex_paths const& paths)
    -> std::vector<std::string>;

/// Builds the exact argv for one `codex exec` call, in a fixed order. No element goes through a shell,
/// and `--` precedes the prompt. There is no `--sandbox`: the call's permission profile (`codex_profile_config`) bounds
/// what it reads and writes. `system` becomes `developer_instructions`; a call with a read-only worktree appends
/// the read-only note to it, after a blank line. The skill catalog is off
/// (`skills.include_instructions` and `skills.bundled.enabled` false).
/// @param executable The absolute path of `codex`.
/// @param call A validated Codex input.
/// @param worktree The absolute worktree, passed as `--cd`.
/// @param schema_file The file holding the minified schema, outside the worktree; empty when the call has no schema.
/// @param paths The profile's other paths.
/// @return The argv, `executable` first.
export [[nodiscard]] auto codex_argv(std::string_view executable, input const& call, std::filesystem::path const& worktree,
                                     std::filesystem::path const& schema_file, codex_paths const& paths = {})
    -> std::vector<std::string>;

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
  codex_not_found,     ///< No absolute `codex` was found (version 2).
  codex_version,       ///< `codex --version` is below the minimum (version 2).
  codex_unbounded,     ///< The installed Codex does not hold the call's permission profile (version 2).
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

/// How the host billed a call: what Codex's cost estimate decided. It is not part of an agent call's receipt.
export struct billing_note {
  std::string           billing_;  ///< `codex_list_price_estimate`, `codex_unpriced` or `subscription`.
  std::optional<double> cost_usd_; ///< The estimated cost; none for an unpriced model or a call that reported no usage.
};

/// The worktree a call ran in.
export struct workspace_info {
  std::string path_;            ///< The worktree directory.
  std::string base_commit_;     ///< The 40-hex commit it was cut from; an isolated call's, the base state in the store.
  bool        isolated_{false}; ///< Version 3: a worktree of the call's own.
  bool        kept_{false};     ///< Version 3: it changed, so it was kept and its state committed.
  std::string head_commit_{};   ///< Version 3, when kept: the commit of its state.
  std::string ref_{};           ///< Version 3, when kept: `refs/centurion/calls/<activity_id>`, a ref of the store.
  std::string store_{};         ///< Version 3, when kept: the root run's own store, a bare repository that holds the commit.
  /// The state the root's shared worktree was in right after a call that completed in it, a commit of `state_store_`. Empty for
  /// an isolated call and for one whose state could not be recorded. The host records it; it is never part of the encoded result.
  std::string state_commit_{};
  std::string state_store_{}; ///< The root run's store that holds `state_commit_`.
  /// The place of `state_commit_` among the root's states, given under the root's lock as it was recorded: the later state has
  /// the higher number, and no two are equal.
  std::uint64_t state_sequence_{};
};

/// The bytes a denial's target keeps, cut on a character boundary.
export inline constexpr std::size_t max_target_bytes = 512;

/// What a running turn's tool use was aimed at, for its progress row: a command's program; for a
/// vendor tool, what `tool_records` would name; for Centurion's `read_file`, its path. At most
/// `max_target_bytes`, cut on a character boundary; never a file's content or a command's arguments.
/// @param tool The tool's name.
/// @param fields Its target fields.
/// @param program A command's first word, when the use is a command.
/// @return The target, or nothing when the use names none that is valid UTF-8 without NUL.
export [[nodiscard]] auto live_target(std::string_view tool, session_stdout::claude_tool_fields const& fields,
                                      std::optional<std::string> const& program) -> std::optional<std::string>;

/// One tool use the call's permissions refused: the tool, and what it was aimed at when the tool names one: a file
/// tool's path, or Grep's and Glob's pattern and path. Never a file's content or any other input.
export struct permission_denial {
  std::string                tool_;     ///< The tool's name, or `unknown`.
  std::optional<std::string> target_{}; ///< Its path or pattern, at most 512 bytes.
  /// @return Whether the tool and the target are equal.
  auto operator==(permission_denial const&) const -> bool = default;
};

/// One command an agent ran, as its vendor reported it.
export struct command_record {
  std::string        command_;     ///< The command text, at most 512 bytes.
  std::optional<int> exit_code_{}; ///< Its exit code, or none.
  std::string        status_;      ///< `ran`, `denied` or `failed`.
};

/// The evidence stream of a call that read the vendor's event stream.
export struct stream_info {
  std::string path_;   ///< The `.jsonl` file.
  std::string sha256_; ///< Its SHA-256.
};

/// The evidence cast of a call.
export struct recording_info {
  std::string path_;   ///< The cast file.
  std::string sha256_; ///< The cast's SHA-256.
};

/// One tool use other than Bash of a version 2 Claude call: its tool, its target and how it ended.
export struct tool_record {
  std::string                tool_;     ///< The tool's name.
  std::optional<std::string> target_{}; ///< Its target, as a refusal's, cut at 512 bytes.
  std::string                status_;   ///< `ran`, `failed` or `denied`.
};

/// One process of a call that the host ended, as its telemetry names it: ids, words and a time, never a command or a path.
export struct ended_process {
  int          pid_{};      ///< The process id.
  std::string  found_by_;   ///< How it was named: `group`, `session`, `responsible` or `descendant`.
  std::int64_t start_ms_{}; ///< When it began, in milliseconds since the epoch.
  std::string  end_;        ///< How it ended: `signalled`, `gone_before_signal` or `left`.
};

/// A process the host saw during a call and found gone when it looked for the call's processes.
export struct gone_process {
  int          pid_{};      ///< The process id it had.
  std::string  seen_by_;    ///< How the host saw it: `tracked` or `polled`.
  std::int64_t start_ms_{}; ///< When it began, in milliseconds since the epoch.
};

/// What ending a call's processes found, for the host's telemetry. It is not part of the encoded result.
export struct ended_processes {
  std::size_t      found_{};                ///< The processes of the call's group or session that were found.
  std::vector<int> left_{};                 ///< Those still there after they were signalled.
  bool             leftover_marked_{false}; ///< The root's `.leftover` file was written.
  bool             unread_marked_{false};   ///< The worktree's `.unread` marker was written.
  /// How each found process was named, in the order they were found: `group`, `session`, `responsible` or `descendant`.
  std::vector<std::string> found_by_{};
  std::string              mark_{"none"}; ///< How the call's processes were named: `responsibility`, `descendant` or `none`.
  std::string anchor_{"not_used"};        ///< What became of the call's anchor: `kept`, `lost`, `unread`, `failed` or `not_used`.
  std::string fallback_{};                ///< Why the call has no anchor when it could have had one; empty when it has.
  std::vector<ended_process> processes_{};      ///< Each found process, in the order they were found.
  std::vector<gone_process>  gone_{};           ///< The observed processes that were gone at the sweep.
  std::string                observed_{"none"}; ///< How the processes were watched: `tracked`, `polled` or `none`.
  std::int64_t               poll_ms_{};        ///< How long the host spent listing the anchor's processes.
};

/// The activity's result. `parse` fills the vendor part; the runner fills the rest.
export struct result {
  outcome                        outcome_{outcome::invalid_stdout}; ///< How the call ended.
  std::optional<workspace_info>  workspace_{};                      ///< Absent only on an early launch_failure.
  std::optional<std::string>     answer_{};                         ///< The text answer, when completed without a schema.
  std::optional<std::string>     structured_{};                     ///< The minified object, when completed with a schema.
  std::optional<std::string>     model_{};                          ///< The model the vendor reports using.
  std::optional<std::string>     session_id_{};                     ///< The vendor's session id.
  std::optional<std::uint64_t>   num_turns_{};                      ///< Turns the vendor took.
  std::optional<std::uint64_t>   duration_ms_{};                    ///< The vendor's duration.
  std::optional<usage_counts>    usage_{};                          ///< Token counts.
  std::optional<double>          cost_usd_{};                       ///< The vendor's cost in US dollars.
  std::vector<permission_denial> permission_denials_{};             ///< Refused tool uses, at most 32.
  std::optional<int>             exit_code_{};                      ///< The vendor's exit status.
  std::optional<launch_reason>   reason_{};                         ///< Why a launch_failure never started.
  std::optional<recording_info>  recording_{};                      ///< The evidence cast.
  std::uint32_t                  contract_{1};                      ///< The contract version the call used.
  std::string                    vendor_{"claude"};                 ///< The vendor; only "claude" in version 1.
  std::vector<command_record>    commands_{};                       ///< Version 2: the commands, at most 64.
  bool                           commands_truncated_{false};        ///< Version 2: more commands were reported.
  std::optional<stream_info>     stream_{};                         ///< Version 2: the evidence stream.
  /// Version 2 Claude, when its stream was read: each tool use other than Bash, at most 128.
  std::optional<std::vector<tool_record>> tools_{};
  bool                                    tools_truncated_{false}; ///< More tool uses were reported than were kept.
  /// Version 2 Codex with commands: Codex cannot limit commands to prefixes, so the call's permission profile is all
  /// that bounds them.
  bool commands_sandbox_only_{false};
  /// Version 2 Codex: the tool folders the call's profile could read (`codex_tool_directories`), empty for Claude.
  std::vector<std::string> tool_directories_{};
  /// What ending the call's processes found, when the runner looked. Not encoded: it is for telemetry.
  std::optional<ended_processes> processes_{};
  /// How the host billed a Codex call that reached its vendor. Not encoded in an agent call's receipt: it is for the
  /// `model_calls` row, the turn's `model_calls` entry and telemetry.
  std::optional<billing_note> billed_{};
  /// How many directories a Claude call's commands were denied to read, apart from the paths themselves. Not encoded: it is
  /// for telemetry.
  std::size_t denied_reads_{};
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

/// Classifies one `claude -p --output-format stream-json --verbose` stdout of a version 2 Claude call.
/// Stdout over 8 MiB is `output_limit`; a stream that breaks the grammar of `session_stdout::read_claude_stream` is
/// `invalid_stdout`; its one `result` line is then read as `parse` reads version 1's, except that a denied `Bash` call is
/// recorded in `commands` as `denied` and neither listed in `permission_denials` nor makes the outcome `blocked`:
/// a denial of any other tool still does. The result is a version 2 Claude result with the stream's
/// commands, at most 64, and its other tool uses, at most 128, each with its target and status.
/// Without @p commands a denied `Bash` call is a denial like any other.
/// @param stdout_bytes The whole captured stdout.
/// @param had_schema Whether the call passed `--json-schema`.
/// @param exit_code The vendor's exit status, when it exited.
/// @param commands Whether the call had commands.
/// @return The vendor part of the result.
export [[nodiscard]] auto parse_claude_stream(std::string_view stdout_bytes, bool had_schema,
                                              std::optional<int> exit_code = std::nullopt, bool commands = true) -> result;

/// Classifies one `codex exec --json` stdout. The first applicable outcome in this order wins:
/// stdout over 8 MiB, a stream that breaks the Codex grammar, a completed turn whose last agent message is not one JSON
/// object when a schema was given, `turn.failed` or a fatal `error`, a non-zero exit, an answer over its bound,
/// completed. A completed turn with no agent message is `invalid_stdout` without a schema. `session_id` is the thread
/// id; `usage` carries Codex's input (cached input included), output and cached input counts, and never a cost. Each
/// completed `command_execution` item becomes a command: `ran` with its exit code, `denied` when Codex declined it,
/// `failed` when it ended with no exit code. The result is a version 2 Codex result.
/// @param stdout_bytes The whole captured stdout.
/// @param had_schema Whether the call passed `--output-schema`.
/// @param exit_code Codex's exit status, when it exited.
/// @return The vendor part of the result.
export [[nodiscard]] auto parse_codex(std::string_view stdout_bytes, bool had_schema, std::optional<int> exit_code = std::nullopt)
    -> result;

/// Renders a result as its canonical minified JSON, adding `vendor` and `implementation`. A version 1 result is
/// encoded exactly as before version 2 existed; a version 2 result names its vendor's implementation and adds
/// `commands`, `commands_truncated`, `stream` and `stream_sha256` when it has them. Commands are cut to 64, each text to
/// 512 bytes on a character boundary, and the list to 24,576 encoded bytes; a cut sets `commands_truncated`. A result whose
/// encoding exceeds 96 KiB (escaping can grow an answer) loses its answer and becomes `answer_limit`.
/// @param value The result.
/// @return The JSON text of at most 98,304 bytes, or a fixed reason.
export [[nodiscard]] auto to_json(result value) -> std::expected<std::string, std::string>;

} // namespace centurion::capabilities::agent_contract
