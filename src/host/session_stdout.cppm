/// @file
/// @brief Classifies vendor headless stdout without returning its contents.
export module centurion.host.session_stdout;

import std;

namespace centurion::host::session_stdout {

/// What the vendor's structured stdout establishes about a single invocation.
export enum class outcome {
  completed, ///< The vendor reported successful completion in a valid output.
  failed,    ///< The vendor reported failure.
  blocked,   ///< The vendor's structured output reports a permission denial.
  invalid,   ///< The vendor or its output was unsupported, malformed or incomplete.
};

/// Classifies one bounded Codex JSONL turn or one Claude JSON result.
/// @param vendor The host-selected profile vendor, `codex` or `claude`.
/// @param bytes The entire captured stdout after the transport has reached EOF.
/// @return A fixed outcome. The caller must independently verify exit status and the requested effect.
export [[nodiscard]] auto classify(std::string_view vendor, std::string_view bytes) -> outcome;

} // namespace centurion::host::session_stdout
