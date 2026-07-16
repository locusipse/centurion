export module centurion.cli.tui_controls;

import centurion.cli.tui_state;
import std;

namespace centurion::cli {

/** @brief Keyboard-owned TUI regions; every interactive region is reachable without a pointer. */
export enum class tui_focus { input, transcript, sessions, runs, interactions };

/** @brief Renderer-neutral keys and semantic shortcuts produced by a terminal adapter. */
export enum class tui_key {
  character,
  left,
  right,
  backspace,
  delete_forward,
  home,
  end,
  up,
  down,
  page_up,
  page_down,
  next_focus,
  previous_focus,
  next_tab,
  previous_tab,
  chat_tab,
  runs_tab,
  complete,
  complete_previous,
  theme_picker,
  enter,
  escape,
  run_list,
  run_show,
  run_follow,
  run_pause,
  run_resume,
  run_cancel,
  interaction_list,
  answer_interaction,
  resize,
};

/** @brief One normalized keyboard or resize event accepted by the deterministic input reducer. */
export struct tui_input_event {
  tui_key     key_{tui_key::character}; /**< Normalized key or semantic shortcut. */
  std::string text_;                    /**< UTF-8 insertion text or interaction identifier for `answer_interaction`. */
  std::size_t columns_{};               /**< New width for `resize`; ignored by other events. */
  std::size_t rows_{};                  /**< New height for `resize`; ignored by other events. */

  /**
   * @brief Construct a normalized input event.
   * @param key Normalized key or semantic shortcut.
   * @param text UTF-8 insertion text or interaction identifier.
   * @param columns New width for a resize event.
   * @param rows New height for a resize event.
   */
  explicit tui_input_event(tui_key key, std::string text = {}, std::size_t columns = 0, std::size_t rows = 0)
      : key_(key), text_(std::move(text)), columns_(columns), rows_(rows) {
  }
};

/** @brief External effect requested by the input reducer; execution remains outside the renderer. */
export enum class tui_intent_kind { none, submit_input, select_session, persist_theme, local_detach };

/** @brief One renderer-neutral daemon operation or CLI-local preference write. */
export struct tui_controller_intent {
  tui_intent_kind kind_{tui_intent_kind::none}; /**< External effect, or `none` for presentation-only input. */
  std::string     value_;                       /**< Input, durable identifier, or local preference value. */
};

/** @brief Complete result of one pure TUI input transition. */
export struct tui_input_result {
  tui_state             state_;  /**< Updated daemon/presentation model; daemon-derived fields are unchanged. */
  tui_controller_intent intent_; /**< Optional operation for the owning controller loop. */
};

/**
 * @brief Reduce one normalized keyboard or resize event without transport I/O.
 * @param state Previous TUI state.
 * @param focus Currently focused keyboard region.
 * @param event Input event to apply.
 * @return Updated state, focus, and at most one controller intent.
 */
export auto reduce_tui_input(const tui_state& state, tui_focus& focus, const tui_input_event& event) -> tui_input_result;

/**
 * @brief Normalize one terminal byte sequence using the bindings owned by the FTXUI adapter.
 * @param input Exact bytes reported by FTXUI for one event.
 * @return Semantic input, or no value when the sequence is not a Centurion binding.
 *
 * Tab and Ctrl-I are the same terminal byte (`0x09`), so that byte always
 * requests forward completion and Shift-Tab requests reverse completion.
 * Ctrl-]/Ctrl-[ cycle top-level tabs; Ctrl-[ is terminal-identical to Escape.
 * Ctrl-F and Ctrl-B retain forward/backward pane focus.
 * Ctrl-T opens the local theme picker. Ctrl-L/O/G/U request run
 * list/show/follow and interaction list through the negotiated daemon catalog.
 */
export auto normalize_tui_terminal_input(std::string_view input) -> std::optional<tui_input_event>;

/** @brief Whether the latest viewport needs the single-column fallback layout. @param state TUI model. @return True when narrow. */
export auto tui_uses_compact_layout(const tui_state& state) noexcept -> bool;

} // namespace centurion::cli
