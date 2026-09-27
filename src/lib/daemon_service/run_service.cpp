/**
 * @file
 * @brief Implements canonical run admission, inspection, control, and watching.
 *
 * The service authorizes ownership, applies request-ledger and generation fences, mutates workflow repositories, and
 * combines durable replay with notifier wakeups for bounded watch streams.
 * @see run_service.hpp
 * @see centurion.daemon.replay_follow
 */
#include "run_service.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <centurion/v1/workspace.pb.h>
#include <cmath>
#include <cstdint>
#include <format>
#include <google/protobuf/util/json_util.h>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

import centurion.crypto;
import centurion.notify;
import centurion.runtime.policy;
import centurion.store;

import centurion.daemon.bounded_stream;
import centurion.daemon.replay_follow;

namespace centurion::service {
namespace {

constexpr auto is_lower_hex(char value) noexcept -> bool {
  return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
}

constexpr auto is_uuid_v7(std::string_view value) noexcept -> bool {
  if (value.size() != 36U || value[8] != '-' || value[13] != '-' || value[14] != '7' || value[18] != '-' ||
      (value[19] != '8' && value[19] != '9' && value[19] != 'a' && value[19] != 'b') || value[23] != '-') {
    return false;
  }
  for (std::size_t index = 0; index < value.size(); ++index) {
    if (index != 8U && index != 13U && index != 18U && index != 23U && !is_lower_hex(value[index])) {
      return false;
    }
  }
  return true;
}

auto append_canonical_component(std::string& output, std::string_view value) -> void {
  std::format_to(std::back_inserter(output), "{}:", value.size());
  output.append(value);
}

auto append_canonical_value(std::string& output, const ::google::protobuf::Value& value) -> void;

auto contains_non_finite(const ::google::protobuf::Value& value) -> bool;

auto contains_non_finite(const ::google::protobuf::Struct& value) -> bool {
  return std::ranges::any_of(value.fields(), [](const auto& field) { return contains_non_finite(field.second); });
}

auto contains_non_finite(const ::google::protobuf::Value& value) -> bool {
  switch (value.kind_case()) {
  case ::google::protobuf::Value::kNumberValue:
    return !std::isfinite(value.number_value());
  case ::google::protobuf::Value::kStructValue:
    return contains_non_finite(value.struct_value());
  case ::google::protobuf::Value::kListValue:
    return std::ranges::any_of(value.list_value().values(), [](const auto& element) { return contains_non_finite(element); });
  case ::google::protobuf::Value::kNullValue:
  case ::google::protobuf::Value::kStringValue:
  case ::google::protobuf::Value::kBoolValue:
  case ::google::protobuf::Value::KIND_NOT_SET:
    return false;
  }
  std::unreachable();
}

auto append_canonical_struct(std::string& output, const ::google::protobuf::Struct& value) -> void {
  std::vector<std::pair<std::string_view, const ::google::protobuf::Value*>> fields;
  fields.reserve(value.fields().size());
  for (const auto& [key, field] : value.fields()) {
    fields.emplace_back(key, std::addressof(field));
  }
  std::ranges::sort(fields, {}, &decltype(fields)::value_type::first);

  output.push_back('o');
  std::format_to(std::back_inserter(output), "{}:", fields.size());
  for (const auto& [key, field] : fields) {
    append_canonical_component(output, key);
    append_canonical_value(output, *field);
  }
}

auto append_canonical_value(std::string& output, const ::google::protobuf::Value& value) -> void {
  switch (value.kind_case()) {
  case ::google::protobuf::Value::kNullValue:
  case ::google::protobuf::Value::KIND_NOT_SET:
    output.push_back('z');
    return;
  case ::google::protobuf::Value::kNumberValue: {
    auto number = value.number_value();
    auto bits   = number == 0.0 ? std::uint64_t{0} : std::bit_cast<std::uint64_t>(number);
    if (std::isnan(number)) {
      bits = 0x7ff8'0000'0000'0000ULL;
    }
    std::format_to(std::back_inserter(output), "n{:016x}", bits);
    return;
  }
  case ::google::protobuf::Value::kStringValue:
    output.push_back('s');
    append_canonical_component(output, value.string_value());
    return;
  case ::google::protobuf::Value::kBoolValue:
    output.push_back(value.bool_value() ? 't' : 'f');
    return;
  case ::google::protobuf::Value::kStructValue:
    append_canonical_struct(output, value.struct_value());
    return;
  case ::google::protobuf::Value::kListValue:
    output.push_back('a');
    std::format_to(std::back_inserter(output), "{}:", value.list_value().values_size());
    for (const auto& element : value.list_value().values()) {
      append_canonical_value(output, element);
    }
    return;
  }
  std::unreachable();
}

auto canonical_start_run_request(const start_run_request& request, bool auto_resume) -> std::string {
  std::string canonical;
  append_canonical_component(canonical, request.workflow_definition_id());
  canonical.push_back(auto_resume ? 't' : 'f');
  append_canonical_struct(canonical, request.input());
  return canonical;
}

auto canonical_start_bundle_run_request(const start_bundle_run_request& request, bool auto_resume) -> std::string {
  std::string canonical;
  append_canonical_component(canonical, request.bundle_name());
  std::format_to(std::back_inserter(canonical), "{}:", request.bundle_version());
  // Appended only for a published-version selection, so a request written before
  // that selector existed keeps the digest it already committed under and a
  // retry across an upgrade replays rather than conflicting. The two selections
  // stay distinguishable regardless, because a published selection requires an
  // unset bundle_version and a named one requires a non-zero version.
  if (request.use_published_version()) {
    canonical += "published:";
  }
  canonical.push_back(auto_resume ? 't' : 'f');
  append_canonical_struct(canonical, request.input());
  return canonical;
}

/** The JSON type name one Struct value has, in the vocabulary a bundle input contract declares. */
auto declared_type_name(const ::google::protobuf::Value& value) -> std::string_view {
  switch (value.kind_case()) {
  case ::google::protobuf::Value::KIND_NOT_SET:
  case ::google::protobuf::Value::kNullValue:
    return "null";
  case ::google::protobuf::Value::kNumberValue:
    return "number";
  case ::google::protobuf::Value::kStringValue:
    return "string";
  case ::google::protobuf::Value::kBoolValue:
    return "boolean";
  case ::google::protobuf::Value::kStructValue:
    return "object";
  case ::google::protobuf::Value::kListValue:
    return "array";
  }
  std::unreachable();
}

auto is_declarable_type(std::string_view name) noexcept -> bool {
  return name == "null" || name == "number" || name == "string" || name == "boolean" || name == "object" || name == "array" ||
         name == "any";
}

auto reserved_input_key(std::string_view key) noexcept -> bool {
  // `centurion.` is the host-owned reserved namespace, and `console_session_id`
  // is the concrete console-authority name a caller would spoof. Reserving both
  // makes "a non-console start carries no console authority" a property of the
  // admitted input rather than of whichever component happens to read it next.
  return key.starts_with("centurion.") || key == "console_session_id";
}

auto find_reserved_key(const ::google::protobuf::Struct& input) -> std::optional<std::string>;

auto find_reserved_key(const ::google::protobuf::Value& value) -> std::optional<std::string> {
  if (value.kind_case() == ::google::protobuf::Value::kStructValue)
    return find_reserved_key(value.struct_value());
  if (value.kind_case() == ::google::protobuf::Value::kListValue) {
    for (const auto& element : value.list_value().values()) {
      if (auto found = find_reserved_key(element))
        return found;
    }
  }
  return std::nullopt;
}

auto find_reserved_key(const ::google::protobuf::Struct& input) -> std::optional<std::string> {
  for (const auto& [key, value] : input.fields()) {
    if (reserved_input_key(key))
      return key;
    if (auto found = find_reserved_key(value))
      return found;
  }
  return std::nullopt;
}

constexpr std::array<std::string_view, 8> error_metadata_allowlist{"correlation_id", "limit",       "operation", "request_id",
                                                                   "resource_type",  "retry_scope", "stream",    "trace_id"};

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

/**
 * @brief Whether one literal string is unsupported at a serialization boundary.
 *
 * A NUL byte is technically a valid UTF-8 code point, so `valid_utf8` alone does
 * not catch it; a JSON string carrying one nonetheless crosses a boundary this
 * host cannot preserve faithfully once the value is treated as a C-style string
 * anywhere downstream, so both conditions are rejected together.
 */
auto unsupported_literal_string(std::string_view value) noexcept -> bool {
  return !valid_utf8(value) || value.contains('\0');
}

auto contains_unsupported_string(const ::google::protobuf::Value& value) -> bool;

auto contains_unsupported_string(const ::google::protobuf::Struct& value) -> bool {
  return std::ranges::any_of(value.fields(), [](const auto& field) {
    return unsupported_literal_string(field.first) || contains_unsupported_string(field.second);
  });
}

auto contains_unsupported_string(const ::google::protobuf::Value& value) -> bool {
  switch (value.kind_case()) {
  case ::google::protobuf::Value::kStringValue:
    return unsupported_literal_string(value.string_value());
  case ::google::protobuf::Value::kStructValue:
    return contains_unsupported_string(value.struct_value());
  case ::google::protobuf::Value::kListValue:
    return std::ranges::any_of(value.list_value().values(),
                               [](const auto& element) { return contains_unsupported_string(element); });
  case ::google::protobuf::Value::kNullValue:
  case ::google::protobuf::Value::kNumberValue:
  case ::google::protobuf::Value::kBoolValue:
  case ::google::protobuf::Value::KIND_NOT_SET:
    return false;
  }
  std::unreachable();
}

/**
 * @brief Maximum bytes of a caller-controlled literal this service will echo into a diagnostic.
 *
 * A field or key name a caller supplied is unbounded in length even once it is known to be
 * valid UTF-8, and `error_limits::maximum_message_bytes` caps the whole formatted message: an
 * unbounded echo can push a would-be `invalid_argument` refusal over that cap, degrading it to
 * `internal` on construction and on every later replay of the same durable identity. Bounding
 * the echo here keeps the refusal the caller actually earns.
 */
constexpr std::size_t maximum_echoed_literal_bytes = 128U;

/**
 * @brief Bound a validated UTF-8 literal for safe inclusion in a durable diagnostic message.
 *
 * The caller must already have confirmed `literal` is valid UTF-8 with no embedded NUL byte
 * (`unsupported_literal_string` false) — this only bounds length, it does not re-check encoding.
 * Truncation backs up to the last complete codepoint boundary so it can never split a multi-byte
 * sequence and reintroduce invalid UTF-8 into the message this function is meant to keep safe.
 */
auto bounded_diagnostic_literal(std::string_view literal) -> std::string {
  if (literal.size() <= maximum_echoed_literal_bytes)
    return std::string(literal);
  auto cut = maximum_echoed_literal_bytes;
  while (cut > 0 && (static_cast<unsigned char>(literal[cut]) & 0xc0U) == 0x80U)
    --cut;
  return std::format("{}...", literal.substr(0, cut));
}

auto default_retryable(error_code code) noexcept -> bool {
  return code == error_code::aborted || code == error_code::unavailable || code == error_code::deadline_exceeded;
}

template <typename Message>
auto has_unknown_fields(const Message& message) -> bool {
  return !message.GetReflection()->GetUnknownFields(message).empty();
}

auto valid_typed_detail(const ::google::protobuf::Any& detail) -> bool {
  if (detail.ByteSizeLong() > error_limits::maximum_typed_detail_bytes)
    return false;
  if (detail.type_url() == "type.googleapis.com/centurion.v1.FieldViolationDetail") {
    ::centurion::v1::FieldViolationDetail value;
    return detail.UnpackTo(&value) && !has_unknown_fields(value) && !value.field().empty() && value.field().size() <= 128U &&
           value.description().size() <= 256U && valid_utf8(value.field()) && valid_utf8(value.description());
  }
  if (detail.type_url() == "type.googleapis.com/centurion.v1.ResourceErrorDetail") {
    ::centurion::v1::ResourceErrorDetail value;
    return detail.UnpackTo(&value) && !has_unknown_fields(value) && !value.resource_type().empty() &&
           value.resource_type().size() <= 64U && value.resource_id().size() <= 128U && valid_utf8(value.resource_type()) &&
           valid_utf8(value.resource_id());
  }
  if (detail.type_url() == "type.googleapis.com/centurion.v1.StreamCursorDetail") {
    ::centurion::v1::StreamCursorDetail value;
    return detail.UnpackTo(&value) && !has_unknown_fields(value) && !value.stream().empty() && value.stream().size() <= 64U &&
           valid_utf8(value.stream());
  }
  if (detail.type_url() == "type.googleapis.com/centurion.v1.WorkspaceErrorDetail") {
    ::centurion::v1::WorkspaceErrorDetail value;
    return detail.UnpackTo(&value) && !has_unknown_fields(value) &&
           value.reason() != ::centurion::v1::WORKSPACE_FAILURE_REASON_UNSPECIFIED && value.workspace_id().size() <= 128U &&
           value.required_capability().size() <= 128U && valid_utf8(value.workspace_id()) &&
           valid_utf8(value.required_capability());
  }
  return false;
}

auto valid_error_options(std::string_view message, const error_options& options) -> bool {
  if (message.empty() || message.size() > error_limits::maximum_message_bytes || !valid_utf8(message) ||
      options.metadata_.size() > error_limits::maximum_metadata_entries ||
      options.details_.size() > error_limits::maximum_typed_details || (options.retry_after_ && !options.retryable_))
    return false;
  std::size_t typed_bytes{};
  for (std::size_t index = 0; index < options.metadata_.size(); ++index) {
    const auto& [key, value] = options.metadata_[index];
    if (!std::ranges::contains(error_metadata_allowlist, key) || value.size() > error_limits::maximum_metadata_value_bytes ||
        !valid_utf8(value))
      return false;
    for (std::size_t previous = 0; previous < index; ++previous)
      if (options.metadata_[previous].first == key)
        return false;
  }
  for (const auto& detail : options.details_) {
    if (!valid_typed_detail(detail))
      return false;
    typed_bytes += detail.ByteSizeLong();
    if (typed_bytes > error_limits::maximum_typed_details_bytes)
      return false;
  }
  if (options.retry_after_) {
    const auto seconds = std::chrono::floor<std::chrono::seconds>(*options.retry_after_).time_since_epoch().count();
    if (seconds < -62'135'596'800LL || seconds > 253'402'300'799LL)
      return false;
  }
  return true;
}

auto service_error(store::error failure) -> error {
  switch (failure.code()) {
  case store::error_code::exhausted:
    return error(error_code::resource_exhausted, std::string(failure.message()));
  case store::error_code::invalid_configuration:
  case store::error_code::invalid_data:
    return error(error_code::invalid_argument, std::string(failure.message()));
  case store::error_code::not_found:
    return error(error_code::not_found, std::string(failure.message()));
  case store::error_code::already_exists:
    return error(error_code::already_exists, std::string(failure.message()));
  case store::error_code::conflict:
    return error(error_code::conflict, std::string(failure.message()));
  case store::error_code::invalid_state:
    return error(error_code::failed_precondition, std::string(failure.message()));
  case store::error_code::sqlite:
  case store::error_code::io:
  case store::error_code::invalid_migration:
  case store::error_code::sequence_gap:
  case store::error_code::checksum_mismatch:
  case store::error_code::missing_migration:
  case store::error_code::dirty_migration:
  case store::error_code::closed:
    return error(error_code::internal, std::string(failure.message()));
  }
  std::unreachable();
}

auto protobuf_error_code(error_code code) noexcept -> ::centurion::v1::ErrorCode {
  switch (code) {
  case error_code::unauthenticated:
    return ::centurion::v1::ERROR_CODE_UNAUTHENTICATED;
  case error_code::permission_denied:
    return ::centurion::v1::ERROR_CODE_PERMISSION_DENIED;
  case error_code::invalid_argument:
    return ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT;
  case error_code::not_found:
    return ::centurion::v1::ERROR_CODE_NOT_FOUND;
  case error_code::already_exists:
    return ::centurion::v1::ERROR_CODE_ALREADY_EXISTS;
  case error_code::conflict:
    return ::centurion::v1::ERROR_CODE_CONFLICT;
  case error_code::aborted:
    return ::centurion::v1::ERROR_CODE_ABORTED;
  case error_code::failed_precondition:
    return ::centurion::v1::ERROR_CODE_FAILED_PRECONDITION;
  case error_code::resource_exhausted:
    return ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED;
  case error_code::unavailable:
    return ::centurion::v1::ERROR_CODE_UNAVAILABLE;
  case error_code::deadline_exceeded:
    return ::centurion::v1::ERROR_CODE_DEADLINE_EXCEEDED;
  case error_code::cancelled:
    return ::centurion::v1::ERROR_CODE_CANCELLED;
  case error_code::internal:
    return ::centurion::v1::ERROR_CODE_INTERNAL;
  }
  std::unreachable();
}

auto service_error(const store::rpc_failure_outcome& failure) -> error {
  const auto code = failure.error_code_ == "unauthenticated"       ? error_code::unauthenticated
                    : failure.error_code_ == "permission_denied"   ? error_code::permission_denied
                    : failure.error_code_ == "invalid_argument"    ? error_code::invalid_argument
                    : failure.error_code_ == "not_found"           ? error_code::not_found
                    : failure.error_code_ == "already_exists"      ? error_code::already_exists
                    : failure.error_code_ == "conflict"            ? error_code::conflict
                    : failure.error_code_ == "aborted"             ? error_code::aborted
                    : failure.error_code_ == "failed_precondition" ? error_code::failed_precondition
                    : failure.error_code_ == "resource_exhausted"  ? error_code::resource_exhausted
                    : failure.error_code_ == "unavailable"         ? error_code::unavailable
                    : failure.error_code_ == "deadline_exceeded"   ? error_code::deadline_exceeded
                    : failure.error_code_ == "cancelled"           ? error_code::cancelled
                                                                   : error_code::internal;
  return error(code, failure.error_message_);
}

auto protobuf_timestamp(store::timestamp value) -> ::google::protobuf::Timestamp {
  const auto                    seconds     = std::chrono::floor<std::chrono::seconds>(value);
  const auto                    nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(value - seconds);
  ::google::protobuf::Timestamp result;
  result.set_seconds(seconds.time_since_epoch().count());
  result.set_nanos(static_cast<std::int32_t>(nanoseconds.count()));
  return result;
}

auto protobuf_origin(store::workflow_origin origin) noexcept -> ::centurion::v1::WorkflowOrigin {
  switch (origin) {
  case store::workflow_origin::builtin:
    return ::centurion::v1::WORKFLOW_ORIGIN_BUILTIN;
  case store::workflow_origin::file:
    return ::centurion::v1::WORKFLOW_ORIGIN_FILE;
  case store::workflow_origin::generated:
    return ::centurion::v1::WORKFLOW_ORIGIN_GENERATED;
  case store::workflow_origin::imported:
    return ::centurion::v1::WORKFLOW_ORIGIN_IMPORTED;
  }
  std::unreachable();
}

auto protobuf_status(store::run_status status) noexcept -> ::centurion::v1::RunStatus {
  switch (status) {
  case store::run_status::pending:
    return ::centurion::v1::RUN_STATUS_PENDING;
  case store::run_status::runnable:
    return ::centurion::v1::RUN_STATUS_RUNNABLE;
  case store::run_status::running:
    return ::centurion::v1::RUN_STATUS_RUNNING;
  case store::run_status::waiting_activity:
    return ::centurion::v1::RUN_STATUS_WAITING_ACTIVITY;
  case store::run_status::waiting_retry:
    return ::centurion::v1::RUN_STATUS_WAITING_RETRY;
  case store::run_status::waiting_user:
    return ::centurion::v1::RUN_STATUS_WAITING_USER;
  case store::run_status::paused:
    return ::centurion::v1::RUN_STATUS_PAUSED;
  case store::run_status::suspended:
    return ::centurion::v1::RUN_STATUS_SUSPENDED;
  case store::run_status::completed:
    return ::centurion::v1::RUN_STATUS_COMPLETED;
  case store::run_status::failed:
    return ::centurion::v1::RUN_STATUS_FAILED;
  case store::run_status::cancelled:
    return ::centurion::v1::RUN_STATUS_CANCELLED;
  case store::run_status::nondeterministic:
    return ::centurion::v1::RUN_STATUS_NONDETERMINISTIC;
  }
  std::unreachable();
}

auto protobuf_definition(const store::workflow_definition& definition) -> ::centurion::v1::WorkflowDefinition {
  ::centurion::v1::WorkflowDefinition result;
  result.set_id(definition.id_);
  result.set_name(definition.name_);
  result.set_version(definition.version_);
  result.set_source_sha256(definition.source_sha256_);
  result.set_origin(protobuf_origin(definition.origin_));
  result.set_lua_version(definition.lua_version_);
  result.set_engine_version(definition.engine_version_);
  *result.mutable_created_at() = protobuf_timestamp(definition.created_at_);
  return result;
}

template <typename Message>
auto message_json(const Message& message) -> std::expected<std::string, error> {
  ::google::protobuf::util::JsonPrintOptions options;
  options.preserve_proto_field_names = true;
  std::string json;
  const auto  status = ::google::protobuf::util::MessageToJsonString(message, &json, options);
  if (!status.ok()) {
    return std::unexpected(error(error_code::internal, std::format("serialize Protobuf JSON: {}", status.message())));
  }
  return json;
}

template <typename Message>
auto parse_json(std::string_view json, Message& message, std::string_view context) -> std::expected<void, error> {
  ::google::protobuf::util::JsonParseOptions options;
  // Durable event payloads are allowed to evolve their own envelope fields
  // (data-model.md: "An event payload includes a schema version when its
  // shape can evolve") independently of the v1 Protobuf message shape they
  // are read into. A stored field the current v1 schema does not know about
  // (for example "schema_version") is not a wire-contract violation — it is
  // exactly the durable-payload evolution the data model documents — so the
  // reader tolerates it rather than failing. This is a tolerant-reader fix,
  // not a wire change: the v1 Protobuf schemas in protos/ are untouched.
  options.ignore_unknown_fields = true;
  const auto status             = ::google::protobuf::util::JsonStringToMessage(json, &message, options);
  if (!status.ok()) {
    return std::unexpected(error(error_code::internal, std::format("{}: {}", context, status.message())));
  }
  return {};
}

/**
 * @brief Read the admitted input byte ceiling from a run's own frozen budget snapshot.
 *
 * The ceiling is read from the exact `budget_snapshot` the caller already
 * resolved for `create_run` rather than from a fresh policy resolution, so the
 * oversized-input refusal applies the same admitted policy the run is about to
 * be created under.
 */
auto admitted_input_byte_ceiling(std::string_view budget_snapshot_json) -> std::expected<std::size_t, error> {
  ::google::protobuf::Struct budget;
  if (auto parsed = parse_json(budget_snapshot_json, budget, "parse admitted budget snapshot"); !parsed)
    return std::unexpected(std::move(parsed.error()));
  const auto found = budget.fields().find("input_bytes");
  if (found == budget.fields().end() || found->second.kind_case() != ::google::protobuf::Value::kNumberValue)
    return std::unexpected(error(error_code::internal, "admitted budget snapshot has no input byte ceiling"));
  return static_cast<std::size_t>(found->second.number_value());
}

auto protobuf_run(store::workflow_repository& repository, const store::workflow_run& run)
    -> std::expected<::centurion::v1::Run, error> {
  auto definition = repository.definition(run.definition_id_);
  if (!definition) {
    return std::unexpected(service_error(std::move(definition.error())));
  }
  if (!*definition) {
    return std::unexpected(error(error_code::internal, "workflow run references a missing definition"));
  }

  ::centurion::v1::Run result;
  result.set_id(run.id_);
  *result.mutable_workflow() = protobuf_definition(**definition);
  if (run.parent_run_id_) {
    result.set_parent_run_id(*run.parent_run_id_);
  }
  result.set_root_run_id(run.root_run_id_);
  result.set_status(protobuf_status(run.status_));
  if (auto parsed = parse_json(run.input_json_, *result.mutable_input(), "parse stored workflow input"); !parsed) {
    return std::unexpected(std::move(parsed.error()));
  }
  if (run.result_json_) {
    if (auto parsed = parse_json(*run.result_json_, *result.mutable_result(), "parse stored workflow result"); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  }
  if (run.error_json_) {
    if (auto parsed = parse_json(*run.error_json_, *result.mutable_error(), "parse stored workflow error"); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  }
  result.set_auto_resume(run.auto_resume_);
  result.set_last_event_sequence(run.last_event_sequence_);
  *result.mutable_created_at() = protobuf_timestamp(run.created_at_);
  if (run.started_at_) {
    *result.mutable_started_at() = protobuf_timestamp(*run.started_at_);
  }
  *result.mutable_updated_at() = protobuf_timestamp(run.updated_at_);
  if (run.completed_at_) {
    *result.mutable_completed_at() = protobuf_timestamp(*run.completed_at_);
  }
  if (run.control_intent_) {
    result.set_control_intent(*run.control_intent_ == store::run_control_intent::pause
                                  ? ::centurion::v1::RUN_CONTROL_INTENT_PAUSE
                                  : ::centurion::v1::RUN_CONTROL_INTENT_CANCEL);
  }
  result.set_control_generation(run.control_generation_);
  if (run.control_origin_run_id_)
    result.set_control_origin_run_id(*run.control_origin_run_id_);
  if (run.control_requested_at_)
    *result.mutable_control_requested_at() = protobuf_timestamp(*run.control_requested_at_);
  result.set_cancellation_generation(run.cancellation_generation_);
  return result;
}

auto protobuf_event(const store::workflow_event& event) -> std::expected<::centurion::v1::RunEvent, error> {
  ::centurion::v1::RunEvent result;
  result.set_id(event.id_);
  result.set_run_id(event.run_id_);
  result.set_sequence(event.sequence_);
  result.set_correlation_id(event.correlation_id_);
  *result.mutable_created_at() = protobuf_timestamp(event.created_at_);

  if (event.event_type_ == "workflow.started") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_started(), "parse workflow.started payload"); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "workflow.status_changed") {
    // workflow.status_changed has exactly two real writers: admit_one's
    // continuous-supervisor admission (workflow.cpp, expected_status_ =
    // pending) and recover_workflows's fresh-run admission (daemon/app.cpp,
    // also expected_status_ = pending). Both commit only the pending ->
    // runnable transition, enforced by transition_run's expected_status_
    // check at commit time, so the previous/current status is provably
    // unique from the event type alone. The continuous-admission payload
    // additionally carries a free-text "reason" string that does not match
    // RunStatusChangedEvent's structured ErrorDetail reason field (the same
    // type mismatch parse_json's ignore_unknown_fields tolerance cannot
    // paper over as workflow.running below), so this is synthesised
    // directly rather than parsed.
    ::centurion::v1::RunStatusChangedEvent status_changed;
    status_changed.set_previous_status(::centurion::v1::RUN_STATUS_PENDING);
    status_changed.set_current_status(::centurion::v1::RUN_STATUS_RUNNABLE);
    *result.mutable_status_changed() = std::move(status_changed);
  } else if (event.event_type_ == "workflow.running") {
    // workflow.running (workflow_worker::dispatch_one's runnable -> running
    // evaluator claim) always represents that exact transition, enforced by
    // transition_run's expected_status_ check at commit time. Its durable
    // payload carries a free-text "reason" string, which does not match
    // RunStatusChangedEvent's structured ErrorDetail reason field (a type
    // mismatch parse_json's ignore_unknown_fields tolerance cannot paper
    // over), so the transition is synthesised directly from the known state
    // machine invariant instead of parsed, mirroring the
    // workflow.nondeterministic case below.
    ::centurion::v1::RunStatusChangedEvent status_changed;
    status_changed.set_previous_status(::centurion::v1::RUN_STATUS_RUNNABLE);
    status_changed.set_current_status(::centurion::v1::RUN_STATUS_RUNNING);
    *result.mutable_status_changed() = std::move(status_changed);
  } else if (event.event_type_ == "workflow.suspended") {
    // workflow.suspended has exactly one real writer: recover_workflows's
    // interrupted-run detection (daemon/app.cpp), which only ever transitions
    // running -> suspended (expected_status_ = running, target_status_ =
    // suspended, enforced by transition_run at commit time), so the
    // transition is provably unique from the event type alone. Its durable
    // payload carries a free-text "reason" string (same shape as
    // workflow.status_changed's continuous-admission payload above), which
    // does not match RunStatusChangedEvent's structured ErrorDetail reason
    // field, so this is synthesised directly rather than parsed.
    ::centurion::v1::RunStatusChangedEvent status_changed;
    status_changed.set_previous_status(::centurion::v1::RUN_STATUS_RUNNING);
    status_changed.set_current_status(::centurion::v1::RUN_STATUS_SUSPENDED);
    *result.mutable_status_changed() = std::move(status_changed);
  } else if (event.event_type_ == "workflow.resumed") {
    // workflow.resumed has exactly one real writer: recover_workflows's
    // auto-resume step (daemon/app.cpp), which only ever transitions
    // suspended -> runnable (expected_status_ = suspended, target_status_ =
    // runnable, enforced by transition_run at commit time), so the
    // transition is provably unique from the event type alone. Same
    // free-text "reason" payload shape as workflow.suspended above, so this
    // is synthesised directly rather than parsed.
    ::centurion::v1::RunStatusChangedEvent status_changed;
    status_changed.set_previous_status(::centurion::v1::RUN_STATUS_SUSPENDED);
    status_changed.set_current_status(::centurion::v1::RUN_STATUS_RUNNABLE);
    *result.mutable_status_changed() = std::move(status_changed);
  } else if (event.event_type_ == "workflow.completed") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_completed(), "parse workflow.completed payload"); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "workflow.failed") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_failed(), "parse workflow.failed payload"); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "workflow.cancelled") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_cancelled(), "parse workflow.cancelled payload"); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "workflow.nondeterministic") {
    // workflow.nondeterministic has no dedicated Protobuf payload field; map it
    // to the failed case with a synthesised error detail so followers can still
    // deliver the event and callers can detect the terminal state.
    ::centurion::v1::RunFailedEvent failed_event;
    failed_event.mutable_error()->set_code(::centurion::v1::ERROR_CODE_INTERNAL);
    failed_event.mutable_error()->set_message("nondeterministic: workflow command history mismatch");
    *result.mutable_failed() = std::move(failed_event);
  } else if (event.event_type_ == "activity.scheduled") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_activity_scheduled(), "parse activity.scheduled payload");
        !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "activity.completed") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_activity_completed(), "parse activity.completed payload");
        !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "activity.retry_scheduled") {
    if (auto parsed =
            parse_json(event.payload_json_, *result.mutable_activity_retry_scheduled(), "parse activity.retry_scheduled payload");
        !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "activity.failed") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_activity_failed(), "parse activity.failed payload");
        !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "activity.reconciliation_required") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_activity_reconciliation_required(),
                                 "parse activity.reconciliation_required payload");
        !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "activity.cancelled") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_activity_cancelled(), "parse activity.cancelled payload");
        !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "workflow.pause_requested") {
    if (auto parsed =
            parse_json(event.payload_json_, *result.mutable_pause_requested(), "parse workflow.pause_requested payload");
        !parsed)
      return std::unexpected(std::move(parsed.error()));
  } else if (event.event_type_ == "workflow.paused") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_paused(), "parse workflow.paused payload"); !parsed)
      return std::unexpected(std::move(parsed.error()));
  } else if (event.event_type_ == "workflow.resumed") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_resumed(), "parse workflow.resumed payload"); !parsed)
      return std::unexpected(std::move(parsed.error()));
  } else if (event.event_type_ == "workflow.cancel_requested") {
    if (auto parsed =
            parse_json(event.payload_json_, *result.mutable_cancel_requested(), "parse workflow.cancel_requested payload");
        !parsed)
      return std::unexpected(std::move(parsed.error()));
  } else if (event.event_type_ == "timer.cancelled") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_timer_cancelled(), "parse timer.cancelled payload");
        !parsed)
      return std::unexpected(std::move(parsed.error()));
  } else {
    return std::unexpected(
        error(error_code::internal, std::format("event type {} has no v1 Protobuf payload", event.event_type_)));
  }
  return result;
}

