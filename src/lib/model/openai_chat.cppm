/**
 * @file
 * @brief Defines the OpenAI-compatible chat request and streaming codec API.
 *
 * The module bridges provider-neutral model messages with bounded OpenAI JSON and SSE representations while leaving
 * routing, retries, and durable tool semantics to daemon-owned policy.
 * @see centurion.model
 * @see centurion.http.sse
 */
export module centurion.model.openai_chat;

import centurion.http.sse;
import centurion.model;
import std;

namespace centurion::model::openai_chat {

/** @brief Resource limits for one normalized chat-completion stream. */
export struct decode_limits {
  std::size_t max_content_bytes_{4U * 1024U * 1024U};   /**< Maximum accepted assistant content. */
  std::size_t max_reasoning_bytes_{4U * 1024U * 1024U}; /**< Maximum retained reasoning summary content. */
  std::size_t max_tool_argument_bytes_{1024U * 1024U};  /**< Maximum arguments for one tool call. */
  std::size_t max_tool_calls_{128U};                    /**< Maximum tool calls in one response. */
};

/** @brief Provider-neutral terminal reason for an OpenAI-compatible chat turn. */
export enum class finish_reason {
  stop,           /**< The assistant completed normally. */
  tool_calls,     /**< The assistant requested one or more tools. */
  length,         /**< An output limit truncated the response. */
  safety_refusal, /**< Provider content policy stopped the response. */
};

/** @brief One fully reconstructed function call. */
export struct tool_call {
  std::size_t index_;          /**< Provider ordering index. */
  std::string id_;             /**< Stable call identifier. */
  std::string name_;           /**< Function name. */
  std::string arguments_json_; /**< Complete validated JSON object arguments. */
};

/** @brief Optional token usage reported by a terminal stream chunk. */
export struct usage {
  std::optional<std::uint64_t> input_tokens_;  /**< Prompt/input token count. */
  std::optional<std::uint64_t> output_tokens_; /**< Completion/output token count. */
  std::optional<std::uint64_t> cached_tokens_; /**< Cached input token count. */
  std::optional<std::uint64_t> total_tokens_;  /**< Total token count. */
};

/** @brief Complete normalized result of one chat-completion stream. */
export struct response {
  std::string            provider_request_id_; /**< Provider or proxy request identifier. */
  std::string            model_;               /**< Concrete model reported by the stream. */
  std::string            content_;             /**< Accepted assistant text. */
  std::string            reasoning_summary_;   /**< Adapter-labelled summary excluded from portable checkpoints. */
  std::vector<tool_call> tool_calls_;          /**< Validated calls in provider index order. */
  finish_reason          finish_reason_;       /**< Normalized terminal reason. */
  usage                  usage_;               /**< Optional token accounting. */
};

/** @brief Stable streamed-response decoding failure. */
export enum class decode_error_code {
  malformed_json,     /**< An SSE data event was not valid JSON. */
  invalid_shape,      /**< JSON violated the selected endpoint adapter contract. */
  response_too_large, /**< Accumulated content, reasoning, or tools exceeded a limit. */
  incomplete_stream,  /**< Clean HTTP EOF arrived without required stream termination. */
  provider_failure,   /**< An in-stream provider error was classified. */
};

/** @brief Classified chat stream decoding failure without raw response content. */
export struct decode_error {
  decode_error_code      code_;             /**< Stable decoder classification. */
  std::string            message_;          /**< Bounded payload-free diagnostic. */
  std::optional<failure> provider_failure_; /**< Provider-neutral error facts when supplied in-stream. */
};

/** @brief Stateful normalizer for OpenAI-compatible chat-completion SSE events. */
export class decoder {
  struct state;
  std::unique_ptr<state> _state;

public:
  /**
   * @brief Construct an empty chat stream decoder.
   * @param limits Accumulation and tool-call bounds.
   * @throws std::invalid_argument When any limit is zero.
   */
  explicit decoder(decode_limits limits = {});

  /** @brief Destroy decoder state. */
  ~decoder();

  /**
   * @brief Move a decoder and its partially accumulated response.
   * @param other Decoder whose state transfers.
   */
  decoder(decoder&& other) noexcept;

  /**
   * @brief Replace this decoder with another decoder state.
   * @param other Decoder whose state transfers.
   * @return This decoder after replacement.
   */
  auto operator=(decoder&& other) noexcept -> decoder&;

  /** @brief Decoders cannot be copied. */
  decoder(const decoder&) = delete;

  /** @brief Decoders cannot be copy-assigned. */
  auto operator=(const decoder&) -> decoder& = delete;

  /**
   * @brief Consume one fully framed SSE event.
   * @param value Event from `centurion.http.sse`.
   * @return Success or a sticky decoding/provider failure.
   */
  auto push(const http::sse::event& value) -> std::expected<void, decode_error>;

  /**
   * @brief Finalize after clean HTTP end-of-stream.
   * @return Complete normalized response, or a sticky/incomplete-stream failure.
   */
  auto finish() -> std::expected<response, decode_error>;
};

} // namespace centurion::model::openai_chat
