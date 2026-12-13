/// @file
/// @brief The contract of `centurion.turn@1` over the `turn.call` capability (ADR-0110, names from ADR-0112): one model
/// turn of headless Claude Code or Codex with every vendor tool off.
///
/// A turn takes a conversation in Centurion's content blocks, version 2 (`text`, `json`, `tool_use`, `tool_result`), and
/// returns the model's reply in the same blocks. Neither CLI takes a conversation, so the messages are rendered into one
/// fixed transcript, passed as the prompt, and the reply is forced through a JSON schema built from the request's
/// `response_schema` and `tools`: an answer, or a list of tool calls. The runner is `agent_run::run_turn`; this module
/// holds the pure parts: the grant, the input, the transcript, the reply schema, and the result.
export module centurion.host.turn_contract;

import std;
import centurion.host.agent_contract;

namespace centurion::host::turn_contract {

/// The capability a bundle is granted to call `centurion.turn@1`.
export inline constexpr std::string_view capability_name = "turn.call";
/// The implementation label recorded with every call.
export inline constexpr std::string_view implementation = "turn.call/headless@1";
/// Bytes of the rendered transcript, at most. It goes on the CLI's stdin (ADR-0110 section 4), so no argument limit
/// bounds it; this bound holds the rendering of any input within `max_input_bytes`, whose escaping it can only shrink,
/// with room for the elements around each message.
export inline constexpr std::size_t max_transcript_bytes = 393'216;
/// Bytes of the input, at most.
export inline constexpr std::size_t max_input_bytes = 262'144;
/// Messages in one conversation, at most.
export inline constexpr std::size_t max_messages = 256;
/// Tool definitions in one request, at most.
export inline constexpr std::size_t max_tools = 32;
/// Tool calls in one reply, at most.
export inline constexpr std::size_t max_tool_calls = 16;
/// The sentence appended to every turn's system text (ADR-0110 section 2).
export inline constexpr std::string_view turn_note =
    "You have no tools of your own and cannot run commands or read files. The conversation so far is given as a "
    "transcript of <message> elements; reply to its last user message. Reply only in the given JSON schema: put your "
    "reply in `answer`, or, to use one of the listed tools, list the calls in `tool_calls` and set `answer` to null. "
    "The results come back in the next message.";

/// The closed grant limits of `turn.call` (ADR-0110 section 7).
export struct limits {
  std::vector<std::string>     vendors_;                ///< "claude", "codex" or both.
  agent_contract::vendor_lists models_;                 ///< Allowed models per vendor.
  agent_contract::vendor_lists efforts_;                ///< Allowed effort levels per vendor.
  std::optional<double>        max_budget_usd_{};       ///< Greatest per-call budget; required with claude.
  std::uint64_t                max_deadline_ms_{0};     ///< Greatest per-call deadline, 1,000 to 1,500,000.
  std::optional<std::uint64_t> codex_max_run_tokens_{}; ///< The per-run Codex token ceiling, when granted.
};

/// One tool definition a turn carries to the model.
export struct tool {
  std::string name_;         ///< `[a-z][a-z0-9_]{0,63}`, unique in the request.
  std::string description_;  ///< What the tool does, for the model.
  std::string input_schema_; ///< The tool's input schema, minified.
};

/// One turn's input, after validation against its grant.
export struct input {
  std::string                vendor_;            ///< "claude" or "codex".
  std::string                model_;             ///< A granted model.
  std::string                effort_;            ///< A granted effort.
  std::optional<std::string> system_;            ///< The author's system text.
  std::string                messages_;          ///< The messages, minified, validated.
  std::vector<tool>          tools_;             ///< The tool definitions.
  std::optional<std::string> response_schema_;   ///< The answer's schema, minified.
  double                     max_budget_usd_{0}; ///< Claude only.
  std::uint64_t              deadline_ms_{0};    ///< The call's deadline.
  std::string                transcript_;        ///< The rendered conversation.
};

/// What the runner reports besides the vendor's result.
export struct run_facts {
  std::optional<std::string> backend_version_{}; ///< The CLI's version line.
  std::uint64_t              latency_ms_{0};     ///< Wall time of the call, launch to end.
  std::string                call_id_{};         ///< A stable id of the call, for its `tool_use` ids.
};

/// The canonical (minified) input schema of `centurion.turn@1`. Its SHA-256 is the descriptor's input digest.
/// @return The schema's canonical text.
export [[nodiscard]] auto input_schema_json() -> std::string_view;
/// The canonical result schema.
/// @return The schema's canonical text.
export [[nodiscard]] auto result_schema_json() -> std::string_view;
/// The canonical schema of the grant limits.
/// @return The schema's canonical text.
export [[nodiscard]] auto limits_schema_json() -> std::string_view;
/// The lowercase SHA-256 of `input_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto input_schema_sha256() -> std::string;
/// The lowercase SHA-256 of `result_schema_json()`.
/// @return Sixty-four lowercase hex digits.
export [[nodiscard]] auto result_schema_sha256() -> std::string;

/// Validates grant limits: vendors, models and efforts by vendor, a budget ceiling when claude is granted (and none for
/// codex alone), the deadline ceiling and an optional Codex token ceiling. No repository, tools or commands.
/// @param text The limits as JSON.
/// @return The limits, or a fixed reason.
export [[nodiscard]] auto validate_limits(std::string_view text) -> std::expected<limits, std::string>;

/// Validates one turn against its grant: the fields, the content blocks and their pairing (every `tool_result` names a
/// `tool_use` of the assistant message just before it, and each of those has exactly one), the tools, a Codex call's
/// schemas against the strict subset, and the transcript's size. It renders the transcript.
/// @param text The input as JSON.
/// @param granted The validated grant.
/// @return The input, or a reason that never repeats the caller's text.
export [[nodiscard]] auto validate_input(std::string_view text, limits const& granted) -> std::expected<input, std::string>;

/// Renders messages into the transcript: each message as a `<message role="…">` element, a `text` block as its text,
/// every other block as one line of canonical JSON in a `<block type="…">` element. An `opaque` block (an anthropic
/// thinking block, ADR-0116 section 4) is left out: it never reaches a CLI vendor.
/// @param messages_json The validated messages array.
/// @return The transcript, or nothing when the messages are not an array of messages.
export [[nodiscard]] auto render_transcript(std::string_view messages_json) -> std::optional<std::string>;

/// The forced reply schema (ADR-0110 section 5), in the strict subset Codex takes: an object whose `answer` is the
/// request's `response_schema` (else a string) or null, and, when the request has tools, whose `tool_calls` is an array
/// of `{name, input}` objects, one `anyOf` branch per tool, or null.
/// @param call The validated input.
/// @return The schema, minified, or nothing when the call needs none (no tools and no response schema).
export [[nodiscard]] auto reply_schema(input const& call) -> std::optional<std::string>;

/// The agent call that runs the turn: no tools, the reply schema, the transcript as the prompt, the author's system text
/// and `turn_note`.
/// @param call The validated input.
/// @return The agent runner's input, version 2.
export [[nodiscard]] auto agent_input(input const& call) -> agent_contract::input;

/// The turn's result from the runner's: content blocks and the stop reason from the forced reply, and one `model_calls`
/// entry. A Claude call that asked for a tool (`blocked`) or a Codex call that ran a command is `vendor_action_used`, a
/// reply with neither an answer nor tool calls, or a tool call without a valid name or input object, `invalid_output`.
/// A tool call naming a tool the turn did not list is still a `tool_use`: the loop answers it. The result never holds the raw
/// stdout.
/// @param call The validated input.
/// @param ran The runner's result.
/// @param facts The runner's version, latency and call id.
/// @return The result as canonical JSON, or why it could not be encoded.
export [[nodiscard]] auto to_result(input const& call, agent_contract::result const& ran, run_facts const& facts)
    -> std::expected<std::string, std::string>;

} // namespace centurion::host::turn_contract