/** @brief Return true when @p event_type is one of the four terminal run event types. */
constexpr auto is_terminal_event(std::string_view event_type) noexcept -> bool {
  return event_type == "workflow.completed" || event_type == "workflow.failed" || event_type == "workflow.cancelled" ||
         event_type == "workflow.nondeterministic";
}

constexpr auto is_terminal_status(store::run_status status) noexcept -> bool {
  return status == store::run_status::completed || status == store::run_status::failed ||
         status == store::run_status::cancelled || status == store::run_status::nondeterministic;
}

/**
 * @brief Effectively unbounded horizon for a run follow stream.
 *
 * The pre-migration poll and hint loops imposed no server-side deadline: a
 * follow ran until the run reached a terminal event or the caller cancelled.
 * The bounded adapter requires an absolute deadline, so this horizon stands in
 * for "no deadline" without risking the arithmetic edges of `time_point::max()`.
 * The transport's own WatchRun duration bound remains the real lifetime cap.
 */
constexpr auto run_watch_horizon = std::chrono::hours{24} * 365 * 10;

/**
 * @brief One fully projected run event carried through the bounded adapter.
 *
 * The Protobuf projection is performed once, on the producer's connection, so
 * the consuming sink never touches the store. The terminal flag and serialized
 * size are captured alongside it so the adapter's cursor, terminal, and
 * byte-ceiling callbacks are pure reads of this record.
 */
