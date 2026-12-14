/// @file
/// @brief Classifies vendor headless stdout without returning its contents.
export module centurion.host.session_stdout;

import std;
import centurion.engine.json;

namespace centurion::host::session_stdout {

/// What the vendor's structured stdout establishes about a single invocation.
export enum class outcome {
  completed, ///< The vendor reported successful completion in a valid output.
  failed,    ///< The vendor reported failure.
  blocked,   ///< The vendor's structured output reports a permission denial.
  invalid,   ///< The vendor or its output was unsupported, malformed or incomplete.
};

/// Numeric measurements copied from the final, validated vendor result.
export struct measurements {
  std::optional<std::uint64_t> input_tokens_{};       ///< Vendor input tokens, including cache hits for Codex.
  std::optional<std::uint64_t> output_tokens_{};      ///< Generated tokens.
  std::optional<std::uint64_t> cache_read_tokens_{};  ///< Input tokens served from cache.
  std::optional<std::uint64_t> cache_write_tokens_{}; ///< Claude input tokens written to cache.
  std::optional<double>        cost_usd_{};           ///< Total cost reported by the vendor in US dollars.

  /// Whether two are the same in every member.
  /// @return True when they are.
  friend auto operator==(measurements const&, measurements const&) -> bool = default;
};

/// One command a Codex turn reported (a completed `command_execution` item).
export struct codex_command {
  std::string        command_;     ///< The command text as Codex reported it, unbounded here.
  std::optional<int> exit_code_{}; ///< Its exit code, when Codex reported one.
  std::string        status_;      ///< Codex's item status, such as `completed`, `failed` or `declined`.
};

/// What one Codex `exec --json` turn reported, read over the grammar `classify` enforces for Codex.
export struct codex_turn {
  outcome                    outcome_{outcome::invalid}; ///< completed, failed (turn.failed or a fatal error) or invalid.
  measurements               usage_{};                   ///< The usage of a completed turn.
  std::string                thread_{};                  ///< The thread id when it is a lowercase UUID, else empty.
  std::optional<std::string> message_{};                 ///< The text of the last `agent_message` item, when there was one.
  std::vector<codex_command> commands_{};                ///< Completed `command_execution` items, in order.
};

/// Reads one Codex JSONL turn: one `thread.started`, one `turn.started`, `item.*` events, then exactly one
/// `turn.completed` (with usage) or `turn.failed`; a fatal `error` event may come before the end, and nonfatal `error`
/// items may precede the turn. Unlike `classify` it keeps the last agent message and the commands, for the agent
/// activity's Codex runner (ADR-0106 section 5), and it takes the caller's byte bound.
/// @param bytes The entire captured stdout.
/// @param bound Stdout over this many bytes is invalid.
/// @return What the turn reported. Its outcome is `invalid` for a broken grammar.
export [[nodiscard]] auto read_codex(std::string_view bytes, std::size_t bound) -> codex_turn;

/// One Bash command a Claude `stream-json` stream reported (ADR-0107 section 6).
export struct claude_command {
  std::string        command_;     ///< The `command` of the Bash tool call as Claude reported it, unbounded here.
  std::optional<int> exit_code_{}; ///< 0 for a result without error, N for an error result that begins `Exit code N`.
  std::string        status_;      ///< `ran` with an exit code, `denied` (in the result's denials) or `failed`.
};

/// The input fields a tool use's target is made from (ADR-0119, ADR-0120 section 2): no other field of its input is kept.
export struct claude_tool_fields {
  std::optional<std::string> file_path_{};     ///< `file_path`, of Read, Write, Edit and MultiEdit.
  std::optional<std::string> notebook_path_{}; ///< `notebook_path`, of NotebookEdit.
  std::optional<std::string> pattern_{};       ///< `pattern`, of Grep and Glob.
  std::optional<std::string> path_{};          ///< `path`, the directory Grep or Glob searched.

