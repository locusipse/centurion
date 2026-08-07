/**
 * @file
 * @brief Defines the TUI's complete view state and event vocabulary.
 *
 * The runtime reduces controller events through this module, controls inspect it to produce intents, and the view
 * renders it as a terminal frame.
 * @see centurion.cli.tui_controls
 * @see centurion.cli.tui_view
 */
export module centurion.cli.tui_state;

import centurion.cli.console_controller;
import std;

namespace centurion::cli {

/** @brief Top-level operator workspace selected in the terminal client. */
export enum class tui_tab { chat, runs };

/** @brief Maximum daemon page size accepted by the TUI model-catalog reducer. */
export inline constexpr std::size_t maximum_tui_model_catalog_page_size = 100U;

/** @brief Maximum number of pages accepted for one atomic TUI catalog load. */
export inline constexpr std::size_t maximum_tui_model_catalog_pages = 32U;

/** @brief Exact daemon-projected model row retained without identity collapsing. */
export struct tui_model_catalog_row {
  std::string provider_;             /**< Case-sensitive provider identity. */
  std::string model_;                /**< Case-sensitive model identity. */
  std::string state_;                /**< Stable daemon catalog-state name. */
  std::string reason_;               /**< Stable redacted daemon reason. */
  bool        selection_eligible_{}; /**< Whether the daemon permits an exact pin. */
};

/** @brief Latest durable console model selection returned by the daemon. */
export struct tui_model_selection {
  std::uint64_t              revision_{}; /**< Positive append-only console selection revision. */
  std::string                mode_;       /**< Stable `auto` or `pinned` mode. */
  std::optional<std::string> provider_;   /**< Exact pinned provider; absent for `auto`. */
  std::optional<std::string> model_;      /**< Exact pinned model; absent for `auto`. */
};

/** @brief One complete atomic model-catalog projection suitable for reconnect rehydration. */
export struct tui_model_catalog_projection {
  std::vector<tui_model_catalog_row> rows_;                  /**< Bounded exact catalog union. */
  std::string                        snapshot_key_;          /**< Opaque daemon snapshot/generation boundary. */
  std::uint64_t                      catalog_sequence_{};    /**< Latest durable catalog revision represented. */
  std::string                        availability_evidence_; /**< Stable current, stale, or none evidence name. */
};

/** @brief Client-side lifecycle of one model picker operation. */
export enum class tui_model_picker_status { idle, loading, refreshing, selecting, ready, error };

/** @brief Closed set of operation kinds used to reject stale asynchronous completions. */
export enum class tui_model_operation_kind { none, load_catalog, refresh_catalog, select_model };

/** @brief CLI-private state for atomic catalog loads and daemon-authoritative selection. */
export struct tui_model_picker_state {
  tui_model_catalog_projection       visible_catalog_;                       /**< Last complete daemon catalog safe to render. */
  std::optional<tui_model_selection> selection_;                             /**< Latest daemon-returned durable selection. */
  tui_model_picker_status            status_{tui_model_picker_status::idle}; /**< Current local operation status. */
  std::optional<std::string>         error_;                                 /**< Latest bounded controller diagnostic. */
  std::uint64_t                      latest_operation_id_{};                 /**< Highest operation generation ever accepted. */
  std::uint64_t                      active_operation_id_{};                 /**< Nonzero generation for the active operation. */
  tui_model_operation_kind           active_operation_kind_{tui_model_operation_kind::none}; /**< Active effect kind. */
  bool                               catalog_reload_required_{};    /**< Whether a newer watch revision requires a re-read. */
  std::uint64_t                      announced_catalog_sequence_{}; /**< Highest committed watch revision observed. */
  std::vector<tui_model_catalog_row> staged_rows_;                  /**< Pages hidden until one complete boundary arrives. */
  std::string                        staged_snapshot_key_;          /**< Boundary shared by every staged page. */
  std::uint64_t                      staged_catalog_sequence_{};    /**< Durable sequence shared by staged pages. */
  std::string                        staged_availability_evidence_; /**< Availability name shared by staged pages. */
  std::string                        staged_next_page_token_;       /**< Exact token required from the next page event. */
  std::size_t                        staged_page_count_{};          /**< Accepted pages in the active load. */
};

/** @brief Daemon-derived state consumed by the full-screen terminal renderer. */
export struct tui_daemon_state {
  console_view_state                   console_;      /**< Latest authoritative console-controller projection. */
  std::vector<console_run_status_view> run_statuses_; /**< Latest observed status for each linked workflow run. */
  tui_model_picker_state               model_picker_; /**< Authoritative model catalog and selection projection. */
};

/** @brief Ephemeral state owned only by one full-screen terminal client. */
export struct tui_presentation_state {
  tui_tab                    active_tab_{tui_tab::chat};    /**< Locally selected top-level workspace. */
  std::size_t                transcript_scroll_{};          /**< Local transcript scroll offset measured back from the tail. */
  bool                       follow_transcript_{true};      /**< Whether new transcript content keeps the tail visible. */
  std::size_t                selected_session_index_{};     /**< Keyboard-selected row in the latest authorized session list. */
  std::optional<std::string> selected_run_id_;              /**< Locally selected linked run, when one remains available. */
  std::optional<std::string> selected_interaction_id_;      /**< Locally selected durable interaction identifier, when known. */
  std::optional<std::string> transient_error_;              /**< Latest renderer-visible controller diagnostic. */
  std::string                input_;                        /**< Locally edited input that has not been submitted. */
  std::size_t                input_cursor_{};               /**< Byte offset of the local editor cursor in `input_`. */
  std::vector<std::string>   completions_;                  /**< Current daemon-derived completion candidates. */
  std::size_t                completion_index_{};           /**< Keyboard-selected completion candidate. */
  std::size_t                viewport_columns_{120};        /**< Latest terminal width observed by the input reducer. */
  std::size_t                viewport_rows_{40};            /**< Latest terminal height observed by the input reducer. */
  std::string                theme_id_{"darkened"};         /**< Active theme, including a picker preview. */
  bool                       theme_picker_open_{};          /**< Whether the modal theme picker owns keyboard input. */
  std::size_t                theme_picker_index_{};         /**< Highlighted theme catalog row. */
  std::string                theme_picker_original_id_;     /**< Theme restored when an open picker is cancelled. */
  bool                       model_picker_open_{};          /**< Whether the floating model picker owns keyboard input. */
  std::string                model_picker_search_;          /**< Bounded ephemeral exact-identity search text. */
  std::size_t                model_picker_search_cursor_{}; /**< Byte cursor within the picker search text. */
  std::string                model_picker_provider_filter_; /**< Exact provider filter, or empty for every provider. */
  std::string                model_picker_state_filter_;    /**< Exact daemon state filter, or empty for every state. */
  std::size_t                model_picker_index_{};         /**< Highlighted row within the filtered picker projection. */
  bool                       model_picker_detail_open_{};   /**< Whether the selected row explanation is expanded. */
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

/** @brief Begin one asynchronous model catalog, refresh, or selection operation. */
export struct tui_model_operation_started_event {
  std::uint64_t            operation_id_{}; /**< Monotonic nonzero client operation generation. */
  tui_model_operation_kind kind_{};         /**< Effect whose completion is expected. */
};

/** @brief One bounded page from an atomic daemon model-catalog projection. */
export struct tui_model_catalog_page_event {
  std::uint64_t                      operation_id_{};        /**< Generation that requested this page. */
  std::string                        page_token_;            /**< Token used to request this page. */
  std::string                        next_page_token_;       /**< Token for the next page; empty completes the load. */
  std::vector<tui_model_catalog_row> rows_;                  /**< Exact rows in daemon order. */
  std::string                        snapshot_key_;          /**< Opaque atomic snapshot/generation boundary. */
  std::uint64_t                      catalog_sequence_{};    /**< Durable revision represented by the page. */
  std::string                        availability_evidence_; /**< Stable availability evidence name. */
};

/** @brief Latest durable selection returned by a successful revision-fenced mutation. */
export struct tui_model_selection_committed_event {
  std::uint64_t       operation_id_{}; /**< Generation that initiated the mutation. */
  tui_model_selection selection_;      /**< Exact daemon-returned revision and identity. */
};

/** @brief One committed catalog-watch hint that requires an authoritative page re-read. */
export struct tui_model_catalog_revision_event {
  std::uint64_t sequence_{}; /**< Monotonic durable catalog revision. */
};

/** @brief Complete daemon projections used after session selection or reconnect. */
export struct tui_model_rehydrated_event {
  tui_model_catalog_projection catalog_;   /**< Complete bounded current catalog. */
  tui_model_selection          selection_; /**< Current durable console selection. */
};

/** @brief Classified failure of one asynchronous model operation. */
export struct tui_model_operation_error_event {
  std::uint64_t operation_id_{}; /**< Generation whose effect failed. */
  std::string   message_;        /**< Bounded redacted controller diagnostic. */
};

/** @brief Local cancellation fence for one model operation. */
export struct tui_model_operation_cancelled_event {
  std::uint64_t operation_id_{}; /**< Generation invalidated by cancellation. */
};

/** @brief Closed set of controller events accepted by the pure TUI reducer. */
export using tui_controller_event =
    std::variant<tui_console_snapshot_event, tui_run_status_event, tui_controller_error_event, tui_model_operation_started_event,
                 tui_model_catalog_page_event, tui_model_selection_committed_event, tui_model_catalog_revision_event,
                 tui_model_rehydrated_event, tui_model_operation_error_event, tui_model_operation_cancelled_event>;

/**
 * @brief Reduce one controller event without I/O or mutation of the input model.
 * @param state Previous TUI model.
 * @param event Controller event to apply.
 * @return A new deterministic model; presentation state is retained unless its
 * selected durable object disappeared or the event carries a diagnostic.
 */
export auto reduce_tui_state(const tui_state& state, const tui_controller_event& event) -> tui_state;

} // namespace centurion::cli
