#include "interaction_service.hpp"

#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <simdjson.h>
#include <string>
#include <utility>
#include <vector>

import centurion.identity;
import centurion.store;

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

constexpr auto sha256_constants = std::array{
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};

auto sha256(std::string_view input) -> std::string {
  std::vector<std::uint8_t> bytes(input.begin(), input.end());
  const auto                bit_length = static_cast<std::uint64_t>(bytes.size()) * 8U;
  bytes.push_back(0x80U);
  while ((bytes.size() % 64U) != 56U)
    bytes.push_back(0U);
  for (auto shift = 56; shift >= 0; shift -= 8)
    bytes.push_back(static_cast<std::uint8_t>(bit_length >> static_cast<unsigned>(shift)));
  std::array state{0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU, 0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
  for (std::size_t offset = 0; offset < bytes.size(); offset += 64U) {
    std::array<std::uint32_t, 64> words{};
    for (std::size_t index = 0; index < 16U; ++index) {
      const auto base = offset + index * 4U;
      words[index]    = (static_cast<std::uint32_t>(bytes[base]) << 24U) | (static_cast<std::uint32_t>(bytes[base + 1U]) << 16U) |
                        (static_cast<std::uint32_t>(bytes[base + 2U]) << 8U) | static_cast<std::uint32_t>(bytes[base + 3U]);
    }
    for (std::size_t index = 16; index < words.size(); ++index) {
      const auto s0 = std::rotr(words[index - 15U], 7) ^ std::rotr(words[index - 15U], 18) ^ (words[index - 15U] >> 3U);
      const auto s1 = std::rotr(words[index - 2U], 17) ^ std::rotr(words[index - 2U], 19) ^ (words[index - 2U] >> 10U);
      words[index]  = words[index - 16U] + s0 + words[index - 7U] + s1;
    }
    auto [a, b, c, d, e, f, g, h] = state;
    for (std::size_t index = 0; index < words.size(); ++index) {
      const auto temporary1 = h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) + ((e & f) ^ ((~e) & g)) +
                              sha256_constants[index] + words[index];
      const auto temporary2 = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      h                     = g;
      g                     = f;
      f                     = e;
      e                     = d + temporary1;
      d                     = c;
      c                     = b;
      b                     = a;
      a                     = temporary1 + temporary2;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  }
  return std::format("{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}{:08x}", state[0], state[1], state[2], state[3], state[4],
                     state[5], state[6], state[7]);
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
    simdjson::dom::parser parser;
    simdjson::dom::array  options;
    if (parser.parse(*value.options_json_).get(options))
      return std::unexpected(error(error_code::internal, "stored interaction options are invalid"));
    for (const auto option : options) {
      std::string_view text;
      if (option.get(text))
        return std::unexpected(error(error_code::internal, "stored interaction option is invalid"));
      result.add_options(text);
    }
  }
  if (value.response_json_) {
    simdjson::dom::parser parser;
    std::string_view      response;
    if (parser.parse(*value.response_json_).get(response))
      return std::unexpected(error(error_code::internal, "stored interaction response is invalid"));
    result.set_response(response);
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
  static identity::uuid_v7_source identifiers;
  auto result = _repository->answer({.console_session_id_    = request.console_session_id(),
                                     .interaction_id_        = request.interaction_id(),
                                     .response_json_         = response_json,
                                     .response_sha256_       = sha256(response_json),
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
                                                                .request_sha256_ = sha256(semantic)}});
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