struct run_watch_delivery {
  watch_run_response response_; /**< Projected wire response delivered to the sink. */
  std::uint64_t      sequence_; /**< Durable event sequence (the stream cursor). */
  bool               terminal_; /**< True for the final possible run event. */
  std::size_t        bytes_;    /**< Exact serialized size for the byte ceiling. */
};

/**
 * @brief Translate an adapter stream failure into the run-service error contract.
 *
 * The substitution of the streaming mechanism must not change what a client
 * observes, so each typed adapter failure is mapped back onto the exact
 * classification the hand-rolled follow loop produced:
 *   - a durable read or projection failure surfaces the domain classification
 *     captured at the failing read rather than a generic stream error;
 *   - a saturated consumer is `resource_exhausted` carrying the last durably
 *     accepted cursor, byte-identical to the pre-migration refusal message, so
 *     the client resumes without a gap;
 *   - an item that cannot be serialized within the byte ceiling is `internal`,
 *     reusing the non-resumable oversized-item classification the listener
 *     already applies (tcp_listener.cpp `canonical_stream_status`, ADR-0034);
 *   - caller cancellation is `cancelled`.
 *
 * A caller-requested cancellation is resolved to a clean success by follow_run
 * before this is reached, and a refused delivery is tracked out of band, so
 * neither the `cancelled` nor the resumable-overflow case here is the common
 * path.
 *
 * @param failure Typed adapter failure.
 * @param captured Domain classification recorded at a failing durable read.
 * @return The equivalent run-service error.
 */
