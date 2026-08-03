/**
 * @file
 * @brief Defines bounded Server-Sent Events decoding primitives.
 *
 * The parser accepts incremental byte chunks and emits typed events with deterministic limit and syntax failures for
 * HTTP streaming consumers such as the OpenAI-compatible chat codec.
 * @see centurion.http
 * @see centurion.model.openai_chat
 */
export module centurion.http.sse;

import std;

namespace centurion::http::sse {

/** @brief Resource limits for incremental server-sent event framing. */
export struct limits {
  std::size_t max_line_bytes_{64U * 1024U};    /**< Maximum bytes before one line ending. */
  std::size_t max_event_bytes_{1024U * 1024U}; /**< Maximum accumulated recognized event fields. */
};

/** @brief Stable failure classification for bounded SSE framing. */
export enum class error_code {
  invalid_limits,  /**< A configured parser limit is zero. */
  line_too_large,  /**< One unterminated line exceeded its byte limit. */
  event_too_large, /**< Recognized fields exceeded the per-event byte limit. */
  finished,        /**< Bytes were submitted after end-of-stream finalization. */
};

/** @brief Classified SSE framing failure. */
export struct error {
  error_code  code_;    /**< Stable framing classification. */
  std::string message_; /**< Diagnostic without event payload contents. */
};

/** @brief One server-sent event dispatched by a terminating blank line. */
export struct event {
  std::string type_;          /**< Explicit event type or `message`. */
  std::string data_;          /**< Joined data fields without their final newline. */
  std::string last_event_id_; /**< Most recently accepted event identifier. */
};

/** @brief Incremental bounded parser for UTF-8 `text/event-stream` bytes. */
export class parser {
  limits               _limits;
  std::string          _line;
  std::string          _data;
  std::string          _event_type;
  std::string          _last_event_id;
  std::string          _bom_probe;
  std::optional<error> _failure;
  bool                 _pending_cr{};
  bool                 _started{};
  bool                 _finished{};

  auto fail(error_code code, std::string message) -> std::unexpected<error>;
  auto append_byte(char byte, std::vector<event>& events) -> bool;
  auto process_line(std::vector<event>& events) -> bool;
  auto append_data(std::string_view value) -> bool;
  auto event_size(std::size_t data_size, std::size_t type_size, std::size_t id_size) const -> bool;

public:
  /**
   * @brief Construct an empty incremental parser.
   * @param configured_limits Line and event byte limits.
   */
  explicit parser(limits configured_limits = {});

  /**
   * @brief Consume an arbitrary fragment of one event stream.
   * @param bytes UTF-8 stream bytes; fragments need not align to lines or code points.
   * @return Zero or more fully dispatched events, or a sticky resource-limit failure.
   */
  auto push(std::string_view bytes) -> std::expected<std::vector<event>, error>;

  /**
   * @brief End parsing and discard any event lacking a terminating blank line.
   * @return Events completed by a terminal CR line ending, or the parser's prior sticky failure.
   */
  auto finish() -> std::expected<std::vector<event>, error>;
};

} // namespace centurion::http::sse
