/// @file
/// @brief Classifies vendor headless stdout without returning its contents.
export module centurion.host.session_stdout;

import std;
import centurion.engine.json;

namespace centurion::host::session_stdout {

/// What the vendor's structured stdout establishes about a single invocation.
export enum class outcome {
  completed, ///< The vendor reported successful completion in a valid output.
  failed,    ///< The vendor reported failure.
  blocked,   ///< The vendor's structured output reports a permission denial.
  invalid,   ///< The vendor or its output was unsupported, malformed or incomplete.
};

/// Numeric measurements copied from the final, validated vendor result.
export struct measurements {
  std::optional<std::uint64_t> input_tokens_{};       ///< Vendor input tokens, including cache hits for Codex.
  std::optional<std::uint64_t> output_tokens_{};      ///< Generated tokens.
  std::optional<std::uint64_t> cache_read_tokens_{};  ///< Input tokens served from cache.
  std::optional<std::uint64_t> cache_write_tokens_{}; ///< Claude input tokens written to cache.
  std::optional<double>        cost_usd_{};           ///< Total cost reported by the vendor in US dollars.
};

/// One command a Codex turn reported (a completed `command_execution` item).
export struct codex_command {
  std::string        command_;     ///< The command text as Codex reported it, unbounded here.
  std::optional<int> exit_code_{}; ///< Its exit code, when Codex reported one.
  std::string        status_;      ///< Codex's item status, such as `completed`, `failed` or `declined`.
};

/// What one Codex `exec --json` turn reported, read over the grammar `classify` enforces for Codex.
export struct codex_turn {
  outcome                    outcome_{outcome::invalid}; ///< completed, failed (turn.failed or a fatal error) or invalid.
  measurements               usage_{};                   ///< The usage of a completed turn.
  std::string                thread_{};                  ///< The thread id when it is a lowercase UUID, else empty.
  std::optional<std::string> message_{};                 ///< The text of the last `agent_message` item, when there was one.
  std::vector<codex_command> commands_{};                ///< Completed `command_execution` items, in order.
};

/// Reads one Codex JSONL turn: one `thread.started`, one `turn.started`, `item.*` events, then exactly one
/// `turn.completed` (with usage) or `turn.failed`; a fatal `error` event may come before the end, and nonfatal `error`
/// items may precede the turn. Unlike `classify` it keeps the last agent message and the commands, for the agent
/// activity's Codex runner (ADR-0106 section 5), and it takes the caller's byte bound.
/// @param bytes The entire captured stdout.
/// @param bound Stdout over this many bytes is invalid.
/// @return What the turn reported. Its outcome is `invalid` for a broken grammar.
export [[nodiscard]] auto read_codex(std::string_view bytes, std::size_t bound) -> codex_turn;

/// One Bash command a Claude `stream-json` stream reported (ADR-0107 section 6).
export struct claude_command {
  std::string        command_;     ///< The `command` of the Bash tool call as Claude reported it, unbounded here.
  std::optional<int> exit_code_{}; ///< 0 for a result without error, N for an error result that begins `Exit code N`.
  std::string        status_;      ///< `ran` with an exit code, `denied` (in the result's denials) or `failed`.
};

/// The input fields a tool use's target is made from (ADR-0119, ADR-0120 section 2): no other field of its input is kept.
export struct claude_tool_fields {
  std::optional<std::string> file_path_{};     ///< `file_path`, of Read, Write, Edit and MultiEdit.
  std::optional<std::string> notebook_path_{}; ///< `notebook_path`, of NotebookEdit.
  std::optional<std::string> pattern_{};       ///< `pattern`, of Grep and Glob.
  std::optional<std::string> path_{};          ///< `path`, the directory Grep or Glob searched.
};

/// Reads the target fields of one tool input object.
/// @param input The `input` or `tool_input` object of a tool use; anything else gives no fields.
/// @return The fields that are strings.
export [[nodiscard]] auto tool_fields_of(engine::json::value input) -> claude_tool_fields;

/// One tool use other than Bash that a Claude `stream-json` stream reported (ADR-0120 section 2).
export struct claude_tool {
  std::string        tool_;   ///< The tool's name.
  claude_tool_fields fields_; ///< The fields its target is made from.
  std::string        status_; ///< `ran` (answered without error), `failed` (an error, or no answer) or `denied`.
};

/// What one Claude `stream-json` stream reported, read over its grammar.
export struct claude_stream {
  bool                        valid_{false}; ///< Whether the stream kept the grammar.
  std::string                 result_{};     ///< The text of its one `result` line, for the version 1 result reader.
  std::vector<claude_command> commands_{};   ///< Every Bash tool call, in order, then denied ones it never showed.
  std::vector<claude_tool>    tools_{};      ///< Every other tool use, in order, then denied ones it never showed.
};

/// Reads one `claude -p --output-format stream-json --verbose` stream (ADR-0107 section 6): every line is one JSON
/// object with unique top-level keys and a string `type`; the first is the `system` line of subtype `init`; then come
/// `assistant` and `user` messages and any other non-result event; the last is the one `result` line. A stream with no
/// `result` line, two, or one that is not last is broken. Each `tool_use` block named `Bash` in an assistant message is
/// one command; the `tool_result` block of a user message that answers it gives its exit code: 0 without `is_error`, N
/// when an error's text begins `Exit code N`, else the command `failed`. A command whose tool-use id the result lists in
/// `permission_denials` is `denied`, and a denied Bash call the stream never showed is added from its `tool_input`.
/// Every other `tool_use` block is one tool use, read the same way: `ran` when answered without error, `failed` when
/// answered with one or never answered, `denied` when the result lists it; only its target fields are kept.
/// @param bytes The entire captured stdout.
/// @param bound Stdout over this many bytes is broken.
/// @return What the stream reported; `valid_` is false for a broken grammar.
export [[nodiscard]] auto read_claude_stream(std::string_view bytes, std::size_t bound) -> claude_stream;

/// Classifies one bounded Codex JSONL turn or one Claude JSON result.
/// @param vendor The host-selected profile vendor, `codex` or `claude`.
/// @param bytes The entire captured stdout after the transport has reached EOF.
/// @param usage Optional output for measurements when completion is established.
/// @param codex_thread Optional output for the bounded Codex thread identity from a completed invocation.
/// @return A fixed outcome. The caller must independently verify exit status and the requested effect.
export [[nodiscard]] auto classify(std::string_view vendor, std::string_view bytes, measurements* usage = nullptr,
                                   std::string* codex_thread = nullptr) -> outcome;

/// Parses one JSON object and rejects a repeated top-level key, which the JSON reader would otherwise resolve to the
/// last occurrence. Shared by every host reader of vendor stdout and of untrusted object inputs.
/// @param text The complete JSON text.
/// @return The document whose root is an object with each top-level key once, or no value.
export [[nodiscard]] auto strict_object(std::string_view text) -> std::optional<engine::json::document>;

} // namespace centurion::host::session_stdout
