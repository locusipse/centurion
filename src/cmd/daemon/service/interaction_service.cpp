#include "interaction_service.hpp"

#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

import centurion.crypto;
import centurion.store;
import etc.json;

namespace centurion::service {
namespace {

constexpr auto default_page_size    = std::uint32_t{50};
constexpr auto maximum_page_size    = std::uint32_t{100};
constexpr auto maximum_answer_bytes = std::size_t{16U * 1024U};

constexpr auto is_lower_hex(char value) noexcept -> bool {
  return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
}

constexpr auto is_uuid_v7(std::string_view value) noexcept -> bool {
  if (value.size() != 36U || value[8] != '-' || value[13] != '-' || value[14] != '7' || value[18] != '-' ||
      (value[19] != '8' && value[19] != '9' && value[19] != 'a' && value[19] != 'b') || value[23] != '-')
    return false;
  for (std::size_t index = 0; index < value.size(); ++index)
    if (index != 8U && index != 13U && index != 18U && index != 23U && !is_lower_hex(value[index]))
      return false;
  return true;
}

auto valid_utf8(std::string_view value) noexcept -> bool {
  std::size_t index{};
  while (index < value.size()) {
    const auto    lead = static_cast<unsigned char>(value[index]);
    std::size_t   width{};
    std::uint32_t codepoint{};
    if (lead <= 0x7fU) {
      width     = 1U;
      codepoint = lead;
    } else if (lead >= 0xc2U && lead <= 0xdfU) {
      width     = 2U;
      codepoint = lead & 0x1fU;
    } else if (lead >= 0xe0U && lead <= 0xefU) {
      width     = 3U;
      codepoint = lead & 0x0fU;
    } else if (lead >= 0xf0U && lead <= 0xf4U) {
      width     = 4U;
      codepoint = lead & 0x07U;
    } else {
      return false;
    }
    if (index + width > value.size())
      return false;
    for (std::size_t offset = 1U; offset < width; ++offset) {
      const auto continuation = static_cast<unsigned char>(value[index + offset]);
      if ((continuation & 0xc0U) != 0x80U)
        return false;
      codepoint = (codepoint << 6U) | (continuation & 0x3fU);
    }
    if ((width == 2U && codepoint < 0x80U) || (width == 3U && codepoint < 0x800U) || (width == 4U && codepoint < 0x10000U) ||
        codepoint > 0x10ffffU || (codepoint >= 0xd800U && codepoint <= 0xdfffU))
      return false;
    index += width;
  }
  return true;
}

auto json_string(std::string_view value) -> std::string {
  std::string result;
  result.reserve(value.size() + 2U);
  result.push_back('"');
  constexpr char hex[] = "0123456789abcdef";
  for (const auto character : value) {
    const auto byte = static_cast<unsigned char>(character);
    switch (character) {
    case '"':
      result += "\\\"";
      break;
    case '\\':
      result += "\\\\";
      break;
    case '\b':
      result += "\\b";
      break;
    case '\f':
      result += "\\f";
      break;
    case '\n':
      result += "\\n";
      break;
    case '\r':
      result += "\\r";
      break;
    case '\t':
      result += "\\t";
      break;
    default:
      if (byte < 0x20U) {
        result += "\\u00";
        result.push_back(hex[byte >> 4U]);
        result.push_back(hex[byte & 0x0fU]);
      } else {
        result.push_back(character);
      }
    }
  }
  result.push_back('"');
  return result;
}

auto service_error(store::error failure) -> error {
  switch (failure.code()) {
  case store::error_code::invalid_configuration:
  case store::error_code::invalid_data:
    return {error_code::invalid_argument, std::string(failure.message())};
  case store::error_code::not_found:
    return {error_code::not_found, std::string(failure.message())};
  case store::error_code::already_exists:
    return {error_code::already_exists, std::string(failure.message())};
  case store::error_code::conflict:
    return {error_code::conflict, std::string(failure.message())};
  case store::error_code::invalid_state:
    return {error_code::failed_precondition, std::string(failure.message())};
  case store::error_code::sqlite:
  case store::error_code::io:
  case store::error_code::invalid_migration:
  case store::error_code::sequence_gap:
  case store::error_code::checksum_mismatch:
  case store::error_code::missing_migration:
  case store::error_code::dirty_migration:
  case store::error_code::closed:
    return {error_code::internal, std::string(failure.message())};
  }
  std::unreachable();
}

auto status_from_wire(int value) -> std::expected<store::interaction_status, error> {
  switch (value) {
  case ::centurion::v1::INTERACTION_STATUS_PENDING:
    return store::interaction_status::pending;
  case ::centurion::v1::INTERACTION_STATUS_ANSWERED:
    return store::interaction_status::answered;
  case ::centurion::v1::INTERACTION_STATUS_EXPIRED:
    return store::interaction_status::expired;
  case ::centurion::v1::INTERACTION_STATUS_CANCELLED:
    return store::interaction_status::cancelled;
  default:
    return std::unexpected(error(error_code::invalid_argument, "statuses contains an unspecified or unknown value"));
  }
}

auto status_tag(store::interaction_status value) noexcept -> char {
  switch (value) {
  case store::interaction_status::pending:
    return 'p';
  case store::interaction_status::answered:
    return 'a';
  case store::interaction_status::expired:
    return 'e';
  case store::interaction_status::cancelled:
    return 'c';
  }
  std::unreachable();
}

auto normalized_status(const list_interactions_request& request) -> std::expected<store::interaction_status, error> {
  if (request.statuses().empty())
    return store::interaction_status::pending;
  auto result = status_from_wire(request.statuses(0));
  if (!result)
    return result;
  for (int index = 1; index < request.statuses_size(); ++index) {
    auto next = status_from_wire(request.statuses(index));
    if (!next)
      return next;
    if (*next != *result)
      return std::unexpected(error(error_code::invalid_argument, "one interaction status filter is supported"));
  }
  return result;
}

auto cursor_token(std::string_view console, store::interaction_status status, const store::interaction_summary& value)
    -> std::string {
  const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(value.requested_at_.time_since_epoch()).count();
  return std::format("ix1.{}.{}.{}.{}", console, status_tag(status), milliseconds, value.id_);
}

auto parse_cursor(std::string_view token, std::string_view console, store::interaction_status status)
    -> std::expected<std::optional<store::interaction_cursor>, error> {
  if (token.empty())
    return std::optional<store::interaction_cursor>{};
  constexpr std::string_view prefix = "ix1.";
  if (!token.starts_with(prefix))
    return std::unexpected(error(error_code::invalid_argument, "interaction page token is invalid"));
  token.remove_prefix(prefix.size());
  std::array<std::string_view, 4> parts;
  for (std::size_t index = 0; index < parts.size() - 1U; ++index) {
    const auto split = token.find('.');
    if (split == std::string_view::npos)
      return std::unexpected(error(error_code::invalid_argument, "interaction page token is invalid"));
    parts[index] = token.substr(0, split);
    token.remove_prefix(split + 1U);
  }
  parts.back() = token;
  if (parts[0] != console || parts[1].size() != 1U || parts[1][0] != status_tag(status) || !is_uuid_v7(parts[3]))
    return std::unexpected(error(error_code::invalid_argument, "interaction page token does not match this query"));
  std::int64_t milliseconds{};
  const auto [end, code] = std::from_chars(parts[2].data(), parts[2].data() + parts[2].size(), milliseconds);
  if (code != std::errc{} || end != parts[2].data() + parts[2].size())
    return std::unexpected(error(error_code::invalid_argument, "interaction page token is invalid"));
  return std::optional{store::interaction_cursor{.requested_at_ = store::timestamp(std::chrono::milliseconds(milliseconds)),
                                                 .id_           = std::string(parts[3])}};
}

auto protobuf_timestamp(store::timestamp value) -> ::google::protobuf::Timestamp {
  const auto                    seconds     = std::chrono::floor<std::chrono::seconds>(value);
  const auto                    nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(value - seconds);
  ::google::protobuf::Timestamp result;
  result.set_seconds(seconds.time_since_epoch().count());
  result.set_nanos(static_cast<std::int32_t>(nanoseconds.count()));
  return result;
}

auto protobuf_interaction(const store::interaction& value) -> std::expected<::centurion::v1::Interaction, error> {
  if (value.interaction_version_ > std::numeric_limits<std::uint32_t>::max())
    return std::unexpected(error(error_code::internal, "stored interaction version exceeds the wire bound"));
  ::centurion::v1::Interaction result;
  result.set_id(value.id_);
  result.set_run_id(value.run_id_);
  result.set_interaction_version(static_cast<std::uint32_t>(value.interaction_version_));
  switch (value.type_) {
  case store::interaction_type::question:
    result.set_type(::centurion::v1::INTERACTION_TYPE_QUESTION);
    break;
  case store::interaction_type::approval:
    result.set_type(::centurion::v1::INTERACTION_TYPE_APPROVAL);
    break;
  case store::interaction_type::choice:
    result.set_type(::centurion::v1::INTERACTION_TYPE_CHOICE);
    break;
  }
  switch (value.status_) {
  case store::interaction_status::pending:
    result.set_status(::centurion::v1::INTERACTION_STATUS_PENDING);
    break;
  case store::interaction_status::answered:
    result.set_status(::centurion::v1::INTERACTION_STATUS_ANSWERED);
    break;
  case store::interaction_status::expired:
    result.set_status(::centurion::v1::INTERACTION_STATUS_EXPIRED);
    break;
  case store::interaction_status::cancelled:
    result.set_status(::centurion::v1::INTERACTION_STATUS_CANCELLED);
    break;
  }
  result.set_prompt(value.prompt_);
  if (value.options_json_) {
    auto doc = etc::json::document::parse(*value.options_json_);
    if (!doc)
      return std::unexpected(error(error_code::internal, "stored interaction options are invalid"));
    auto arr = doc->root().get_array();
    if (!arr)
      return std::unexpected(error(error_code::internal, "stored interaction options are invalid"));
    for (const auto element : *arr) {
      auto text = element.get<std::string_view>();
      if (!text)
        return std::unexpected(error(error_code::internal, "stored interaction option is invalid"));
      result.add_options(*text);
    }
  }
  if (value.response_json_) {
    auto doc = etc::json::document::parse(*value.response_json_);
    if (!doc)
      return std::unexpected(error(error_code::internal, "stored interaction response is invalid"));
    auto response = doc->root().get<std::string_view>();
    if (!response)
      return std::unexpected(error(error_code::internal, "stored interaction response is invalid"));
    result.set_response(*response);
  }
  result.set_requested_event_sequence(value.requested_event_sequence_);
  if (value.terminal_event_sequence_)
    result.set_terminal_event_sequence(*value.terminal_event_sequence_);
  *result.mutable_requested_at() = protobuf_timestamp(value.requested_at_);
  if (value.resolved_at_)
    *result.mutable_resolved_at() = protobuf_timestamp(*value.resolved_at_);
  if (value.expires_at_)
    *result.mutable_expires_at() = protobuf_timestamp(*value.expires_at_);
  return result;
}

auto protobuf_interaction(const store::interaction_summary& value) -> std::expected<::centurion::v1::Interaction, error> {
  return protobuf_interaction({.id_                       = value.id_,
                               .run_id_                   = value.run_id_,
                               .command_key_              = {},
                               .activity_id_              = std::nullopt,
                               .session_id_               = std::nullopt,
                               .interaction_version_      = value.interaction_version_,
                               .type_                     = value.type_,
                               .status_                   = value.status_,
                               .prompt_                   = value.prompt_,
                               .options_json_             = value.options_json_,
                               .spec_json_                = {},
                               .spec_sha256_              = {},
                               .response_json_            = value.response_json_,
                               .response_sha256_          = std::nullopt,
                               .requested_event_sequence_ = value.requested_event_sequence_,
                               .terminal_event_sequence_  = value.terminal_event_sequence_,
                               .requested_at_             = value.requested_at_,
                               .resolved_at_              = value.resolved_at_,
                               .expires_at_               = value.expires_at_});
}

auto canonical_component(std::string_view value) -> std::string {
  return std::format("{}:{}", value.size(), value);
}

} // namespace

interaction_service::interaction_service(store::interaction_repository& repository, store::console_repository& consoles,
                                         clock_source clock, interaction_release_signal release_signal)
    : _repository(std::addressof(repository)), _consoles(std::addressof(consoles)), _clock(std::move(clock)),
      _release_signal(std::move(release_signal)) {
  if (!_clock)
    _clock = [] { return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()); };
}

