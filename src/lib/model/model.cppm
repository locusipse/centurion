/**
 * @file
 * @brief Defines provider-neutral model requests, responses, streams, and failures.
 *
 * Provider codecs implement this contract while daemon-owned routing, qualification, and turn supervision consume it
 * without depending on provider-specific wire formats.
 * @see centurion.http
 * @see centurion.model.openai_chat
 */
export module centurion.model;

import centurion.http;
import std;

namespace centurion::model {

/** @brief Provider-neutral failure facts used by retry and failover policy. */
export enum class failure_class {
  authentication,    /**< Credentials are absent, expired, or rejected. */
  permission_denied, /**< Credentials cannot use the requested route. */
  rate_limited,      /**< Capacity is temporarily limited. */
  quota_exhausted,   /**< Account or route quota is exhausted. */
  unavailable,       /**< Provider or model route is temporarily unavailable. */
  model_not_found,   /**< The resolved model is not available on this route. */
  context_exceeded,  /**< The request exceeds the selected context window. */
  safety_refusal,    /**< A provider safety policy rejected the request or output. */
  invalid_request,   /**< The provider rejected the request contract. */
  invalid_response,  /**< The response could not be interpreted safely. */
  transport,         /**< The HTTP exchange failed before a valid provider outcome. */
  cancelled,         /**< Structured cancellation stopped the attempt. */
  deadline_exceeded, /**< The attempt deadline elapsed. */
};

/** @brief Default recovery shape before run-specific budgets and policy are applied. */
export enum class recovery_hint {
  policy_rate_limit,    /**< Compare retry delay with policy, then wait or fail over. */
  retry_then_failover,  /**< Spend bounded same-route retries before failover. */
  failover,             /**< Compile a portable checkpoint and select another route. */
  compact_then_retry,   /**< Reduce context and retry before selecting a larger route. */
  repair_then_failover, /**< Attempt one contract repair before optional failover. */
  stop,                 /**< Do not retry or provider-shop automatically. */
};

/** @brief Classified provider or transport failure with bounded diagnostics. */
export struct failure {
  failure_class                       class_;         /**< Stable provider-neutral class. */
  recovery_hint                       recovery_;      /**< Default recovery shape. */
  long                                http_status_{}; /**< HTTP status, or zero for transport failures. */
  std::string                         provider_type_; /**< Bounded provider error type, when present. */
  std::string                         provider_code_; /**< Bounded provider error code, when present. */
  std::string                         message_;       /**< Bounded diagnostic without raw response data. */
  std::optional<std::chrono::seconds> retry_after_;   /**< Delta-seconds supplied by the provider. */
};

/**
 * @brief Return the default recovery shape for a stable failure class.
 * @param classification Provider-neutral failure class.
 * @return Recovery hint to be constrained by run policy and budgets.
 */
export auto recovery_for(failure_class classification) noexcept -> recovery_hint;

/**
 * @brief Classify an HTTP or in-stream OpenAI-compatible provider error.
 * @param status HTTP response status; use 200 for an error event inside a successful stream.
 * @param headers Response headers used for bounded retry metadata.
 * @param json OpenAI-compatible error object or top-level streaming error object.
 * @return Provider-neutral failure facts; malformed payloads become `invalid_response` unless status is authoritative.
 */
export auto classify_provider_error(long status, std::span<const http::header> headers, std::string_view json) -> failure;

/**
 * @brief Map a generic HTTP transport error into model-attempt failure facts.
 * @param value Classified transport error.
 * @return Provider-neutral model failure.
 */
export auto classify_transport(const http::error& value) -> failure;

} // namespace centurion::model