auto run_watch_stream_error(daemon::stream_error failure, std::optional<error> captured) -> error {
  switch (failure.code()) {
  case daemon::stream_error_code::source_failure:
  case daemon::stream_error_code::internal:
    if (captured) {
      return std::move(*captured);
    }
    return error(error_code::internal, "run watch stream failed");
  case daemon::stream_error_code::invalid_argument:
  case daemon::stream_error_code::invalid_cursor:
    // Unreachable on the run surface in practice: the resume cursor is clamped
    // to the durable head so it can never sit ahead of the high-water mark, and
    // the adapter configuration is fixed. A non-monotonic durable replay is the
    // only remaining source and is a durable-data defect, not a client fault.
    return error(error_code::internal, "run watch stream observed an invalid durable cursor");
  case daemon::stream_error_code::resource_exhausted:
    return error(error_code::resource_exhausted,
                 std::format("run consumer buffer is exhausted; resume after_sequence={}", failure.last_committed_cursor_));
  case daemon::stream_error_code::item_too_large:
    return error(error_code::internal, "run event exceeds the stream serialized-byte ceiling");
  case daemon::stream_error_code::deadline_exceeded:
    return error(error_code::internal, "run watch stream exceeded its lifetime horizon");
  case daemon::stream_error_code::cancelled:
    return error(error_code::cancelled, "run watch was cancelled");
  }
  std::unreachable();
}

auto canonical_control_request(std::string_view console_session_id, std::string_view run_id,
                               std::uint64_t expected_event_sequence) -> std::string {
  std::string canonical;
  append_canonical_component(canonical, console_session_id);
  append_canonical_component(canonical, run_id);
  std::format_to(std::back_inserter(canonical), "{}", expected_event_sequence);
  return canonical;
}

auto control_payload(std::string_view root_run_id, std::string_view run_id, std::string_view event_type,
                     std::optional<std::string_view> activity_id, std::uint64_t control_generation,
                     std::uint64_t cancellation_generation) -> std::string {
  if (event_type == "workflow.cancelled")
    return R"json({"schema_version":1,"reason":"operator requested"})json";
  if (event_type == "activity.cancelled")
    return std::format(R"json({{"schema_version":1,"activity_id":"{}","reason":"operator requested"}})json",
                       activity_id.value_or(""));
  if (event_type == "timer.cancelled")
    return std::format(R"json({{"schema_version":1,"timer_id":"{}","reason":"operator requested"}})json",
                       activity_id.value_or(""));
  if (event_type == "workflow.cancel_requested")
    return std::format(
        R"json({{"schema_version":1,"control_generation":{},"cancellation_generation":{},"control_origin_run_id":"{}"}})json",
        control_generation, cancellation_generation, root_run_id);
  if (event_type == "workflow.pause_requested" || event_type == "workflow.paused" || event_type == "workflow.resumed")
    return std::format(R"json({{"schema_version":1,"control_generation":{},"control_origin_run_id":"{}"}})json",
                       control_generation, root_run_id);
  return std::format(R"json({{"schema_version":1,"run_id":"{}"}})json", run_id);
}

auto admit_control(store::run_control_repository* repository, store::run_control_operation operation, std::string_view method,
                   std::string_view request_id, std::string_view console_session_id, std::string_view run_id,
                   std::uint64_t expected_event_sequence, std::string_view principal, timestamp requested_at)
    -> std::expected<store::run_control_result, error> {
  if (repository == nullptr)
    return std::unexpected(error(error_code::unavailable, "run control is unavailable"));
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  // An EMPTY console session is the bundle-admitted control path (ADR-0057):
  // such a run has no console link by schema fence, so it is authorized by its
  // admission row instead. A console session that is PRESENT must still be a
  // canonical identifier — an unparseable one is a malformed request, not an
  // invitation to fall back to the other authorization basis.
  if (!is_uuid_v7(request_id) || !is_uuid_v7(run_id) || (!console_session_id.empty() && !is_uuid_v7(console_session_id)))
    return std::unexpected(
        error(error_code::invalid_argument, "request_id, console_session_id, and run_id must be canonical UUIDv7 values"));

  static crypto::uuid_v7_source identifiers;
  // The digest covers the console session, so a bundle-admitted control and a
  // console-originated one over the same run are DIFFERENT request identities.
  // That is correct: they are authorized differently, and replaying one must
  // not answer for the other.
  const auto semantic = canonical_control_request(console_session_id, run_id, expected_event_sequence);
  auto       result   = repository->control(store::run_control_request{
      .operation_               = operation,
      .console_session_id_      = std::string(console_session_id),
      .run_id_                  = std::string(run_id),
      .expected_event_sequence_ = expected_event_sequence,
      .correlation_id_          = std::string(request_id),
      .reason_                  = "operator requested",
      .requested_at_            = requested_at,
      .rpc_request_             = {.principal_      = std::string(principal),
                                   .request_id_     = std::string(request_id),
                                   .api_version_    = "centurion.v1",
                                   .service_        = "centurion.v1.RunService",
                                   .method_         = std::string(method),
                                   .request_sha256_ = crypto::sha256_hex(semantic)},
      .event_factory_ = [root = std::string(run_id)](std::string_view event_run_id, std::string_view event_type,
                                                     std::optional<std::string_view> activity_id,
                                                     std::uint64_t control_generation, std::uint64_t cancellation_generation)
          -> std::expected<store::run_control_event_values, store::error> {
        return store::run_control_event_values{.id_           = identifiers(),
                                               .payload_json_ = control_payload(root, event_run_id, event_type, activity_id,
                                                                                control_generation, cancellation_generation)};
      }});
  if (!result)
    return std::unexpected(service_error(std::move(result.error())));
  return std::move(*result);
}

auto protobuf_control_result(store::workflow_repository& repository, const store::run_control_result& result)
    -> std::expected<::centurion::v1::RunControlResult, error> {
  auto run = protobuf_run(repository, result.run_);
  if (!run)
    return std::unexpected(std::move(run.error()));
  ::centurion::v1::RunControlResult response;
  *response.mutable_run() = std::move(*run);
  if (result.intent_)
    response.set_intent(*result.intent_ == store::run_control_intent::pause ? ::centurion::v1::RUN_CONTROL_INTENT_PAUSE
                                                                            : ::centurion::v1::RUN_CONTROL_INTENT_CANCEL);
  response.set_control_generation(result.control_generation_);
  response.set_cancellation_generation(result.cancellation_generation_);
  response.set_replayed(result.replayed_);
  response.set_achieved_state(result.achieved_state_);
  response.set_quiesced(result.quiesced_);
  return response;
}

/**
 * Translate a durable ledger outcome back into the canonical service error.
 *
 * A committed or replayed deterministic refusal reaches the caller as
 * `invalid_state` carrying "code\nmessage", because the store deliberately keeps
 * the canonical application code out of its own error vocabulary. Recovering the
 * original classification here is what makes a replayed refusal indistinguishable
 * from the first one; an idempotency conflict passes through unchanged.
 */
auto translate_durable_failure(store::error durable) -> error {
  auto failure = service_error(std::move(durable));
  if (failure.code() == error_code::conflict)
    return failure;
  if (failure.code() == error_code::failed_precondition) {
    const auto message = failure.message();
    if (const auto split = message.find('\n'); split != std::string_view::npos) {
      return service_error(store::rpc_failure_outcome{.error_code_    = std::string(message.substr(0, split)),
                                                      .error_message_ = std::string(message.substr(split + 1))});
    }
  }
  return failure;
}

auto protobuf_bundle(const store::workflow_bundle& bundle, store::bundle_admission_state state)
    -> ::centurion::v1::WorkflowBundle {
  ::centurion::v1::WorkflowBundle result;
  result.set_id(bundle.id_);
  result.set_name(bundle.identity_.name_);
  result.set_version(bundle.identity_.version_);
  result.set_qualified_name(bundle.qualified_name_);
  result.set_workflow_definition_id(bundle.definition_id_);
  result.set_input_contract_sha256(bundle.identity_.input_contract_sha256_);
  *result.mutable_installed_at() = protobuf_timestamp(bundle.installed_at_);
  result.set_published(state == store::bundle_admission_state::published);
  return result;
}

/**
 * Check one caller input against a bundle's declared input contract.
 *
 * The contract is deliberately a bounded declaration — required top-level fields
 * with their JSON types plus whether further top-level fields are admitted — and
 * not a general schema language. Returning the refusal rather than throwing keeps
 * the decision deterministic, which is what lets it be committed to the ledger and
 * replayed verbatim.
 */
auto check_bundle_input(const ::google::protobuf::Struct& contract, const ::google::protobuf::Struct& input)
    -> std::optional<store::rpc_failure_outcome> {
  const auto& fields   = contract.fields();
  const auto  required = fields.find("required");
  if (required != fields.end()) {
    for (const auto& [name, declared] : required->second.struct_value().fields()) {
      const auto supplied = input.fields().find(name);
      if (supplied == input.fields().end()) {
        return store::rpc_failure_outcome{.error_code_    = "invalid_argument",
                                          .error_message_ = std::format("input is missing required field {}", name)};
      }
      const auto expected = declared.string_value();
      if (expected != "any" && declared_type_name(supplied->second) != expected) {
        return store::rpc_failure_outcome{.error_code_    = "invalid_argument",
                                          .error_message_ = std::format("input field {} must be a {}", name, expected)};
      }
    }
  }
  const auto additional = fields.find("additional_properties");
  if (additional != fields.end() && !additional->second.bool_value()) {
    for (const auto& [name, ignored] : input.fields()) {
      static_cast<void>(ignored);
      if (required == fields.end() || !required->second.struct_value().fields().contains(name)) {
        // `name` iterates the caller's own input, unlike the `required` field
        // names above drawn from the host-installed contract, and carries no
        // namespace constraint at all. `check_bundle_input` runs only after
        // `contains_unsupported_string` has confirmed the whole input is valid
        // UTF-8, so `name` is safe to echo, but it is not length-bounded — a
        // caller can still supply an oversized undeclared field name, so the
        // echo is bounded here for the same reason the reserved-key echo is.
        return store::rpc_failure_outcome{
            .error_code_    = "invalid_argument",
            .error_message_ = std::format("input field {} is not declared by the bundle", bounded_diagnostic_literal(name))};
      }
    }
  }
  return std::nullopt;
}

} // namespace

auto loopback_token_principal(std::string_view validated_token) -> std::string {
  return std::format("centurion:loopback:token-sha256:{}", crypto::sha256_hex(validated_token));
}

auto semantic_sha256(std::string_view canonical_bytes) -> std::string {
  return crypto::sha256_hex(canonical_bytes);
}

error::error(error_code code, std::string message)
    : error(code, std::move(message), error_options{.retryable_ = default_retryable(code)}) {
}

error::error(error_code code, std::string message, ::google::protobuf::Any typed_detail)
    : error(code, std::move(message),
            error_options{.retryable_ = default_retryable(code), .details_ = {std::move(typed_detail)}}) {
}