auto interaction_service::list(const list_interactions_request& request, std::string_view principal) const
    -> std::expected<list_interactions_response, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::invalid_argument, "authenticated principal is required"));
  if (!is_uuid_v7(request.console_session_id()))
    return std::unexpected(error(error_code::invalid_argument, "console_session_id must be a canonical UUIDv7 value"));
  auto console = _consoles->session(principal, request.console_session_id());
  if (!console)
    return std::unexpected(service_error(std::move(console.error())));
  if (!*console)
    return std::unexpected(error(error_code::not_found, "console session does not exist"));
  const auto page_size = request.page().page_size() == 0U ? default_page_size : request.page().page_size();
  if (page_size > maximum_page_size)
    return std::unexpected(error(error_code::resource_exhausted, "page_size exceeds the maximum"));
  auto status = normalized_status(request);
  if (!status)
    return std::unexpected(std::move(status.error()));
  auto cursor = parse_cursor(request.page().page_token(), request.console_session_id(), *status);
  if (!cursor)
    return std::unexpected(std::move(cursor.error()));
  auto page = _repository->page({.principal_          = std::string(principal),
                                 .console_session_id_ = request.console_session_id(),
                                 .status_             = *status,
                                 .after_              = std::move(*cursor),
                                 .limit_              = static_cast<std::size_t>(page_size) + 1U});
  if (!page)
    return std::unexpected(service_error(std::move(page.error())));
  const auto has_more = page->size() > page_size;
  if (has_more)
    page->pop_back();
  list_interactions_response response;
  for (const auto& summary : *page) {
    auto converted = protobuf_interaction(summary);
    if (!converted)
      return std::unexpected(std::move(converted.error()));
    *response.add_interactions() = std::move(*converted);
  }
  if (has_more && !page->empty())
    response.mutable_page()->set_next_page_token(cursor_token(request.console_session_id(), *status, page->back()));
  return response;
}

