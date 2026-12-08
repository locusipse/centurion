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
