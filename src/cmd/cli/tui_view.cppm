/**
 * @file
 * @brief Defines terminal rendering and view-loop contracts for the TUI.
 *
 * The runtime supplies reduced state and receives user intents through this module, which owns viewport layout and
 * presentation but no transport or persistence behavior.
 * @see centurion.cli.tui_runtime
 * @see centurion.cli.tui_controls
 */
export module centurion.cli.tui_view;

import centurion.cli.console_controller;
import centurion.cli.tui_state;
import centurion.cli.tui_controls;
import std;

namespace centurion::cli {

/** @brief Fixed terminal dimensions used to render one deterministic TUI frame. */
export struct tui_viewport {
  std::size_t columns_{120}; /**< Available terminal columns. */
  std::size_t rows_{40};     /**< Available terminal rows. */
};

/**
 * @brief Render the current CLI-private TUI model into one full-screen frame.
 * @param state Reduced daemon and presentation state to display.
 * @param viewport Positive terminal dimensions for deterministic layout.
 * @return Plain terminal-cell contents containing the visible panes and durable identifiers.
 */
export auto render_tui_frame(const tui_state& state, const tui_viewport& viewport = {}) -> std::string;

/**
 * @brief Render one durable entry with the same structured projection semantics as the REPL.
 * @param entry Durable console entry to project.
 * @param commands Negotiated catalog used when the entry requests daemon help.
 * @return Terminal-safe text suitable for a transcript paragraph.
 */
export auto render_tui_entry_text(const console_entry_view& entry, std::span<const console_command_view> commands) -> std::string;

/** @brief Why the full-screen terminal event loop stopped. */
export enum class tui_loop_exit_reason {
  normal,          /**< The operator used a local exit key. */
  cancellation,    /**< The owning client requested cancellation. */
  connection_lost, /**< The daemon connection monitor reported a terminal loss. */
  local_detach,    /**< The operator submitted an exact client-local detach alias. */
};

/** @brief Application-owned hooks used by the FTXUI event-loop adapter. */
export struct tui_loop_options {
  std::stop_token       cancellation_{};     /**< Client-lifetime cancellation observed without blocking terminal input. */
  std::function<bool()> connection_alive_{}; /**< Optional non-blocking connection probe; false leaves the TUI safely. */
  std::function<void(const tui_controller_intent&)>
      intent_sink_{}; /**< Optional blocking daemon/local-effect consumer run by an owned worker. */
  std::function<std::optional<tui_controller_event>()>
                                        controller_event_source_{}; /**< Non-blocking live controller event source. */
  std::function<void(const tui_state&)> state_sink_{}; /**< Optional observer invoked after adapter-applied transitions. */
  std::chrono::milliseconds monitor_interval_{20};     /**< Poll interval for cancellation and connection-loss observation. */
};

/**
 * @brief Replace hostile terminal bytes with bounded inert display text.
 * @param value Untrusted UTF-8 or arbitrary bytes supplied by the daemon or operator.
 * @return Valid UTF-8 with terminal controls and bidi overrides rendered visibly,
 * and oversized values truncated to a fixed display bound.
 */
export auto terminal_safe_text(std::string_view value) -> std::string;

/**
 * @brief Run the CLI-private FTXUI alternate-screen adapter over one TUI model.
 *
 * All FTXUI lifecycle state is stack-owned so normal exit, cancellation,
 * connection loss, and exceptions pass through FTXUI uninstallation. FTXUI's
 * installed signal handlers provide the corresponding handled-signal cleanup.
 * Controller intents are queued to one owned worker before invoking
 * `options.intent_sink_`, so daemon latency never blocks terminal input.
 * Outcomes arrive through controller events; thrown consumer errors are posted
 * through the same reducer path. The alternate screen is restored before a
 * delayed in-flight consumer is joined during shutdown. This presentation
 * adapter never opens daemon state or executes workflows.
 *
 * @param state Initial renderer-neutral TUI state.
 * @param options Cancellation, connection, and controller-intent hooks.
 * @return The application-owned reason the loop stopped.
 */
export auto run_tui_event_loop(tui_state state, const tui_loop_options& options = {}) -> tui_loop_exit_reason;

} // namespace centurion::cli