auto interaction_service::answer(const answer_interaction_request& request, std::string_view principal)
    -> std::expected<answer_interaction_response, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::invalid_argument, "authenticated principal is required"));
  if (!is_uuid_v7(request.request_id()) || !is_uuid_v7(request.console_session_id()) || !is_uuid_v7(request.interaction_id()))
    return std::unexpected(error(error_code::invalid_argument,
                                 "request_id, console_session_id, and interaction_id must be canonical UUIDv7 values"));
  if (request.answer().size() > maximum_answer_bytes)
    return std::unexpected(error(error_code::resource_exhausted, "answer exceeds the maximum size"));
  if (request.answer().empty() || !valid_utf8(request.answer()))
    return std::unexpected(error(error_code::invalid_argument, "answer must be non-empty valid UTF-8"));
  const auto response_json = json_string(request.answer());
  if (response_json.size() > maximum_answer_bytes)
    return std::unexpected(error(error_code::resource_exhausted, "encoded answer exceeds the maximum size"));
  auto semantic = canonical_component(request.console_session_id()) + canonical_component(request.interaction_id()) +
                  canonical_component(request.answer()) + (request.has_expected_run_sequence() ? "1" : "0") +
                  std::to_string(request.expected_run_sequence());
  static crypto::uuid_v7_source identifiers;
  auto result = _repository->answer({.console_session_id_    = request.console_session_id(),
                                     .interaction_id_        = request.interaction_id(),
                                     .response_json_         = response_json,
                                     .response_sha256_       = crypto::sha256_hex(response_json),
                                     .expected_run_sequence_ = request.has_expected_run_sequence()
                                                                   ? std::optional{request.expected_run_sequence()}
                                                                   : std::nullopt,
                                     .event_id_              = identifiers(),
                                     .correlation_id_        = request.request_id(),
                                     .answered_at_           = _clock(),
                                     .rpc_request_           = {.principal_      = std::string(principal),
                                                                .request_id_     = request.request_id(),
                                                                .api_version_    = "centurion.v1",
                                                                .service_        = "centurion.v1.InteractionService",
                                                                .method_         = "AnswerInteraction",
                                                                .request_sha256_ = crypto::sha256_hex(semantic)}});
  if (!result)
    return std::unexpected(service_error(std::move(result.error())));
  auto converted = protobuf_interaction(result->value_);
  if (!converted)
    return std::unexpected(std::move(converted.error()));
  answer_interaction_response response;
  *response.mutable_result()->mutable_interaction() = std::move(*converted);
  response.mutable_result()->set_run_event_sequence(result->run_event_sequence_);
  response.mutable_result()->set_run_released(result->released_);
  response.mutable_result()->set_replayed(result->replayed_);
  response.mutable_result()->set_achieved_state(result->achieved_state_);
  if (_release_signal)
    _release_signal(result->value_.run_id_, result->run_event_sequence_);
  return response;
}

} // namespace centurion::service