  /// Whether two are the same in every member.
  /// @return True when they are.
  friend auto operator==(claude_tool_fields const&, claude_tool_fields const&) -> bool = default;
};

/// Reads the target fields of one tool input object.
/// @param input The `input` or `tool_input` object of a tool use; anything else gives no fields.
/// @return The fields that are strings.
export [[nodiscard]] auto tool_fields_of(engine::json::value input) -> claude_tool_fields;

/// One tool use other than Bash that a Claude `stream-json` stream reported (ADR-0120 section 2).
export struct claude_tool {
  std::string        tool_;   ///< The tool's name.
  claude_tool_fields fields_; ///< The fields its target is made from.
  std::string        status_; ///< `ran` (answered without error), `failed` (an error, or no answer) or `denied`.
};

/// What one Claude `stream-json` stream reported, read over its grammar.
export struct claude_stream {
  bool                        valid_{false}; ///< Whether the stream kept the grammar.
  std::string                 result_{};     ///< The text of its one `result` line, for the version 1 result reader.
  std::vector<claude_command> commands_{};   ///< Every Bash tool call, in order, then denied ones it never showed.
  std::vector<claude_tool>    tools_{};      ///< Every other tool use, in order, then denied ones it never showed.
};

/// Reads one `claude -p --output-format stream-json --verbose` stream (ADR-0107 section 6): every line is one JSON
/// object with unique top-level keys and a string `type`; the first is the `system` line of subtype `init`; then come
/// `assistant` and `user` messages and any other non-result event; the last is the one `result` line. A stream with no
/// `result` line, two, or one that is not last is broken. Each `tool_use` block named `Bash` in an assistant message is
/// one command; the `tool_result` block of a user message that answers it gives its exit code: 0 without `is_error`, N
/// when an error's text begins `Exit code N`, else the command `failed`. A command whose tool-use id the result lists in
/// `permission_denials` is `denied`, and a denied Bash call the stream never showed is added from its `tool_input`.
/// Every other `tool_use` block is one tool use, read the same way: `ran` when answered without error, `failed` when
/// answered with one or never answered, `denied` when the result lists it; only its target fields are kept.
/// @param bytes The entire captured stdout.
/// @param bound Stdout over this many bytes is broken.
/// @return What the stream reported; `valid_` is false for a broken grammar.
export [[nodiscard]] auto read_claude_stream(std::string_view bytes, std::size_t bound) -> claude_stream;

/// The most bytes of text a running turn's progress keeps: its last 4 KiB (ADR-0123 section 4).
export inline constexpr std::size_t max_live_text_bytes = 4096;
/// The most tool uses a running turn's progress lists.
export inline constexpr std::size_t max_live_tools = 64;
/// The most bytes of a structured reply a running turn's progress keeps whole; a longer one is kept as a partial tail.
export inline constexpr std::size_t max_live_reply_bytes = 65'536;

/// One tool use a running turn asked for, as its progress shows it (ADR-0123 section 4).
export struct live_tool {
  std::string                tool_;    ///< The tool's name; `Bash` for a Claude command, `command` for a Codex one.
  claude_tool_fields         fields_;  ///< The fields its target is made from.
  std::optional<std::string> program_; ///< A command's first word, for its target; never the rest of the command.
  std::string                status_;  ///< `asked` until answered, then `ran`, `failed` or `denied`.

  /// Whether two are the same in every member.
  /// @return True when they are.
  friend auto operator==(live_tool const&, live_tool const&) -> bool = default;
};

/// What a running turn shows: the last of its text, the tool uses it asked for and its usage so far. Thinking text is
/// never kept (ADR-0123 section 4).
export struct live_progress {
  std::string            text_;                   ///< The last `max_live_text_bytes` of the text, cut at a UTF-8 boundary.
  std::vector<live_tool> tools_;                  ///< The tool uses, in order, at most `max_live_tools`.
  bool                   tools_truncated_{false}; ///< Whether more were asked for than are listed.
  measurements           usage_;                  ///< The usage so far, where the vendor reports it.
  /// The turn's reply once whole: Claude's `StructuredOutput` input, as JSON, or Codex's last agent message, whose
  /// earlier messages are in `text_`. Empty until it arrives, or when it is over `max_live_reply_bytes`.
  std::string reply_;
  /// The last `max_live_text_bytes` of a Claude reply still being written (`--include-partial-messages`), raw JSON.
  std::string reply_partial_;

