/**
 * @file
 * @brief Implements provider-neutral model failure and HTTP-response normalization.
 *
 * The implementation classifies bounded provider responses into stable failures, retry guidance, usage, and model
 * metadata consumed by daemon routing and qualification policy.
 * @see centurion.model
 * @see centurion.http
 */
module centurion.model;

import etc.json;
import centurion.http;
import std;

namespace centurion::model {
namespace {

constexpr std::size_t max_diagnostic_bytes = 4096U;

auto lower(std::string value) -> std::string {
  std::ranges::transform(value, value.begin(),
                         [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
  return value;
}

auto bounded(std::string_view value) -> std::string {
  return std::string(value.substr(0U, max_diagnostic_bytes));
}

auto string_at(etc::json::value doc, std::string_view pointer) -> std::string {
  auto result = doc.at_pointer(pointer);
  if (!result) {
    return {};
  }
  auto sv = result->get<std::string_view>();
  if (!sv) {
    return {};
  }
  return bounded(*sv);
}

auto retry_after(std::span<const http::header> headers) -> std::optional<std::chrono::seconds> {
  for (const auto& header : headers) {
    if (lower(header.name_) != "retry-after") {
      continue;
    }
    auto value = std::string_view(header.value_);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
      value.remove_prefix(1U);
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
      value.remove_suffix(1U);
    }
    std::uint64_t seconds{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), seconds);
    if (error == std::errc{} && end == value.data() + value.size() &&
        seconds <= static_cast<std::uint64_t>(std::chrono::seconds::max().count())) {
      return std::chrono::seconds(seconds);
    }
  }
  return std::nullopt;
}

auto contains(std::string_view value, std::initializer_list<std::string_view> candidates) -> bool {
  return std::ranges::any_of(candidates, [value](std::string_view candidate) { return value == candidate; });
}

auto classify(long status, std::string_view type, std::string_view code) -> failure_class {
  if (contains(code, {"content_policy_violation", "safety_refusal", "moderation_blocked"}) ||
      contains(type, {"safety_error", "content_filter"})) {
    return failure_class::safety_refusal;
  }
  if (contains(code, {"context_length_exceeded", "context_too_large", "prompt_too_long", "max_tokens_exceeded"})) {
    return failure_class::context_exceeded;
  }
  if (contains(code, {"insufficient_quota", "quota_exceeded", "billing_hard_limit_reached"})) {
    return failure_class::quota_exhausted;
  }
  if (contains(code, {"rate_limit", "rate_limited", "rate_limit_exceeded"}) || type == "rate_limit_error" || status == 429L) {
    return failure_class::rate_limited;
  }
  if (code == "model_not_found" || status == 404L) {
    return failure_class::model_not_found;
  }
  if (code == "invalid_api_key" || type == "authentication_error" || status == 401L) {
    return failure_class::authentication;
  }
  if (type == "permission_error" || status == 403L) {
    return failure_class::permission_denied;
  }
  if (status >= 500L) {
    return failure_class::unavailable;
  }
  if (status == 408L) {
    return failure_class::deadline_exceeded;
  }
  if (status >= 400L) {
    return failure_class::invalid_request;
  }
  return failure_class::invalid_response;
}

} // namespace

auto recovery_for(failure_class classification) noexcept -> recovery_hint {
  switch (classification) {
  case failure_class::rate_limited:
    return recovery_hint::policy_rate_limit;
  case failure_class::quota_exhausted:
  case failure_class::model_not_found:
    return recovery_hint::failover;
  case failure_class::unavailable:
  case failure_class::transport:
  case failure_class::deadline_exceeded:
    return recovery_hint::retry_then_failover;
  case failure_class::context_exceeded:
    return recovery_hint::compact_then_retry;
  case failure_class::invalid_response:
    return recovery_hint::repair_then_failover;
  case failure_class::authentication:
  case failure_class::permission_denied:
  case failure_class::safety_refusal:
  case failure_class::invalid_request:
  case failure_class::cancelled:
    return recovery_hint::stop;
  }
  std::unreachable();
}

auto classify_provider_error(long status, std::span<const http::header> headers, std::string_view json) -> failure {
  auto doc_result = etc::json::document::parse(json);
  auto type       = std::string{};
  auto code       = std::string{};
  auto message    = std::string{};
  if (doc_result) {
    auto root = doc_result->root();
    type    = string_at(root, "/error/type");
    code    = string_at(root, "/error/code");
    message = string_at(root, "/error/message");
    if (type.empty()) {
      type = string_at(root, "/type");
    }
    if (code.empty()) {
      code = string_at(root, "/code");
    }
    if (message.empty()) {
      message = string_at(root, "/message");
    }
  }
  type = lower(std::move(type));
  code = lower(std::move(code));

  const auto classification = !doc_result && status < 400L ? failure_class::invalid_response : classify(status, type, code);
  if (message.empty()) {
    message = !doc_result ? "Provider returned malformed error JSON" : "Provider request failed";
  }
  return failure{
      .class_         = classification,
      .recovery_      = recovery_for(classification),
      .http_status_   = status,
      .provider_type_ = std::move(type),
      .provider_code_ = std::move(code),
      .message_       = std::move(message),
      .retry_after_   = retry_after(headers),
  };
}

auto classify_transport(const http::error& value) -> failure {
  auto classification = failure_class::transport;
  switch (value.code_) {
  case http::error_code::cancelled:
    classification = failure_class::cancelled;
    break;
  case http::error_code::deadline_exceeded:
    classification = failure_class::deadline_exceeded;
    break;
  case http::error_code::invalid_request:
    classification = failure_class::invalid_request;
    break;
  case http::error_code::response_too_large:
    classification = failure_class::invalid_response;
    break;
  case http::error_code::transport:
    classification = failure_class::transport;
    break;
  }
  return failure{
      .class_         = classification,
      .recovery_      = recovery_for(classification),
      .http_status_   = 0L,
      .provider_type_ = {},
      .provider_code_ = {},
      .message_       = bounded(value.message_),
      .retry_after_   = std::nullopt,
  };
}

} // namespace centurion::model
