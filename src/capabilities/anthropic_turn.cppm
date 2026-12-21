/// @file
/// @brief The `anthropic` vendor of `turn.call`: one model turn over the Messages API.
///
/// The turn's content blocks become one streamed `POST /v1/messages`; the server-sent events are assembled into the
/// reply, which becomes the turn result of `centurion.turn@1`. Failures are values: every end of a turn is a result,
/// and only a refusal of the call itself is an error. The API key is held here and sent only as `x-api-key`; it never
/// appears in a result, a log line or an error message.
export module centurion.capabilities.anthropic_turn;

import std;
import centurion.engine.async;
import centurion.capabilities.https;
import centurion.capabilities.session_stdout;
import centurion.capabilities.turn_contract;

export namespace centurion::capabilities::anthropic_turn {

/// The `anthropic-version` sent, and the result's `backend_version`.
constexpr auto api_version = std::string_view{"2026-10-21"};

/// The API's address; a setting may replace it only with a loopback `http://` server, for tests.
constexpr auto default_base_url = std::string_view{"https://api.anthropic.com"};

/// The `max_tokens` of every request.
constexpr auto max_tokens = std::uint64_t{64'000};

/// The most retries of one turn, each before its first event.
constexpr auto max_retries = 2;

/// The vendor's settings, fixed when the daemon starts.
struct settings {
  std::optional<std::string> api_key_{};                  ///< `ANTHROPIC_API_KEY`; never logged or recorded.
  std::string                base_url_{default_base_url}; ///< The API, or a loopback `http://` server.
  std::optional<std::string> ca_bundle_{};                ///< A CA bundle file instead of the system's trust store.
  std::chrono::milliseconds  stall_{120'000};             ///< Longest wait for any event.
  std::chrono::milliseconds  backoff_{1'000};             ///< First retry's wait when the API names none; doubles.
};

/// Whether @p url may be the base URL: the API's own, or a loopback `http://` server.
/// @param url A base URL with no trailing slash.
/// @return `true` when it is allowed.
[[nodiscard]] auto base_url_allowed(std::string_view url) -> bool;

/// One model's list prices in US dollars per million tokens, as Anthropic's pricing page gave them on `as_of_`.
struct price {
  std::string_view model_;         ///< Exact API model ID.
  double           input_{};       ///< Input tokens.
  double           output_{};      ///< Output tokens, thinking included.
  double           cache_write_{}; ///< Tokens written to the five-minute cache.
  double           cache_read_{};  ///< Tokens read from the cache.
  std::string_view as_of_;         ///< The date the rates were taken.
};

/// The pinned price of @p model.
/// @param model An exact API model ID.
/// @return Its price, or nothing for a model the table lacks (billed `api_unpriced`).
[[nodiscard]] auto price_of(std::string_view model) -> std::optional<price>;

/// Token counts the API reports.
struct usage {
  std::uint64_t input_tokens_{};       ///< Uncached input tokens.
  std::uint64_t output_tokens_{};      ///< Output tokens.
  std::uint64_t cache_write_tokens_{}; ///< `cache_creation_input_tokens`.
  std::uint64_t cache_read_tokens_{};  ///< `cache_read_input_tokens`.
};

/// The dollars @p counts cost at @p rates.
/// @param rates A model's price.
/// @param counts Token counts.
/// @return The cost in US dollars.
[[nodiscard]] auto cost_usd(price const& rates, usage const& counts) -> double;

/// The JSON body of the turn's request.
/// @param call A validated `anthropic` turn.
/// @return The body, or why it could not be built.
[[nodiscard]] auto request_body(turn_contract::input const& call) -> std::expected<std::string, std::string>;

/// Splits a server-sent event stream into events, across chunk boundaries.
class event_stream {
  std::string _buffer;
  std::string _event;
  std::string _data;
  bool        _overflow{};

public:
  /// One event.
  struct event {
    std::string name_; ///< The `event:` field, or `message`.
    std::string data_; ///< The `data:` lines, joined by newlines.
  };

  /// Feeds @p chunk and returns the events it completes.
  /// @param chunk The next bytes of the body.
  /// @return The complete events, in order; an event over 8 MiB ends the stream (see `overflowed`).
  auto feed(std::string_view chunk) -> std::vector<event>;

  /// Whether an event passed 8 MiB.
  /// @return `true` once one has.
  [[nodiscard]] auto overflowed() const -> bool {
    return _overflow;
  }
};

/// The reply as its events arrive.
class message {
  struct block {
    std::string type_;
    std::string text_;      // text, or a thinking block's thinking
    std::string signature_; // a thinking block's signature
    std::string input_;     // a tool_use block's streamed input JSON
    std::string id_;
    std::string name_;
    std::string raw_; // a redacted_thinking block, as it came
  };

  std::vector<block>         _blocks;
  std::optional<std::size_t> _open;
  std::string                _id;
  std::string                _model;
  usage                      _usage;
  std::uint64_t              _streamed_bytes{};
  bool                       _started{};
  bool                       _stopped{};
  bool                       _final_usage{};
  std::optional<std::string> _stop_reason;
  std::optional<std::string> _stop_category;
  std::optional<std::string> _error_type;

public:
  /// Applies one event.
  /// @param name The event's name.
  /// @param data The event's JSON.
  /// @return Nothing, or a description of a stream that breaks the protocol.
  auto apply(std::string_view name, std::string_view data) -> std::expected<void, std::string>;

  /// Whether `message_start` arrived.
  /// @return True after `message_start`.
  [[nodiscard]] auto started() const -> bool {
    return _started;
  }
  /// Whether `message_stop` arrived.
  /// @return True after `message_stop`.
  [[nodiscard]] auto stopped() const -> bool {
    return _stopped;
  }
  /// The API's message id.
  /// @return The id, empty before `message_start`.
  [[nodiscard]] auto id() const -> std::string const& {
    return _id;
  }
  /// The model that served the turn.
  /// @return The model's id.
  [[nodiscard]] auto model() const -> std::string const& {
    return _model;
  }
  /// The reported usage; output tokens are final once `message_delta` carried them.
  /// @return The usage so far.
  [[nodiscard]] auto counts() const -> usage const& {
    return _usage;
  }
  /// The output tokens so far: the reported count once final, else an estimate from the streamed bytes.
  /// @return The count or the estimate.
  [[nodiscard]] auto output_tokens_so_far() const -> std::uint64_t;
  /// The stop reason, once `message_delta` carried it.
  /// @return The stop reason, or none yet.
  [[nodiscard]] auto stop_reason() const -> std::optional<std::string> const& {
    return _stop_reason;
  }
  /// `stop_details.category` of a refusal.
  /// @return The category, or none.
  [[nodiscard]] auto stop_category() const -> std::optional<std::string> const& {
    return _stop_category;
  }
  /// The type of an `error` event's error.
  /// @return The error's type, or none.
  [[nodiscard]] auto error_type() const -> std::optional<std::string> const& {
    return _error_type;
  }
  /// The type of the block being written, if one is open.
  /// @return The block's type, or none between blocks.
  [[nodiscard]] auto open_block_type() const -> std::optional<std::string>;
  /// What the reply shows so far, for the progress row: the last 4 KiB of its text blocks, never
  /// a thinking block's; each tool use asked for, with its input's target fields once the block has closed; the usage.
  /// @return The live view.
  [[nodiscard]] auto live() const -> session_stdout::live_progress;

  /// The reply's content blocks in the turn's block format: `text`, `tool_use` with the API's ids, and `opaque` for
  /// thinking blocks, in their order.
  /// @return The blocks as a JSON array.
  [[nodiscard]] auto content_json() const -> std::string;
  /// The concatenated text of the text blocks.
  /// @return The text, empty when the reply has none.
  [[nodiscard]] auto text() const -> std::string;
};

/// What the progress row shows of a running turn.
struct progress {
  std::uint64_t                         output_tokens_{}; ///< Output tokens so far (an estimate until final).
  std::string                           block_type_;      ///< The block being written, or empty.
  std::chrono::system_clock::time_point last_event_{};    ///< When the last event arrived.
  session_stdout::live_progress         live_{};          ///< The text, tool uses and usage so far.
};

/// Receives progress, at most once a second, on the HTTPS driver's thread; it must not block.
using progress_sink = std::function<void(progress const&)>;

/// What the capability knows besides the turn.
struct turn_facts {
  std::chrono::steady_clock::time_point deadline_; ///< The smaller of the turn's deadline and the scope's.
  std::string                           call_id_;  ///< The call's short id, for logs.
};

/// Runs one turn and returns its result, `centurion.turn@1`'s JSON. Never retries once an event has arrived.
/// @param call A validated `anthropic` turn.
/// @param with The vendor's settings.
/// @param on The HTTPS driver.
/// @param facts The deadline and the call's id.
/// @param on_progress Receives progress while the turn streams; may be empty.
/// @return The result JSON.
[[nodiscard]] auto run(turn_contract::input call, settings with, https::driver& on, turn_facts facts, progress_sink on_progress)
    -> engine::async::task<std::string>;

} // namespace centurion::capabilities::anthropic_turn