error::error(error_code code, std::string message, error_options options)
    : _code(code), _message(std::move(message)), _retryable(options.retryable_), _retry_after(options.retry_after_),
      _metadata(std::move(options.metadata_)), _typed_details(std::move(options.details_)) {
  const error_options candidate{
      .retryable_ = _retryable, .retry_after_ = _retry_after, .metadata_ = _metadata, .details_ = _typed_details};
  if (!valid_error_options(_message, candidate)) {
    _code        = error_code::internal;
    _message     = "service error violated the canonical error contract";
    _retryable   = false;
    _retry_after = std::nullopt;
    _metadata.clear();
    _typed_details.clear();
  }
}

auto error::code() const noexcept -> error_code {
  return _code;
}

auto error::message() const noexcept -> std::string_view {
  return _message;
}

auto error::detail() const -> error_detail {
  error_detail result;
  result.set_code(protobuf_error_code(_code));
  result.set_message(_message);
  result.set_retryable(_retryable);
  if (_retry_after)
    *result.mutable_retry_after() = protobuf_timestamp(*_retry_after);
  for (const auto& [key, value] : _metadata)
    (*result.mutable_metadata())[key] = value;
  for (const auto& detail : _typed_details)
    *result.add_details() = detail;
  return result;
}

run_service::run_service(store::workflow_repository& repository, clock_source clock, notify::run_notifier* notifier,
                         std::chrono::milliseconds poll_interval, store::console_repository* console_repository,
                         store::run_control_repository* control_repository, run_control_signal control_signal,
                         std::string policy_snapshot, std::string budget_snapshot, store::bundle_repository* bundle_repository,
                         admission_probe admission)
    : _repository(std::addressof(repository)), _console_repository(console_repository), _control_repository(control_repository),
      _bundle_repository(bundle_repository), _clock(std::move(clock)), _notifier(notifier), _poll_interval(poll_interval),
      _control_signal(std::move(control_signal)), _policy_snapshot(std::move(policy_snapshot)),
      _budget_snapshot(std::move(budget_snapshot)), _admission(std::move(admission)) {
  if (!_clock) {
    _clock = [] { return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()); };
  }
}

auto run_service::pause_run(const pause_run_request& request, std::string_view principal)
    -> std::expected<pause_run_response, error> {
  auto result =
      admit_control(_control_repository, store::run_control_operation::pause, "PauseRun", request.request_id(),
                    request.console_session_id(), request.run_id(), request.expected_event_sequence(), principal, _clock());
  if (!result)
    return std::unexpected(std::move(result.error()));
  auto converted = protobuf_control_result(*_repository, *result);
  if (!converted)
    return std::unexpected(std::move(converted.error()));
  if (!result->replayed_ && !result->achieved_state_ && _control_signal)
    _control_signal(request.run_id(), run_control_action::pause);
  pause_run_response response;
  *response.mutable_result() = std::move(*converted);
  return response;
}

auto run_service::resume_run(const resume_run_request& request, std::string_view principal)
    -> std::expected<resume_run_response, error> {
  auto result =
      admit_control(_control_repository, store::run_control_operation::resume, "ResumeRun", request.request_id(),
                    request.console_session_id(), request.run_id(), request.expected_event_sequence(), principal, _clock());
  if (!result)
    return std::unexpected(std::move(result.error()));
  auto converted = protobuf_control_result(*_repository, *result);
  if (!converted)
    return std::unexpected(std::move(converted.error()));
  if (!result->replayed_ && !result->achieved_state_ && _control_signal)
    _control_signal(request.run_id(), run_control_action::resume);
  resume_run_response response;
  *response.mutable_result() = std::move(*converted);
  return response;
}

auto run_service::cancel_run(const cancel_run_request& request, std::string_view principal)
    -> std::expected<cancel_run_response, error> {
  auto result =
      admit_control(_control_repository, store::run_control_operation::cancel, "CancelRun", request.request_id(),
                    request.console_session_id(), request.run_id(), request.expected_event_sequence(), principal, _clock());
  if (!result)
    return std::unexpected(std::move(result.error()));
  auto converted = protobuf_control_result(*_repository, *result);
  if (!converted)
    return std::unexpected(std::move(converted.error()));
  if (!result->replayed_ && !result->achieved_state_ && _control_signal)
    _control_signal(request.run_id(), run_control_action::cancel);
  cancel_run_response response;
  *response.mutable_result() = std::move(*converted);
  return response;
}

auto run_service::prepare_run_follow(const prepare_run_follow_request& request, std::string_view principal) const
    -> std::expected<prepare_run_follow_response, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (!is_uuid_v7(request.run_id()) || (!request.console_session_id().empty() && !is_uuid_v7(request.console_session_id())))
    return std::unexpected(error(error_code::invalid_argument, "console_session_id and run_id must be canonical UUIDv7 values"));
  if (_console_repository == nullptr)
    return std::unexpected(error(error_code::unavailable, "console-linked run follow is unavailable"));
  auto run = _console_repository->linked_run(principal, request.console_session_id(), request.run_id());
  if (!run)
    return std::unexpected(service_error(std::move(run.error())));
  if (!*run)
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  if (request.after_sequence() > (**run).last_event_sequence_)
    return std::unexpected(error(error_code::invalid_argument, "after_sequence is beyond the durable run cursor"));
  prepare_run_follow_response response;
  auto*                       directive = response.mutable_result();
  directive->set_console_session_id(request.console_session_id());
  directive->set_run_id(request.run_id());
  directive->set_after_sequence(request.after_sequence());
  directive->set_current_sequence((**run).last_event_sequence_);
  return response;
}

auto run_service::authorize_run_watch(const watch_run_request& request, std::string_view principal) const
    -> std::expected<void, error> {
  if (request.has_console_session_id()) {
    prepare_run_follow_request authorization;
    authorization.set_console_session_id(request.console_session_id());
    authorization.set_run_id(request.run_id());
    authorization.set_after_sequence(request.after_sequence());
    if (auto authorized = prepare_run_follow(authorization, principal); !authorized)
      return std::unexpected(std::move(authorized.error()));
    return {};
  }
  return authorize_run_lineage(request.run_id(), principal);
}

auto run_service::authorize_run_lineage(std::string_view run_id, std::string_view principal) const -> std::expected<void, error> {
  if (_bundle_repository != nullptr) {
    // A bundle-admitted run has no console link, so without this check it would
    // fall through to the ungated baseline surface and every authenticated
    // principal could read another principal's non-console history. The
    // admission row is the run's owner.
    auto admission = _bundle_repository->admission(run_id);
    if (!admission)
      return std::unexpected(service_error(std::move(admission.error())));
    if (*admission && (**admission).principal_ != principal)
      return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  }
  if (_console_repository == nullptr) {
    // Embedded and test compositions attach no console repository, so no
    // console lineage exists to violate; the call stays on the baseline
    // ungated run surface that get_run and a console-less watch occupy.
    return {};
  }
  auto lineage = _console_repository->run_lineage(principal, run_id);
  if (!lineage)
    return std::unexpected(service_error(std::move(lineage.error())));
  // The message and code are byte-identical to the absent-run rejection the
  // callers apply next, so a forbidden run is indistinguishable from one that
  // never existed.
  if (lineage->linked_ && !lineage->owned_)
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  return {};
}

auto run_service::start_run(const start_run_request& request, std::string_view principal)
    -> std::expected<start_run_response, error> {
  if (principal.empty()) {
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  }
  // The same drain refusal as `start_bundle_run`, but necessarily ahead of the
  // ledger rather than behind it: this method performs no in-service replay —
  // `create_run` replays the identity inside its own `BEGIN IMMEDIATE` — so
  // there is no position here that is both after the replay and before the
  // commit. ADR-0050 records that asymmetry and its cost, which is bounded: the
  // refusal writes nothing, so a caller whose start already committed is
  // answered `unavailable` instead of its run id and recovers that run id by
  // retrying the identical identity against the next host, which replays it.
  // What ADR-0048 forbids in this position is a *durable* refusal, which would
  // commit a failure under an identity that had already succeeded and strand it
  // permanently. `create_run`'s `deterministic_failure` is exactly that durable
  // route and is therefore the wrong one for a transient drain.
  admission_lease lease;
  if (_admission) {
    lease = _admission();
    if (!lease)
      return std::unexpected(error(error_code::unavailable, "host is draining and is not accepting new runs"));
  }

  const auto auto_resume = request.has_auto_resume() ? request.auto_resume() : true;
  if (_policy_snapshot.empty() != _budget_snapshot.empty())
    return std::unexpected(error(error_code::invalid_argument, "run admission configuration is incomplete"));
  std::string policy_snapshot = _policy_snapshot;
  std::string budget_snapshot = _budget_snapshot;
  if (_policy_snapshot.empty()) {
    const auto configuration = runtime_policy::resolve_configuration({}, {});
    if (!configuration)
      return std::unexpected(error(error_code::invalid_argument, configuration.error()));
    policy_snapshot = runtime_policy::policy_snapshot_json(*configuration);
    budget_snapshot = runtime_policy::budget_snapshot_json(*configuration);
  }

  // Every deterministic refusal below is computed eagerly, without an early
  // return, and handed to `create_run` as a single optional outcome:
  // `create_run` replays a completed identity before ever consulting it, so an
  // identity that already succeeded can never be answered by a refusal computed
  // here, regardless of whether the predicate that produced it is pure.
  std::optional<store::rpc_failure_outcome> deterministic_failure;
  auto                                      input_json = std::string{"{}"};
  if (contains_non_finite(request.input())) {
    deterministic_failure =
        store::rpc_failure_outcome{.error_code_ = "invalid_argument", .error_message_ = "input numbers must be finite"};
  } else if (contains_unsupported_string(request.input())) {
    // Neither the offending field nor its content is named: a NUL byte or an
    // invalid encoding may sit inside a value a caller intended to keep secret.
    deterministic_failure = store::rpc_failure_outcome{.error_code_    = "invalid_argument",
                                                       .error_message_ = "input must be valid UTF-8 with no embedded NUL bytes"};
  } else {
    auto serialized = message_json(request.input());
    if (!serialized) {
      return std::unexpected(std::move(serialized.error()));
    }
    input_json         = std::move(*serialized);
    auto input_ceiling = admitted_input_byte_ceiling(budget_snapshot);
    if (!input_ceiling) {
      return std::unexpected(std::move(input_ceiling.error()));
    }
    if (input_json.size() > *input_ceiling) {
      deterministic_failure = store::rpc_failure_outcome{.error_code_    = "resource_exhausted",
                                                         .error_message_ = "input exceeds the admitted input byte ceiling"};
    }
  }
  const auto                    semantic_request = canonical_start_run_request(request, auto_resume);
  const auto                    identity = store::rpc_request_identity{.principal_      = std::string(principal),
                                                                       .request_id_     = request.request_id(),
                                                                       .api_version_    = "centurion.v1",
                                                                       .service_        = "centurion.v1.RunService",
                                                                       .method_         = "StartRun",
                                                                       .request_sha256_ = crypto::sha256_hex(semantic_request)};
  static crypto::uuid_v7_source identifiers;
  const auto                    run_id     = identifiers();
  const auto                    event_id   = identifiers();
  const auto                    created_at = _clock();
  auto                          created    = _repository->create_run(
      store::new_workflow_run{
          .id_                    = run_id,
          .definition_id_         = request.workflow_definition_id(),
          .parent_run_id_         = std::nullopt,
          .root_run_id_           = std::nullopt,
          .continued_from_run_id_ = std::nullopt,
          .history_generation_    = 0,
          .parent_command_key_    = std::nullopt,
          .input_json_            = std::move(input_json),
          .policy_snapshot_json_  = std::move(policy_snapshot),
          .budget_snapshot_json_  = std::move(budget_snapshot),
          .auto_resume_           = auto_resume,
          .event_id_              = event_id,
          .correlation_id_        = run_id,
          .started_payload_json_  = {},
          .created_at_            = created_at,
      },
      identity,
      [&request](const store::workflow_definition& definition) -> std::expected<std::string, store::error> {
        ::centurion::v1::RunStartedEvent started;
        *started.mutable_workflow() = protobuf_definition(definition);
        *started.mutable_input()    = request.input();
        auto started_json           = message_json(started);
        if (!started_json) {
          return std::unexpected(store::error(store::error_code::invalid_data, std::string(started_json.error().message())));
        }
        return std::move(*started_json);
      },
      deterministic_failure);
  if (!created) {
    return std::unexpected(translate_durable_failure(std::move(created.error())));
  }

  auto run = protobuf_run(*_repository, *created);
  if (!run) {
    return std::unexpected(std::move(run.error()));
  }
  start_run_response response;
  *response.mutable_run() = std::move(*run);
  return response;
}

