/// @file
/// @brief A one-turn submission gate over observations supplied by a trusted native adapter.
export module centurion.capabilities.session_turn;

import std;

namespace centurion::capabilities::session_turn {

/// An observation already classified by the adapter for the owned terminal session.
export enum class kind : std::uint8_t {
  session_start,    ///< The observer bound an authenticated SessionStart to the terminal.
  composer_ready,   ///< The adapter positively identified an unblocked input composer.
  prompt_submitted, ///< UserPromptSubmit for the identified turn and exact prompt digest.
  stop,             ///< Stop for the identified turn.
  trust,            ///< The terminal is asking for folder or workspace trust.
  permission,       ///< The terminal is asking for permission or approval.
  interrupt,        ///< The enclosing native call was interrupted.
};

/// The identity of an observation. Overlay and interruption events need no session or turn identity.
export struct observation {
  kind             kind_;            ///< The adapter's verified observation type.
  std::string_view session_{};       ///< Stable session identity for ordinary observations.
  std::string_view turn_{};          ///< Stable turn identity for prompt submission and Stop.
  std::string_view prompt_sha256_{}; ///< Hash of the exact accepted prompt on prompt submission.
};

/// The state of the gate. Outcomes from completed onward are terminal.
export enum class state : std::uint8_t {
  waiting_for_session,  ///< No matching SessionStart has yet been observed.
  waiting_for_composer, ///< The bound session still needs a positive readiness observation.
  ready,                ///< The single prompt may be sent now.
  waiting_for_submit,   ///< A send was attempted and UserPromptSubmit must corroborate it.
  waiting_for_stop,     ///< UserPromptSubmit matched and the gate is waiting for the turn to stop.
  waiting_for_return,   ///< Stop matched and the composer must become ready again.
  completed,            ///< One corroborated turn stopped and the composer returned.
  trust_blocked,        ///< A trust prompt was detected.
  permission_blocked,   ///< A permission or approval prompt was detected.
  interrupted,          ///< The enclosing native call was interrupted.
  session_mismatch,     ///< An observation identified a different terminal session.
  turn_mismatch,        ///< A turn observation did not identify the expected turn.
  prompt_mismatch,      ///< The supplied prompt or observed submission has a different digest.
  unexpected_event,     ///< An event or attempt to send violated the one-turn ordering.
  submission_unknown,   ///< The transport could not confirm the send.
  invalid_binding,      ///< The native adapter supplied an invalid session binding or prompt digest.
};

/// Allows one prompt send and verifies its turn. Use on one executor and serialize observations and sends.
export class gate {
  std::string _session;
  std::string _turn;
  std::string _prompt_sha256;
  state       _state{state::waiting_for_session};

  [[nodiscard]] auto active() const noexcept -> bool;

public:
  /// Sets the session binding and prompt digest. An empty turn binds from the verified prompt submission.
  /// @param session Expected session identity from the native observer.
  /// @param turn A known turn identifier, when the vendor supplies one in advance.
  /// @param prompt_sha256 Digest of the host's exact prompt.
  gate(std::string session, std::string turn, std::string prompt_sha256);
  gate(gate const&)                    = delete;
  auto operator=(gate const&) -> gate& = delete;

  /// Applies one observation. A terminal outcome remains final.
  /// @param event Verified observation from the owned terminal.
  void observe(observation event);

  /// Sends exactly the expected prompt once, after SessionStart and readiness, using the supplied transport.
  /// @param prompt The host-owned prompt bytes, checked against the expected SHA-256.
  /// @param send The transport; true when it confirms forwarding. It can only receive the prompt.
  /// @return True if the transport confirmed forwarding, false for refusal or an unclear send.
  auto submit(std::string_view prompt, std::function<bool(std::string_view)> const& send) -> bool;

  /// @return The current state or terminal outcome.
  [[nodiscard]] auto status() const noexcept -> state;
};

} // namespace centurion::capabilities::session_turn