  /// Whether two are the same in every member.
  /// @return True when they are.
  friend auto operator==(live_progress const&, live_progress const&) -> bool = default;
};

/// Appends text to a tail, keeping its last @p max bytes and never a broken UTF-8 character at its start.
/// @param tail The tail so far.
/// @param more The text to add.
/// @param max The most bytes to keep.
export auto keep_tail(std::string& tail, std::string_view more, std::size_t max = max_live_text_bytes) -> void;

/// Cuts output that arrives in pieces into the lines the whole-buffer readers would see: each line ends at `\n`, an
/// empty line is a line, and a last line with no `\n` is given by `finish` when it is not empty.
export class line_splitter {
  std::string _partial;

public:
  /// Takes the next piece and gives each line it completes.
  /// @param piece The bytes that arrived.
  /// @param each Receives each completed line, without its `\n`.
  auto feed(std::string_view piece, std::function<void(std::string_view)> const& each) -> void;
  /// Ends the output and gives its last line, when it did not end with `\n` and is not empty.
  /// @param each Receives that line.
  auto finish(std::function<void(std::string_view)> const& each) -> void;
};

/// Reads a Claude `stream-json` stream one line at a time, over the grammar of `read_claude_stream`, which loops over it.
export class claude_reader {
  struct state;
  std::unique_ptr<state> _state;

public:
  /// Starts a stream.
  claude_reader();
  /// Ends the reader.
  ~claude_reader();
  /// Takes another reader's stream.
  claude_reader(claude_reader&&) noexcept;
  /// Takes another reader's stream.
  /// @return This reader.
  auto operator=(claude_reader&&) noexcept -> claude_reader&;
  /// Not copyable: a stream is read once.
  claude_reader(claude_reader const&) = delete;
  /// Not copyable: a stream is read once.
  /// @return Never.
  auto operator=(claude_reader const&) -> claude_reader& = delete;

  /// Reads one line.
  /// @param text The line, without its `\n`.
  /// @return Whether the stream still keeps the grammar; once broken, it stays broken.
  auto line(std::string_view text) -> bool;
  /// What the stream shows so far.
  /// @return Its text tail, its tool uses and its usage.
  [[nodiscard]] auto progress() const -> live_progress const&;
  /// Ends the stream.
  /// @return What `read_claude_stream` returns for the same lines.
  [[nodiscard]] auto finish() -> claude_stream;
};

/// Reads a Codex `exec --json` stream one line at a time, over the grammar of `read_codex`, which loops over it.
export class codex_reader {
  struct state;
  std::unique_ptr<state> _state;

public:
  /// Starts a stream.
  codex_reader();
  /// Ends the reader.
  ~codex_reader();
  /// Takes another reader's stream.
  codex_reader(codex_reader&&) noexcept;
  /// Takes another reader's stream.
  /// @return This reader.
  auto operator=(codex_reader&&) noexcept -> codex_reader&;
  /// Not copyable: a stream is read once.
  codex_reader(codex_reader const&) = delete;
  /// Not copyable: a stream is read once.
  /// @return Never.
  auto operator=(codex_reader const&) -> codex_reader& = delete;

  /// Reads one line.
  /// @param text The line, without its `\n`.
  /// @return Whether the stream still keeps the grammar; once broken, it stays broken.
  auto line(std::string_view text) -> bool;
  /// What the stream shows so far.
  /// @return Its agent messages' text tail, its commands and, once the turn completes, its usage.
  [[nodiscard]] auto progress() const -> live_progress const&;
  /// Ends the stream.
  /// @return What `read_codex` returns for the same lines.
  [[nodiscard]] auto finish() -> codex_turn;
};

/// Classifies one bounded Codex JSONL turn or one Claude JSON result.
/// @param vendor The host-selected profile vendor, `codex` or `claude`.
/// @param bytes The entire captured stdout after the transport has reached EOF.
/// @param usage Optional output for measurements when completion is established.
/// @param codex_thread Optional output for the bounded Codex thread identity from a completed invocation.
/// @return A fixed outcome. The caller must independently verify exit status and the requested effect.
export [[nodiscard]] auto classify(std::string_view vendor, std::string_view bytes, measurements* usage = nullptr,
                                   std::string* codex_thread = nullptr) -> outcome;

/// Parses one JSON object and rejects a repeated top-level key, which the JSON reader would otherwise resolve to the
/// last occurrence. Shared by every host reader of vendor stdout and of untrusted object inputs.
/// @param text The complete JSON text.
/// @return The document whose root is an object with each top-level key once, or no value.
export [[nodiscard]] auto strict_object(std::string_view text) -> std::optional<engine::json::document>;

} // namespace centurion::host::session_stdout