auto validate_bundle_input_contract(std::string_view contract_json) -> std::optional<std::string> {
  ::google::protobuf::Struct contract;
  if (auto parsed = parse_json(contract_json, contract, "parse bundle input contract"); !parsed)
    return "input contract is not valid JSON";
  const auto& fields  = contract.fields();
  const auto  version = fields.find("schema_version");
  if (version == fields.end() || version->second.kind_case() != ::google::protobuf::Value::kNumberValue ||
      version->second.number_value() != 1.0)
    return "input contract requires schema_version 1";
  if (const auto additional = fields.find("additional_properties");
      additional == fields.end() || additional->second.kind_case() != ::google::protobuf::Value::kBoolValue)
    return "input contract requires a boolean additional_properties";
  const auto required = fields.find("required");
  if (required == fields.end() || required->second.kind_case() != ::google::protobuf::Value::kStructValue)
    return "input contract requires a required object";
  for (const auto& [name, declared] : required->second.struct_value().fields()) {
    if (declared.kind_case() != ::google::protobuf::Value::kStringValue || !is_declarable_type(declared.string_value()))
      return std::format("input contract declares an unknown type for field {}", name);
    if (reserved_input_key(name))
      return std::format("input contract declares the reserved field {}", name);
  }
  return std::nullopt;
}

auto run_service::start_bundle_run(const start_bundle_run_request& request, std::string_view principal)
    -> std::expected<start_bundle_run_response, error> {
  // Authentication and availability are properties of the caller and the
  // composition, not deterministic decisions about a request, so they are
  // refused before the ledger is touched.
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (_bundle_repository == nullptr)
    return std::unexpected(error(error_code::unavailable, "host-installed workflow bundle admission is not available"));
  if (request.request_id().empty())
    return std::unexpected(error(error_code::invalid_argument, "request_id is required"));

  if (_policy_snapshot.empty() != _budget_snapshot.empty())
    return std::unexpected(error(error_code::invalid_argument, "run admission configuration is incomplete"));
  std::string policy_snapshot = _policy_snapshot;
  std::string budget_snapshot = _budget_snapshot;
  if (_policy_snapshot.empty()) {
    const auto configuration = runtime_policy::resolve_configuration({}, {});
    if (!configuration)
      return std::unexpected(error(error_code::invalid_argument, configuration.error()));
    policy_snapshot = runtime_policy::policy_snapshot_json(*configuration);
    budget_snapshot = runtime_policy::budget_snapshot_json(*configuration);
  }

  const auto auto_resume      = request.has_auto_resume() ? request.auto_resume() : true;
  const auto semantic_request = canonical_start_bundle_run_request(request, auto_resume);
  const auto identity         = store::rpc_request_identity{.principal_      = std::string(principal),
                                                            .request_id_     = request.request_id(),
                                                            .api_version_    = "centurion.v1",
                                                            .service_        = "centurion.v1.RunService",
                                                            .method_         = "StartBundleRun",
                                                            .request_sha256_ = crypto::sha256_hex(semantic_request)};

  // The response correlates a run with the bundle that admitted it, so both
  // halves must be read from the run itself. Projecting the request's own
  // resolution instead would report the version published *now* against a run a
  // different version admitted — reachable whenever a start selecting the
  // published version is replayed across a rollback.
  const auto admitting_bundle = [&](std::string_view admitted_run_id) -> std::expected<::centurion::v1::WorkflowBundle, error> {
    auto admitted = _bundle_repository->admission(admitted_run_id);
    if (!admitted)
      return std::unexpected(service_error(std::move(admitted.error())));
    if (!*admitted)
      return std::unexpected(error(error_code::internal, "bundle-admitted workflow run has no admission record"));
    auto admitting = _bundle_repository->find_by_id((**admitted).bundle_id_);
    if (!admitting)
      return std::unexpected(service_error(std::move(admitting.error())));
    if (!*admitting)
      return std::unexpected(error(error_code::internal, "bundle admission references a missing workflow bundle"));
    auto admitting_state = _bundle_repository->admission_state((**admitting).id_);
    if (!admitting_state)
      return std::unexpected(service_error(std::move(admitting_state.error())));
    if (!*admitting_state)
      return std::unexpected(error(error_code::internal, "host-installed bundle has no admission lifecycle record"));
    return protobuf_bundle(**admitting, **admitting_state);
  };

  // A committed admission is never re-decided, so it replays ahead of every
  // refusal below — every one of them, not only the ones that read mutable
  // host state. The safety here is positional, not a property of purity: which
  // frozen bundle row a "pure" check like check_bundle_input even runs against
  // is itself mutable under use_published_version, so a predicate placed before
  // this replay would be reachable by a completed identity regardless of what
  // it reads. Without this replay, a caller that lost its acknowledgement
  // across a retirement would be answered `conflict` and could never recover
  // the run id the ledger exists to return. See ADR-0048's corrected framing.
  {
    auto replayed = _bundle_repository->replay_start(identity);
    if (!replayed)
      return std::unexpected(service_error(std::move(replayed.error())));
    if (*replayed) {
      auto stored = _repository->run(**replayed);
      if (!stored)
        return std::unexpected(service_error(std::move(stored.error())));
      if (!*stored)
        return std::unexpected(error(error_code::internal, "durable start outcome references a missing workflow run"));
      auto run = protobuf_run(*_repository, **stored);
      if (!run)
        return std::unexpected(std::move(run.error()));
      auto replayed_bundle = admitting_bundle(**replayed);
      if (!replayed_bundle)
        return std::unexpected(std::move(replayed_bundle.error()));
      start_bundle_run_response response;
      *response.mutable_run()    = std::move(*run);
      *response.mutable_bundle() = std::move(*replayed_bundle);
      return response;
    }
  }

  // A drain-aware refusal, and the only refusal here that reads mutable host
  // state. Its position is the safety property (ADR-0048, ADR-0049, ADR-0050):
  // it sits *after* `replay_start` above, so a submission that already
  // committed still replays and still gets its run id back even while this host
  // drains — losing an acknowledgement must never cost a caller the run the
  // ledger exists to return. Only a *fresh* submission reaches this line and is
  // refused.
  //
  // The refusal is deliberately non-durable: nothing is written to the ledger,
  // so the identical request identity is admitted exactly once against the next
  // host that accepts. `unavailable` is the same transient vocabulary the
  // missing-bundle-authority refusal above already uses.
  //
  // The lease is held for the rest of this function rather than probed and
  // dropped. `admission_gate::begin_drain` does not return while a lease is
  // outstanding, so a submission holding one commits durably *before* the host
  // can consider itself quiesced. A boolean probe would leave exactly the
  // window this exists to close.
  admission_lease lease;
  if (_admission) {
    lease = _admission();
    if (!lease)
      return std::unexpected(error(error_code::unavailable, "host is draining and is not accepting new runs"));
  }

  // Every deterministic refusal below commits a durable failure under this
  // identity, so retrying the same identity and input replays exactly this
  // answer while a changed input under it conflicts.
  const auto refuse = [&](std::string_view code, std::string message) -> std::expected<start_bundle_run_response, error> {
    auto refused = _bundle_repository->fail_request(
        identity, store::rpc_failure_outcome{.error_code_ = std::string(code), .error_message_ = std::move(message)}, _clock());
    if (refused)
      return std::unexpected(error(error_code::internal, "durable bundle refusal did not report an outcome"));
    return std::unexpected(translate_durable_failure(std::move(refused.error())));
  };

  if (request.bundle_name().empty())
    return refuse("invalid_argument", "bundle_name is required");
  // A start states exactly one selection. Naming a version and asking for the
  // published one at the same time is ambiguous, and silently preferring either
  // would let a caller believe it pinned a version it did not.
  if (request.use_published_version() && request.bundle_version() != 0U)
    return refuse("invalid_argument", "bundle_version must be unset when use_published_version is set");
  if (!request.use_published_version() && request.bundle_version() == 0U)
    return refuse("invalid_argument", "bundle_version must be greater than zero");

  auto resolved = request.use_published_version() ? _bundle_repository->published(request.bundle_name())
                                                  : _bundle_repository->find(request.bundle_name(), request.bundle_version());
  if (!resolved)
    return std::unexpected(service_error(std::move(resolved.error())));
  // An unknown bundle and one the caller may not start are the same answer, so a
  // start can never be used to discover which bundles a host installed. This is
  // the same rule authorize_run_lineage applies to a run identifier. A name that
  // publishes no version resolves to nothing and lands here too: an unselected
  // workflow is explicitly unavailable rather than served by some other version.
  const auto authorized =
      *resolved && std::ranges::contains((**resolved).identity_.authorized_principals_, std::string(principal));
  if (!authorized)
    return refuse("not_found", "host-installed workflow bundle does not exist");
  const auto& bundle = **resolved;

  // Withdrawal is the same non-leaking answer as absence, for the same reason:
  // whether a host once offered a bundle is not something a refusal may disclose.
  // The schema refuses the admission row too, but a caller must get this answer
  // rather than an opaque constraint failure, and it must be durable so a lost
  // acknowledgement replays the refusal instead of re-deciding it.
  auto state = _bundle_repository->admission_state(bundle.id_);
  if (!state)
    return std::unexpected(service_error(std::move(state.error())));
  if (!*state) {
    // No lifecycle row is a host defect, not a caller error: it commits nothing,
    // exactly as a malformed host-installed contract does, so repairing it does
    // not have to shake off a durable refusal the host caused.
    return std::unexpected(error(error_code::internal, "host-installed bundle has no admission lifecycle record"));
  }
  if (**state == store::bundle_admission_state::retired)
    return refuse("not_found", "host-installed workflow bundle does not exist");

  if (auto malformed = validate_bundle_input_contract(bundle.identity_.input_contract_json_)) {
    // The contract is host-installed, so a malformed one is a host defect rather
    // than a caller error: it is reported, never guessed past, and it commits no
    // durable refusal a later correct installation would be unable to shake off.
    return std::unexpected(
        error(error_code::internal, std::format("host-installed bundle contract is unusable: {}", *malformed)));
  }
  // Encoding is checked before any predicate below is allowed to name or echo
  // caller-supplied content. `reserved_input_key` matches on a `centurion.`
  // *prefix*; everything after it is an arbitrary, unbounded, caller-controlled
  // suffix, not host vocabulary — so the reserved-key refusal that names the
  // matched key is safe to emit only once this check has already guaranteed
  // that key is valid UTF-8 with no embedded NUL byte. (`console_session_id`,
  // the other reserved key, is genuinely host-namespace vocabulary either way.)
  // This predicate does not itself name an offending field or echo content, so
  // it is safe to run first regardless of ordering among the others.
  if (contains_unsupported_string(request.input()))
    return refuse("invalid_argument", "input must be valid UTF-8 with no embedded NUL bytes");
  if (auto spoofed = find_reserved_key(request.input()))
    return refuse("invalid_argument",
                  std::format("input must not carry the reserved key {}", bounded_diagnostic_literal(*spoofed)));
  if (contains_non_finite(request.input()))
    return refuse("invalid_argument", "input numbers must be finite");
  {
    ::google::protobuf::Struct contract;
    if (auto parsed = parse_json(bundle.identity_.input_contract_json_, contract, "parse bundle input contract"); !parsed)
      return std::unexpected(std::move(parsed.error()));
    if (auto rejected = check_bundle_input(contract, request.input()))
      return refuse(rejected->error_code_, rejected->error_message_);
  }

  auto input_json = message_json(request.input());
  if (!input_json)
    return std::unexpected(std::move(input_json.error()));
  auto input_byte_ceiling = admitted_input_byte_ceiling(budget_snapshot);
  if (!input_byte_ceiling)
    return std::unexpected(std::move(input_byte_ceiling.error()));
  if (input_json->size() > *input_byte_ceiling)
    return refuse("resource_exhausted", "input exceeds the admitted input byte ceiling");

  static crypto::uuid_v7_source identifiers;
  const auto                    run_id     = identifiers();
  const auto                    event_id   = identifiers();
  const auto                    created_at = _clock();
  auto                          created    = _repository->create_run(
      store::new_workflow_run{
          .id_                    = run_id,
          .definition_id_         = bundle.definition_id_,
          .parent_run_id_         = std::nullopt,
          .root_run_id_           = std::nullopt,
          .continued_from_run_id_ = std::nullopt,
          .history_generation_    = 0,
          .parent_command_key_    = std::nullopt,
          .input_json_            = std::move(*input_json),
          .policy_snapshot_json_  = std::move(policy_snapshot),
          .budget_snapshot_json_  = std::move(budget_snapshot),
          .auto_resume_           = auto_resume,
          .event_id_              = event_id,
          .correlation_id_        = run_id,
          .started_payload_json_  = {},
          .created_at_            = created_at,
      },
      identity,
      [&request](const store::workflow_definition& definition) -> std::expected<std::string, store::error> {
        ::centurion::v1::RunStartedEvent started;
        *started.mutable_workflow() = protobuf_definition(definition);
        *started.mutable_input()    = request.input();
        auto started_json           = message_json(started);
        if (!started_json)
          return std::unexpected(store::error(store::error_code::invalid_data, std::string(started_json.error().message())));
        return std::move(*started_json);
      },
      std::nullopt, store::new_bundle_admission{.bundle_id_ = bundle.id_, .principal_ = std::string(principal)});
  if (!created)
    return std::unexpected(translate_durable_failure(std::move(created.error())));

  auto run = protobuf_run(*_repository, *created);
  if (!run)
    return std::unexpected(std::move(run.error()));
  // Read back through the run's own admission rather than reusing `bundle`.
  // For a freshly admitted run the two are the same row; for a run `create_run`
  // replayed under a raced identity they are not, and the run is authoritative.
  auto admitted_bundle = admitting_bundle(created->id_);
  if (!admitted_bundle)
    return std::unexpected(std::move(admitted_bundle.error()));
  start_bundle_run_response response;
  *response.mutable_run()    = std::move(*run);
  *response.mutable_bundle() = std::move(*admitted_bundle);
  return response;
}

