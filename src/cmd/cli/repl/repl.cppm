/**
 * @file
 * @brief Defines the terminal REPL options, editor, and execution entry point.
 *
 * The module combines local line-editing behavior with the transport-neutral console controller while keeping daemon
 * commands and model work on the authenticated service boundary.
 * @see centurion.cli.console_controller
 * @see centurion.cli.local_controls
 */
export module centurion.cli.repl;

import centurion.cli.console_controller;
import std;

namespace centurion::cli {

/** @brief Configuration accepted by the line-oriented interactive client. */
export struct repl_options {
  std::optional<std::filesystem::path> config_directory_{}; /**< Optional endpoint/auth discovery override. */
  std::optional<std::string>           session_id_{};       /**< Persisted session selected for explicit resume. */
  std::size_t                          history_limit_{100}; /**< Maximum local input history entries retained. */
};

/** @brief Result of feeding one byte to the deterministic REPL input editor. */
export enum class edit_result { pending, submitted, end_of_input, interrupted };

/** @brief Small project-owned line editor used by the ordinary-terminal REPL. */
export class repl_line_editor {
  std::string                _line;
  std::size_t                _cursor{};
  std::vector<std::string>   _history;
  std::size_t                _history_limit;
  std::optional<std::size_t> _history_index;
  std::string                _saved_line;
  std::string                _escape;

  auto recall(bool older) -> void;

public:
  /** @brief Construct an editor with bounded local history. @param history_limit Maximum retained entries. */
  explicit repl_line_editor(std::size_t history_limit = 100);

  /** @brief Feed one input byte. @param byte Byte read from the terminal. @return Resulting editor action. */
  auto feed(char byte) -> edit_result;

  /** @brief Current editable line. @return Line buffer. */
  [[nodiscard]] auto line() const noexcept -> std::string_view;

  /** @brief Current UTF-8 grapheme boundary within `line()`. @return Buffer offset used for insertion. */
  [[nodiscard]] auto cursor() const noexcept -> std::size_t;

  /** @brief Accept the current line into bounded history and clear the editor. @return Submitted line. */
  auto take_line() -> std::string;

  /**
   * @brief Restore an authoritatively rejected line at its exact grapheme cursor.
   * @param line Rejected editable input bytes.
   * @param cursor Previously selected UTF-8 grapheme boundary.
   */
  auto restore_line(std::string line, std::size_t cursor) -> void;

  /** @brief Clear an interrupted line without adding it to history. */
  auto clear() -> void;

  /** @brief Number of retained history entries. @return Bounded history size. */
  [[nodiscard]] auto history_size() const noexcept -> std::size_t;
};

/**
 * @brief Serialized ordinary-terminal prompt renderer with a retained input snapshot.
 *
 * Follow workers may render committed entries through this object while the
 * input thread edits the next line. The renderer clears every wrapped prompt
 * row, writes the entries, and restores the latest complete editor snapshot.
 */
export class repl_terminal_renderer {
  std::mutex  _mutex;
  std::size_t _columns;
  std::string _line;
  std::size_t _cursor{};
  std::size_t _cursor_row{};
  bool        _visible{};

  auto erase_locked(std::ostream& out) -> bool;
  auto finish_line_locked(std::ostream& out) -> void;
  auto redraw_locked(std::ostream& out) -> void;

public:
  /** @brief Construct a renderer. @param columns Positive terminal width in display cells. */
  explicit repl_terminal_renderer(std::size_t columns = 80);

  /** @brief Atomically snapshot and redraw the current editor input. @param out Terminal output. @param editor Editor state. */
  auto redraw(std::ostream& out, const repl_line_editor& editor) -> void;

  /**
   * @brief Render committed entries without corrupting an active prompt.
   * @param out Terminal output.
   * @param entries Newly committed renderer-neutral entries.
   * @param commands Authoritative daemon command catalog.
   * @param workspace_controls Advertised availability of the client-owned `/workspace` controls.
   */
  auto render_entries(std::ostream& out, std::span<const console_entry_view> entries,
                      std::span<const console_command_view> commands           = {},
                      const console_workspace_controls_view& workspace_controls = {}) -> void;

  /**
   * @brief Write terminal text while preserving an active prompt as one serialized operation.
   * @param prompt_out Stream containing the active prompt.
   * @param destination Stream receiving the text; it may be the prompt stream or a diagnostic stream.
   * @param text Complete text to write.
   * @param restore_prompt Whether to restore a prompt that was visible before the write.
   */
  auto write(std::ostream& prompt_out, std::ostream& destination, std::string_view text, bool restore_prompt = true) -> void;

  /**
   * @brief Finish an interrupted input line, write the interrupt marker, and redraw atomically.
   * @param out Terminal output.
   * @param editor Cleared editor state to restore after the marker.
   */
  auto interrupt(std::ostream& out, const repl_line_editor& editor) -> void;

  /** @brief End the active prompt line before terminal shutdown or submission. @param out Terminal output. */
  auto finish_line(std::ostream& out) -> void;
};

/**
 * @brief Run a deterministic stream-backed REPL through the daemon controller.
 * @param options Endpoint and history configuration.
 * @param in Input stream; EOF stops only this client.
 * @param out Prompt and transcript output.
 * @param err Diagnostics.
 * @return Zero on EOF, exact `/quit`, `/exit`, or `:quit` detach, or authoritative session close;
 * otherwise the classified controller error code.
 */
export auto run_repl(const repl_options& options, std::istream& in, std::ostream& out, std::ostream& err) -> int;

/**
 * @brief Render text with a label on its first line and a continuation prefix thereafter.
 * @param out Destination stream.
 * @param label First-line label.
 * @param text Possibly multiline text.
 */
export auto render_repl_text(std::ostream& out, std::string_view label, std::string_view text) -> void;

/**
 * @brief Render one controller entry without exposing terminal control sequences.
 * @param out Destination stream.
 * @param entry Renderer-neutral committed entry.
 * @param commands Authoritative daemon catalog used when the result requests help rendering.
 * @param workspace_controls Advertised availability of the client-owned `/workspace` controls. Defaults to
 *        unadvertised so a caller that negotiated nothing never renders the affordance as offered.
 */
export auto render_repl_entry(std::ostream& out, const console_entry_view& entry,
                              std::span<const console_command_view>  commands           = {},
                              const console_workspace_controls_view& workspace_controls = {}) -> void;

/**
 * @brief Render one daemon-supplied linked-run status without terminal control sequences.
 * @param out Destination stream.
 * @param status Renderer-neutral linked-run status.
 */
export auto render_repl_run_status(std::ostream& out, const console_run_status_view& status) -> void;

/** @brief Run the raw ordinary-terminal editor over stdin/stdout. @param options REPL configuration. @return Exit code. */
export auto run_terminal_repl(const repl_options& options) -> int;

/**
 * @brief Run the raw ordinary-terminal loop over an already configured input descriptor.
 * @param options REPL configuration.
 * @param input_fd Descriptor supplying raw input bytes.
 * @param out Prompt and transcript output.
 * @param err Diagnostics.
 * @param columns Positive terminal width in display cells.
 * @return Zero on EOF, exact `/quit`, `/exit`, or `:quit` detach, or authoritative session close;
 * otherwise a classified error code.
 */
export auto run_terminal_repl_io(const repl_options& options, int input_fd, std::ostream& out, std::ostream& err,
                                 std::size_t columns = 80) -> int;

} // namespace centurion::cli
