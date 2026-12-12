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