auto run_service::list_bundles(const list_workflow_bundles_request& request, std::string_view principal) const
    -> std::expected<list_workflow_bundles_response, error> {
  if (principal.empty())
    return std::unexpected(error(error_code::unauthenticated, "authenticated principal is required"));
  if (_bundle_repository == nullptr)
    return std::unexpected(error(error_code::unavailable, "host-installed workflow bundle admission is not available"));
  constexpr std::uint32_t default_page_size = 50U;
  constexpr std::uint32_t maximum_page_size = 100U;
  auto page_size = request.has_page() && request.page().page_size() != 0U ? request.page().page_size() : default_page_size;
  if (page_size > maximum_page_size)
    page_size = maximum_page_size;
  const auto cursor = request.has_page() && !request.page().page_token().empty()
                          ? std::optional<std::string_view>{request.page().page_token()}
                          : std::nullopt;
  // One row beyond the page proves whether a continuation exists without a
  // second query and without disclosing a count.
  auto bundles = _bundle_repository->authorized_bundles(principal, cursor, page_size + 1U);
  if (!bundles)
    return std::unexpected(service_error(std::move(bundles.error())));
  list_workflow_bundles_response response;
  const auto                     has_more = bundles->size() > page_size;
  if (has_more)
    bundles->resize(page_size);
  for (const auto& entry : *bundles)
    *response.add_bundles() = protobuf_bundle(entry.bundle_, entry.state_);
  if (has_more && !bundles->empty())
    response.mutable_page()->set_next_page_token(bundles->back().bundle_.id_);
  return response;
}

auto run_service::list_executions(const list_run_executions_request& request, std::string_view principal) const
    -> std::expected<list_run_executions_response, error> {
  if (request.run_id().empty()) {
    return std::unexpected(error(error_code::invalid_argument, "run_id is required"));
  }
  // The same gate and the same not-found as GetRun, before any read, so
  // inspection cannot become an existence oracle either.
  if (auto authorized = authorize_run_lineage(request.run_id(), principal); !authorized)
    return std::unexpected(std::move(authorized.error()));
  auto stored = _repository->run(request.run_id());
  if (!stored) {
    return std::unexpected(service_error(std::move(stored.error())));
  }
  if (!*stored) {
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  }
  constexpr std::uint32_t default_page_size = 50U;
  constexpr std::uint32_t maximum_page_size = 100U;
  auto page_size = request.has_page() && request.page().page_size() != 0U ? request.page().page_size() : default_page_size;
  if (page_size > maximum_page_size)
    page_size = maximum_page_size;
  const auto cursor = request.has_page() && !request.page().page_token().empty()
                          ? std::optional<std::string_view>{request.page().page_token()}
                          : std::nullopt;
  // One row beyond the page proves whether a continuation exists.
  auto rows = _repository->executions(request.run_id(), cursor, page_size + 1U);
  if (!rows)
    return std::unexpected(service_error(std::move(rows.error())));
  list_run_executions_response response;
  const auto                   has_more = rows->size() > page_size;
  if (has_more)
    rows->resize(page_size);
  constexpr std::string_view provider_prefix = "provider.agent.";
  for (const auto& row : *rows) {
    auto* out = response.add_executions();
    out->set_execution_id(row.id_);
    out->set_activity_id(row.activity_id_);
    out->set_attempt_id(row.attempt_id_);
    if (row.workspace_id_)
      out->set_workspace_id(*row.workspace_id_);
    out->set_kind(row.kind_);
    out->set_policy_entry(row.policy_entry_name_);
    out->set_policy_digest(row.policy_digest_);
    if (row.kind_ == "provider_agent" && row.policy_entry_name_.starts_with(provider_prefix))
      out->set_vendor(row.policy_entry_name_.substr(provider_prefix.size()));
    if (row.model_)
      out->set_model(*row.model_);
    if (row.process_group_)
      out->set_process_group(*row.process_group_);
    *out->mutable_started_at() = protobuf_timestamp(row.started_at_);
    if (row.completed_at_)
      *out->mutable_completed_at() = protobuf_timestamp(*row.completed_at_);
    if (row.terminal_class_)
      out->set_terminal_class(*row.terminal_class_);
    if (row.exit_status_)
      out->set_exit_status(*row.exit_status_);
    if (row.termination_signal_)
      out->set_termination_signal(*row.termination_signal_);
    out->set_standard_output_bytes(row.standard_output_bytes_);
    out->set_standard_error_bytes(row.standard_error_bytes_);
    out->set_output_truncated(row.output_truncated_);
    out->set_error_truncated(row.error_truncated_);
    out->set_termination_unconfirmed(row.termination_unconfirmed_);
    if (row.usage_json_)
      out->set_usage_json(*row.usage_json_);
    if (row.transcript_artifact_id_)
      out->set_transcript_artifact_id(*row.transcript_artifact_id_);
    if (row.transcript_staged_key_)
      out->set_transcript_staged_key(*row.transcript_staged_key_);
    out->set_network_access(row.network_access_);
  }
  if (has_more && !rows->empty())
    response.mutable_page()->set_next_page_token(rows->back().id_);
  return response;
}

auto run_service::get_run(const get_run_request& request, std::string_view principal) const
    -> std::expected<get_run_response, error> {
  if (request.run_id().empty()) {
    return std::unexpected(error(error_code::invalid_argument, "run_id is required"));
  }
  // Gate before the existence read: a run claimed by a console the principal
  // does not own must project as the byte-identical not-found an absent run
  // gives, so GetRun cannot become the existence oracle WatchRun already
  // denies (ADR-0032, decision 820).
  if (auto authorized = authorize_run_lineage(request.run_id(), principal); !authorized)
    return std::unexpected(std::move(authorized.error()));
  auto stored = _repository->run(request.run_id());
  if (!stored) {
    return std::unexpected(service_error(std::move(stored.error())));
  }
  if (!*stored) {
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  }
  auto run = protobuf_run(*_repository, **stored);
  if (!run) {
    return std::unexpected(std::move(run.error()));
  }
  get_run_response response;
  *response.mutable_run() = std::move(*run);
  return response;
}

auto run_service::watch_run(const watch_run_request& request, std::string_view principal) const
    -> std::expected<std::vector<watch_run_response>, error> {
  if (request.run_id().empty()) {
    return std::unexpected(error(error_code::invalid_argument, "run_id is required"));
  }
  if (!request.replay_only()) {
    // Delegate to follow_run with a collecting sink.  Blocks until the run
    // reaches a terminal state.  Documented as buffering; intended for
    // short-lived runs.
    std::vector<watch_run_response> collected;
    std::stop_source                follow_stop;
    auto                            followed = follow_run(
        request,
        [&collected](const watch_run_response& r) {
          collected.push_back(r);
          return true;
        },
        follow_stop.get_token(), principal);
    if (!followed) {
      return std::unexpected(std::move(followed.error()));
    }
    return collected;
  }
  if (auto authorized = authorize_run_watch(request, principal); !authorized)
    return std::unexpected(std::move(authorized.error()));
  auto run = _repository->run(request.run_id());
  if (!run) {
    return std::unexpected(service_error(std::move(run.error())));
  }
  if (!*run) {
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  }
  auto stored_events = _repository->events(request.run_id(), request.after_sequence());
  if (!stored_events) {
    return std::unexpected(service_error(std::move(stored_events.error())));
  }

  std::vector<watch_run_response> responses;
  responses.reserve(stored_events->size());
  for (const auto& stored_event : *stored_events) {
    auto event = protobuf_event(stored_event);
    if (!event) {
      return std::unexpected(std::move(event.error()));
    }
    auto& response            = responses.emplace_back();
    *response.mutable_event() = std::move(*event);
  }
  return responses;
}

