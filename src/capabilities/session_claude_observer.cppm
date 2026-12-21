/// @file
/// @brief Reads Claude lifecycle records and classifies the owned terminal's visible input surface.
export module centurion.capabilities.session_claude_observer;

import centurion.capabilities.session_turn;
import std;

namespace centurion::capabilities::session_claude_observer {

/// Whether the visible terminal establishes a safe Claude composer or shows a known decision prompt.
export enum class screen_state {
  unverified,     ///< The visible rows do not establish the empty Claude composer.
  composer_ready, ///< An empty composer is framed by matching rules and no known decision prompt is visible.
  trust,          ///< A workspace trust prompt is visible.
  permission,     ///< An approval prompt or an interactive selection is visible.
};

/// Classifies a bounded plain-text screen from the terminal emulator using the pinned Claude screen family.
/// @param screen Only the visible terminal rows, with line feeds separating rows.
/// @return An exact empty-composer or decision classification, or unverified if evidence is incomplete.
export [[nodiscard]] auto classify_screen(std::string_view screen) noexcept -> screen_state;

/// A validated Claude lifecycle record holding only the values the turn gate uses.
export struct event {
  session_turn::kind kind_;          ///< The lifecycle event carried by the bridge.
  std::string        session_;       ///< The caller's expected Claude session ID.
  std::string        prompt_sha256_; ///< Lowercase SHA-256 of the submitted prompt, when present.

  /// Binds Submit and Stop to the caller's single local turn. The turn gate checks ordering and the prompt digest.
  /// @param local_turn A stable, nonempty ID that the caller selected for the one owned turn.
  /// @return An observation borrowing this record and the caller's turn ID. Consume it before either goes away.
  [[nodiscard]] auto observation(std::string_view local_turn) const noexcept -> session_turn::observation;
};

/// Decodes one bounded JSON object emitted by the trusted guest hook bridge.
/// The bridge hashes prompt bytes before emitting anything and drops all vendor fields outside the fixed schema.
/// @param sanitized_json A SessionStart, UserPromptSubmit, Stop, or PermissionRequest record from that bridge.
/// @param expected_session The host-selected Claude session ID, passed to the client at launch.
/// @return The event, or empty if the record is malformed, ambiguous, or belongs to another session.
export [[nodiscard]] auto decode(std::string_view sanitized_json, std::string_view expected_session) -> std::optional<event>;

} // namespace centurion::capabilities::session_claude_observer
