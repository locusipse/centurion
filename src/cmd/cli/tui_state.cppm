export module centurion.cli.tui_state;

import centurion.cli.console_controller;
import std;

namespace centurion::cli {

/** @brief Top-level operator workspace selected in the terminal client. */
export enum class tui_tab { chat, runs };

/** @brief Daemon-derived state consumed by the full-screen terminal renderer. */
export struct tui_daemon_state {
  console_view_state                   console_;      /**< Latest authoritative console-controller projection. */
  std::vector<console_run_status_view> run_statuses_; /**< Latest observed status for each linked workflow run. */
};

/** @brief Ephemeral state owned only by one full-screen terminal client. */
export struct tui_presentation_state {
  tui_tab                    active_tab_{tui_tab::chat}; /**< Locally selected top-level workspace. */
  std::size_t                transcript_scroll_{};       /**< Local transcript scroll offset measured back from the tail. */
  bool                       follow_transcript_{true};   /**< Whether new transcript content keeps the tail visible. */
  std::size_t                selected_session_index_{};  /**< Keyboard-selected row in the latest authorized session list. */
  std::optional<std::string> selected_run_id_;           /**< Locally selected linked run, when one remains available. */
  std::optional<std::string> selected_interaction_id_;   /**< Locally selected durable interaction identifier, when known. */
  std::optional<std::string> transient_error_;           /**< Latest renderer-visible controller diagnostic. */
  std::string                input_;                     /**< Locally edited input that has not been submitted. */
  std::size_t                input_cursor_{};            /**< Byte offset of the local editor cursor in `input_`. */
  std::vector<std::string>   completions_;               /**< Current daemon-derived completion candidates. */
  std::size_t                completion_index_{};        /**< Keyboard-selected completion candidate. */
  std::size_t                viewport_columns_{120};     /**< Latest terminal width observed by the input reducer. */
  std::size_t                viewport_rows_{40};         /**< Latest terminal height observed by the input reducer. */
  std::string                theme_id_{"darkened"};      /**< Active theme, including a picker preview. */
  bool                       theme_picker_open_{};       /**< Whether the modal theme picker owns keyboard input. */
  std::size_t                theme_picker_index_{};      /**< Highlighted theme catalog row. */
  std::string                theme_picker_original_id_;  /**< Theme restored when an open picker is cancelled. */
};

/** @brief Complete deterministic TUI model with daemon and presentation ownership kept distinct. */
export struct tui_state {
  tui_daemon_state       daemon_;       /**< State derived exclusively from controller events. */
  tui_presentation_state presentation_; /**< Non-durable state that is never sent back to the daemon. */
};

/** @brief Authoritative console projection emitted after a controller state transition. */
export struct tui_console_snapshot_event {
  console_view_state state_; /**< Complete renderer-neutral controller projection. */
};

/** @brief One status observation emitted by a controller linked-run follower. */
export struct tui_run_status_event {
  console_run_status_view status_; /**< Daemon-supplied linked-run status. */
};

/** @brief One controller failure made visible without changing daemon-derived state. */
export struct tui_controller_error_event {
  std::string message_; /**< Sanitization-independent diagnostic bytes for later rendering. */
};

/** @brief Closed set of controller events accepted by the pure TUI reducer. */
export using tui_controller_event = std::variant<tui_console_snapshot_event, tui_run_status_event, tui_controller_error_event>;

/**
 * @brief Reduce one controller event without I/O or mutation of the input model.
 * @param state Previous TUI model.
 * @param event Controller event to apply.
 * @return A new deterministic model; presentation state is retained unless its
 * selected durable object disappeared or the event carries a diagnostic.
 */
export auto reduce_tui_state(const tui_state& state, const tui_controller_event& event) -> tui_state;

} // namespace centurion::cli