auto run_service::follow_run(const watch_run_request& request, const event_sink& sink, std::stop_token stop,
                             std::string_view principal) const -> std::expected<void, error> {
  if (request.run_id().empty()) {
    return std::unexpected(error(error_code::invalid_argument, "run_id is required"));
  }
  if (!sink) {
    return std::unexpected(error(error_code::invalid_argument, "event sink is required"));
  }
  if (_notifier == nullptr && _poll_interval <= std::chrono::milliseconds::zero()) {
    return std::unexpected(error(error_code::invalid_argument, "poll interval must be positive"));
  }
  if (auto authorized = authorize_run_watch(request, principal); !authorized)
    return std::unexpected(std::move(authorized.error()));
  // Validate the run exists BEFORE any sink call (not_found/invalid_argument
  // must be returned without invoking the sink — scenario 1506).
  auto run_check = _repository->run(request.run_id());
  if (!run_check) {
    return std::unexpected(service_error(std::move(run_check.error())));
  }
  if (!*run_check) {
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  }

  // Dual-path (decision 794): when a notifier is attached the follow migrates
  // onto the bounded replay-to-live adapter that WatchConsole already uses. When
  // no notifier is present the run stays on the hand-rolled poll loop below,
  // retained verbatim so the poll callers (run_control_console_bridge, ingress)
  // observe byte-identical behavior. The two paths coexist; the notifier's
  // presence — not the request — selects between them.
  if (_notifier != nullptr) {
    return follow_run_streamed(request, sink, std::move(stop));
  }

  // --- Poll fallback (no notifier): hand-rolled replay-to-live loop, verbatim. ---
  // Establish the per-run subscription BEFORE the initial store replay.
  // This is load-bearing: a publish that arrives during or immediately after
  // the initial replay updates the HWM while the subscription is active, so
  // the subsequent wait() call returns immediately rather than blocking until
  // the next independent hint.  See run_notifier::wait() Doxygen for the full
  // usage contract.
  std::optional<notify::registration> run_reg;
  if (_notifier != nullptr) {
    run_reg = _notifier->subscribe_run(request.run_id(), [](std::string_view, std::uint64_t) {});
  }

  auto consumed_events = daemon::replay_to_live(
      request.after_sequence(),
      [&](std::uint64_t cursor) -> std::expected<daemon::replay_page<store::workflow_event>, error> {
        auto stored_events = _repository->events(request.run_id(), cursor);
        if (!stored_events) {
          return std::unexpected(service_error(std::move(stored_events.error())));
        }
        return daemon::replay_page<store::workflow_event>{.items = std::move(*stored_events), .has_more = false};
      },
      [&](std::uint64_t cursor, const store::workflow_event& stored_event) -> std::expected<void, error> {
        auto event_proto = protobuf_event(stored_event);
        if (!event_proto) {
          return std::unexpected(std::move(event_proto.error()));
        }
        watch_run_response response;
        *response.mutable_event() = std::move(*event_proto);
        if (!sink(response)) {
          return std::unexpected(error(error_code::resource_exhausted,
                                       std::format("run consumer buffer is exhausted; resume after_sequence={}", cursor)));
        }
        return {};
      },
      [](const store::workflow_event& stored_event) { return stored_event.sequence_; },
      [](const store::workflow_event& stored_event, std::uint64_t) { return !is_terminal_event(stored_event.event_type_); },
      [&](std::uint64_t cursor, std::stop_token stop_token) -> std::expected<bool, error> {
        if (stop_token.stop_requested()) {
          return false;
        }
        auto current = _repository->run(request.run_id());
        if (!current) {
          return std::unexpected(service_error(std::move(current.error())));
        }
        if (!*current) {
          return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
        }
        if (is_terminal_status((**current).status_) && (**current).last_event_sequence_ <= cursor) {
          return false;
        }

        if (_notifier != nullptr) {
          auto hint = _notifier->wait(request.run_id(), cursor, stop_token);
          return hint.has_value();
        }
        auto remaining = _poll_interval;
        while (remaining > std::chrono::milliseconds::zero() && !stop_token.stop_requested()) {
          const auto chunk = std::min(remaining, std::chrono::milliseconds{5});
          std::this_thread::sleep_for(chunk);
          remaining -= chunk;
        }
        if (!stop_token.stop_requested() && request.include_keepalives()) {
          watch_run_response response;
          response.mutable_keepalive()->set_last_sequence(cursor);
          if (!sink(response)) {
            return std::unexpected(error(error_code::resource_exhausted,
                                         std::format("run consumer buffer is exhausted; resume after_sequence={}", cursor)));
          }
        }
        return !stop_token.stop_requested();
      },
      false, stop);

  if (!consumed_events) {
    return std::unexpected(std::move(consumed_events.error()));
  }
  return {};
}

auto run_service::follow_run_streamed(const watch_run_request& request, const event_sink& sink, std::stop_token stop) const
    -> std::expected<void, error> {
  using stream = daemon::bounded_replay_stream<run_watch_delivery>;

  const std::string run_id = request.run_id();

  // Bridges the domain classification of a failing durable read out of the
  // adapter's typed-failure boundary; written on the read that fails and read
  // only after the producer has joined, so no lock is required.
  std::optional<error> captured_domain_error;
  // A refused delivery is authoritative and resumable. It is tracked out of band
  // rather than inferred from the adapter's terminal status: the adapter reports
  // a sink refusal as `cancelled`, indistinguishable there from a caller stop.
  // The last cursor the sink accepted is the gap-free resume point, matching the
  // pre-migration "run consumer buffer is exhausted" refusal exactly.
  bool          consumer_rejected = false;
  std::uint64_t accepted_cursor   = request.after_sequence();

  const daemon::bounded_stream_limits limits{
      .maximum_queued_items_ = 256U,
      // The WatchRun wire bound caps one response at 1 MiB (rpc_semantics); this
      // ceiling sits well above it so a single valid event never trips the
      // non-resumable item_too_large gate, mirroring WatchConsole's headroom.
      .maximum_queued_bytes_ = 8U * 1024U * 1024U,
      .replay_batch_items_   = 256U,
      // Immediate notifier callbacks are the fast path. The same bounded
      // interval used by the no-notifier fallback is also the durable
      // high-water recheck, so a coalesced or missed hint cannot strand later
      // committed events behind the first observed sequence.
      .keepalive_interval_ = std::max(_poll_interval, std::chrono::milliseconds{1}),
  };

  stream watcher_stream(
      limits,
      // subscribe_source: wrap run_notifier::subscribe_run, established before the
      // first durable read so a commit landing in the handoff window is observed.
      // Unlike WatchConsole no durable-recheck poller is needed: every run commit
      // publishes an in-process hint through the store's post-commit hook (the
      // listener wires that hook onto both the workflow and run-control
      // repositories), so there is no hint-less commit path for a run to strand.
      // The registration's destructor synchronously fences in-flight hints.
      [this, run_id](stream::hint_callback hint) -> std::expected<stream::subscription, daemon::stream_error> {
        auto registration = std::make_shared<notify::registration>(
            _notifier->subscribe_run(run_id, [hint](std::string_view, std::uint64_t sequence) { hint(sequence); }));
        return std::static_pointer_cast<void>(registration);
      },
      // high_water_source: read the durable run head after subscription, clamped
      // up to the caller's resume cursor. The pre-migration ungated run surface
      // treats a resume at or past the durable head as "already caught up" rather
      // than an error — it completes promptly when the run is terminal (via the
      // completion_source below) and waits for new commits otherwise. WatchConsole
      // rejects such a cursor upstream in PrepareRunFollow; the run surface without
      // a console does not, so the clamp preserves that exact behavior instead of
      // letting the adapter's cursor-ahead guard surface an invalid_cursor.
      [&]() -> std::expected<daemon::stream_cursor, daemon::stream_error> {
        auto current = _repository->run(run_id);
        if (!current) {
          captured_domain_error = service_error(std::move(current.error()));
          return std::unexpected(
              daemon::make_stream_error(daemon::stream_error_code::source_failure, "run high-water read failed"));
        }
        if (!*current) {
          captured_domain_error = error(error_code::not_found, "workflow run does not exist");
          return std::unexpected(
              daemon::make_stream_error(daemon::stream_error_code::source_failure, "workflow run does not exist"));
        }
        return std::max<daemon::stream_cursor>((**current).last_event_sequence_, request.after_sequence());
      },
      // replay_source: read a bounded, fully projected page in (after, through].
      // The Protobuf projection runs here, on the producer's connection, so the
      // consumer never touches the store and cannot race the producer's reads.
      [&](daemon::stream_cursor after, daemon::stream_cursor through,
          std::size_t maximum) -> std::expected<std::vector<run_watch_delivery>, daemon::stream_error> {
        auto stored_events = _repository->events(run_id, after);
        if (!stored_events) {
          captured_domain_error = service_error(std::move(stored_events.error()));
          return std::unexpected(
              daemon::make_stream_error(daemon::stream_error_code::source_failure, "run event replay read failed"));
        }
        std::vector<run_watch_delivery> items;
        items.reserve(std::min(maximum, stored_events->size()));
        for (const auto& stored_event : *stored_events) {
          if (stored_event.sequence_ > through || items.size() >= maximum) {
            break; // Events are ascending; stop at the requested high-water or the page bound.
          }
          auto event_proto = protobuf_event(stored_event);
          if (!event_proto) {
            captured_domain_error = std::move(event_proto.error());
            return std::unexpected(
                daemon::make_stream_error(daemon::stream_error_code::source_failure, "run event projection failed"));
          }
          watch_run_response response;
          *response.mutable_event() = std::move(*event_proto);
          const auto bytes          = response.ByteSizeLong();
          const auto terminal       = is_terminal_event(stored_event.event_type_);
          items.push_back(run_watch_delivery{
              .response_ = std::move(response), .sequence_ = stored_event.sequence_, .terminal_ = terminal, .bytes_ = bytes});
        }
        return items;
      },
      [](const run_watch_delivery& delivery) -> daemon::stream_cursor { return delivery.sequence_; },
      [](const run_watch_delivery& delivery) -> std::size_t { return delivery.bytes_; },
      [](const run_watch_delivery& delivery) -> bool { return delivery.terminal_; },
      // completion_source — the load-bearing terminal shortcut, mapped verbatim
      // from the pre-migration wait callback: the source can never advance past
      // `delivered` once the run is terminal and its durable head is at or below
      // the delivered cursor. Without it a resume at or past a terminal run would
      // idle to the horizon before reporting a clean close. This is one bounded
      // single-row run read per producer wake, run off the adapter's lock.
      [this, run_id](daemon::stream_cursor delivered) -> bool {
        auto current = _repository->run(run_id);
        if (!current || !*current) {
          // Indeterminate; the adapter re-asks after the next hint. Run existence
          // was already gated at stream start and run rows are not deleted mid-follow.
          return false;
        }
        return is_terminal_status((**current).status_) && (**current).last_event_sequence_ <= delivered;
      });

  const auto watched = watcher_stream.run(
      request.after_sequence(),
      [&](const daemon::stream_record<run_watch_delivery>& record) -> bool {
        if (record.kind_ == daemon::stream_record_kind::keepalive) {
          if (!request.include_keepalives()) {
            return true;
          }
          watch_run_response response;
          response.mutable_keepalive()->set_last_sequence(record.cursor_);
          if (!sink(response)) {
            consumer_rejected = true;
            return false;
          }
          return true;
        }
        if (!sink(record.item_->response_)) {
          consumer_rejected = true;
          return false;
        }
        accepted_cursor = record.cursor_;
        return true;
      },
      stop, std::chrono::steady_clock::now() + run_watch_horizon);

  if (consumer_rejected) {
    return std::unexpected(error(error_code::resource_exhausted,
                                 std::format("run consumer buffer is exhausted; resume after_sequence={}", accepted_cursor)));
  }
  if (!watched) {
    // A cancelled stream the caller actually requested is a clean close, matching
    // the pre-migration poll loop that returned success once its stop was set.
    if (watched.error().code() == daemon::stream_error_code::cancelled && stop.stop_requested()) {
      return {};
    }
    return std::unexpected(run_watch_stream_error(std::move(watched.error()), std::move(captured_domain_error)));
  }
  return {};
}

} // namespace centurion::service
