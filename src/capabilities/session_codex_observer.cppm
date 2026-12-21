/// @file
/// @brief Validates the pinned Codex composer's visible input surface before a fixed prompt is sent.
export module centurion.capabilities.session_codex_observer;

import std;

namespace centurion::capabilities::session_codex_observer {

/// The visible state of an owned Codex terminal.
export enum class screen_state {
  unverified, ///< The screen does not establish an empty composer.
  composer,   ///< The pinned empty composer, with its cursor on the input row.
  blocked,    ///< A sign-in, trust or approval overlay is visible.
};

/// Classifies visible rows and the emulator cursor for the pinned client.
/// @param text Plain rendered terminal text with line feeds between rows.
/// @param column Zero-based cursor column, when the cursor is visible.
/// @param row Zero-based cursor row, when the cursor is visible.
/// @param allow_title Whether the matching turn completed and Codex may have set a title.
/// @return The visible input state. This check alone says nothing about authentication.
export [[nodiscard]] auto classify(std::string_view text, std::optional<std::size_t> column, std::optional<std::size_t> row,
                                   bool allow_title = false) -> screen_state;

/// Keeps only recognized fixed UI rows and the approved prompt in a viewer frame.
/// @param text Plain rendered terminal text.
/// @param prompt Exact host-approved prompt.
/// @return Projected rows, or empty when nothing safe can be shown.
export [[nodiscard]] auto project(std::string_view text, std::string_view prompt) -> std::optional<std::string>;

/// Requires the empty composer to stay visible after the host's authentication check.
/// A decision overlay latches a refusal for this terminal.
export class readiness {
  std::optional<std::chrono::steady_clock::time_point> _since;
  std::chrono::steady_clock::time_point                _last{};
  bool                                                 _blocked{false};

public:
  /// Observe one sample. Call serially with times from the same monotonic clock.
  /// @param screen Current rendered terminal classification.
  /// @param authenticated Whether the host confirmed the guest sign-in.
  /// @param now Time of the observation.
  /// @return Whether the current surface can accept a fixed prompt.
  [[nodiscard]] auto observe(screen_state screen, bool authenticated, std::chrono::steady_clock::time_point now) -> bool;

  /// @return Whether a sign-in, trust or approval overlay appeared during observation.
  [[nodiscard]] auto blocked() const noexcept -> bool;
};

} // namespace centurion::capabilities::session_codex_observer
