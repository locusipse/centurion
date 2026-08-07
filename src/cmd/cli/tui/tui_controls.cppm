/**
 * @file
 * @brief Defines TUI keys, focus state, local editor actions, and user intents.
 *
 * The runtime feeds decoded input through this module, and the view consumes the resulting intents without owning
 * console transport or durable state.
 * @see centurion.cli.tui_runtime
 * @see centurion.cli.tui_view
 */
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
  model_picker,
  model_provider_filter,
  model_state_filter,
  model_refresh,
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
export enum class tui_intent_kind {
  none,
  submit_input,
  select_session,
  persist_theme,
  local_detach,
  load_models,
  refresh_models,
  select_model
};

/** @brief One renderer-neutral daemon operation or CLI-local preference write. */
export struct tui_controller_intent {
  tui_intent_kind            kind_{tui_intent_kind::none}; /**< External effect, or `none` for presentation-only input. */
  std::string                value_;                       /**< Input, durable identifier, or local preference value. */
  std::uint64_t              operation_id_{};              /**< Nonzero model operation generation, when applicable. */
  std::uint64_t              expected_revision_{};         /**< Daemon selection revision fence, when applicable. */
  std::optional<std::string> provider_;                    /**< Exact provider for a pinned selection. */
  std::optional<std::string> model_;                       /**< Exact model for a pinned selection. */
};

/** @brief Complete result of one pure TUI input transition. */
export struct tui_input_result {
  tui_state             state_;  /**< Updated daemon/presentation model; daemon-derived fields are unchanged. */
  tui_controller_intent intent_; /**< Optional operation for the owning controller loop. */
};

/** @brief One ephemeral picker choice derived from the authoritative daemon catalog. */
export struct tui_model_picker_choice {
  std::optional<std::string> provider_;             /**< Exact provider, absent only for `Auto`. */
  std::optional<std::string> model_;                /**< Exact model, absent only for `Auto`. */
  std::string                state_;                /**< Stable daemon state or `automatic`. */
  std::string                reason_;               /**< Stable redacted explanation. */
  bool                       selection_eligible_{}; /**< Whether apply may request this exact choice. */
  bool                       selected_{};           /**< Whether this is the daemon-returned durable choice. */
};

/**
 * @brief Project the picker rows after bounded search and exact provider/state filters.
 * @param state TUI state containing authoritative catalog rows and ephemeral filters.
 * @return `Auto` plus every matching exact catalog variation in daemon order.
 */
export auto tui_model_picker_choices(const tui_state& state) -> std::vector<tui_model_picker_choice>;

/**
 * @brief Reduce one normalized keyboard or resize event without transport I/O.
 * @param state Previous TUI state.
 * @param focus Currently focused keyboard region.
 * @param event Input event to apply.
 * @return Updated state, focus, and at most one controller intent.
 */
export auto reduce_tui_input(const tui_state& state, tui_focus& focus, const tui_input_event& event) -> tui_input_result;

/**
 * @brief Begin one bounded model-catalog load or explicit refresh.
 * @param state Previous TUI state.
 * @param operation_id Monotonic nonzero client operation generation.
 * @param refresh Whether to invoke refresh before reading the authoritative catalog.
 * @return Loading state plus one typed controller intent, or a local validation error and no intent.
 */
export auto request_tui_model_catalog(const tui_state& state, std::uint64_t operation_id, bool refresh) -> tui_input_result;

/**
 * @brief Begin a revision-fenced `Auto` or exact pinned model selection.
 * @param state Previous TUI state containing the current daemon selection revision.
 * @param operation_id Monotonic nonzero client operation generation.
 * @param provider Exact provider for a pin, or absent for `Auto`.
 * @param model Exact model for a pin, or absent for `Auto`.
 * @return Selecting state plus one typed daemon intent, or a local validation error and no intent.
 */
export auto request_tui_model_selection(const tui_state& state, std::uint64_t operation_id,
                                        std::optional<std::string> provider = std::nullopt,
                                        std::optional<std::string> model    = std::nullopt) -> tui_input_result;

/**
 * @brief Normalize one terminal byte sequence using the bindings owned by the FTXUI adapter.
 * @param input Exact bytes reported by FTXUI for one event.
 * @return Semantic input, or no value when the sequence is not a Centurion binding.
 *
 * Tab and Ctrl-I are the same terminal byte (`0x09`), so that byte always
 * requests forward completion and Shift-Tab requests reverse completion.
 * Ctrl-]/Ctrl-[ cycle top-level tabs; Ctrl-[ is terminal-identical to Escape.
 * Ctrl-F and Ctrl-B retain forward/backward pane focus.
 * Ctrl-T opens the local theme picker and Ctrl-P opens the model picker.
 * While that picker is open, Ctrl-V cycles provider, Ctrl-N cycles state, and
 * Ctrl-D requests authenticated discovery refresh; outside it they are no-ops.
 * Ctrl-L/O/G/U request run
 * list/show/follow and interaction list through the negotiated daemon catalog.
 */
export auto normalize_tui_terminal_input(std::string_view input) -> std::optional<tui_input_event>;

/** @brief Whether the latest viewport needs the single-column fallback layout. @param state TUI model. @return True when narrow. */
export auto tui_uses_compact_layout(const tui_state& state) noexcept -> bool;

} // namespace centurion::cli
