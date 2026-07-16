#include "run_service.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <format>
#include <google/protobuf/util/json_util.h>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

import centurion.identity;
import centurion.notify;
import centurion.store;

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
  while ((bytes.size() % 64U) != 56U) {
    bytes.push_back(0U);
  }
  for (auto shift = 56; shift >= 0; shift -= 8) {
    bytes.push_back(static_cast<std::uint8_t>(bit_length >> static_cast<unsigned>(shift)));
  }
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
      const auto sum1       = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
      const auto choose     = (e & f) ^ ((~e) & g);
      const auto temporary1 = h + sum1 + choose + sha256_constants[index] + words[index];
      const auto sum0       = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
      const auto majority   = (a & b) ^ (a & c) ^ (b & c);
      const auto temporary2 = sum0 + majority;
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

auto service_error(store::error failure) -> error {
  switch (failure.code()) {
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
  case error_code::invalid_argument:
    return ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT;
  case error_code::not_found:
    return ::centurion::v1::ERROR_CODE_NOT_FOUND;
  case error_code::already_exists:
    return ::centurion::v1::ERROR_CODE_ALREADY_EXISTS;
  case error_code::conflict:
    return ::centurion::v1::ERROR_CODE_CONFLICT;
  case error_code::failed_precondition:
    return ::centurion::v1::ERROR_CODE_FAILED_PRECONDITION;
  case error_code::resource_exhausted:
    return ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED;
  case error_code::unavailable:
    return ::centurion::v1::ERROR_CODE_UNAVAILABLE;
  case error_code::cancelled:
    return ::centurion::v1::ERROR_CODE_CANCELLED;
  case error_code::internal:
    return ::centurion::v1::ERROR_CODE_INTERNAL;
  }
  std::unreachable();
}

auto service_error(const store::rpc_failure_outcome& failure) -> error {
  const auto code = failure.error_code_ == "invalid_argument"      ? error_code::invalid_argument
                    : failure.error_code_ == "not_found"           ? error_code::not_found
                    : failure.error_code_ == "already_exists"      ? error_code::already_exists
                    : failure.error_code_ == "conflict"            ? error_code::conflict
                    : failure.error_code_ == "failed_precondition" ? error_code::failed_precondition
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
    return std::unexpected(error(error_code::invalid_argument, "authenticated principal is required"));
  if (!is_uuid_v7(request_id) || !is_uuid_v7(console_session_id) || !is_uuid_v7(run_id))
    return std::unexpected(
        error(error_code::invalid_argument, "request_id, console_session_id, and run_id must be canonical UUIDv7 values"));

  static identity::uuid_v7_source identifiers;
  const auto                      semantic = canonical_control_request(console_session_id, run_id, expected_event_sequence);
  auto                            result   = repository->control(store::run_control_request{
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
                                   .request_sha256_ = sha256(semantic)},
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

} // namespace

auto loopback_token_principal(std::string_view validated_token) -> std::string {
  return std::format("centurion:loopback:token-sha256:{}", sha256(validated_token));
}

auto semantic_sha256(std::string_view canonical_bytes) -> std::string {
  return sha256(canonical_bytes);
}

error::error(error_code code, std::string message) : _code(code), _message(std::move(message)) {
}

error::error(error_code code, std::string message, ::google::protobuf::Any typed_detail)
    : _code(code), _message(std::move(message)), _typed_detail(std::move(typed_detail)) {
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
  if (_typed_detail)
    *result.add_details() = *_typed_detail;
  return result;
}

run_service::run_service(store::workflow_repository& repository, clock_source clock, notify::run_notifier* notifier,
                         std::chrono::milliseconds poll_interval, store::console_repository* console_repository,
                         store::run_control_repository* control_repository, run_control_signal control_signal)
    : _repository(std::addressof(repository)), _console_repository(console_repository), _control_repository(control_repository),
      _clock(std::move(clock)), _notifier(notifier), _poll_interval(poll_interval), _control_signal(std::move(control_signal)) {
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
    return std::unexpected(error(error_code::invalid_argument, "authenticated principal is required"));
  if (!is_uuid_v7(request.console_session_id()) || !is_uuid_v7(request.run_id()))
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

auto run_service::start_run(const start_run_request& request, std::string_view principal)
    -> std::expected<start_run_response, error> {
  if (principal.empty()) {
    return std::unexpected(error(error_code::invalid_argument, "authenticated principal is required"));
  }
  const auto auto_resume = request.has_auto_resume() ? request.auto_resume() : true;

  const auto has_non_finite_input = contains_non_finite(request.input());
  auto       input_json           = std::string{"{}"};
  if (!has_non_finite_input) {
    auto serialized = message_json(request.input());
    if (!serialized) {
      return std::unexpected(std::move(serialized.error()));
    }
    input_json = std::move(*serialized);
  }
  const auto                      semantic_request = canonical_start_run_request(request, auto_resume);
  const auto                      identity         = store::rpc_request_identity{.principal_      = std::string(principal),
                                                                                 .request_id_     = request.request_id(),
                                                                                 .api_version_    = "centurion.v1",
                                                                                 .service_        = "centurion.v1.RunService",
                                                                                 .method_         = "StartRun",
                                                                                 .request_sha256_ = sha256(semantic_request)};
  static identity::uuid_v7_source identifiers;
  const auto                      run_id     = identifiers();
  const auto                      event_id   = identifiers();
  const auto                      created_at = _clock();
  auto                            created    = _repository->create_run(
      store::new_workflow_run{
          .id_                    = run_id,
          .definition_id_         = request.workflow_definition_id(),
          .parent_run_id_         = std::nullopt,
          .root_run_id_           = std::nullopt,
          .continued_from_run_id_ = std::nullopt,
          .history_generation_    = 0,
          .parent_command_key_    = std::nullopt,
          .input_json_            = std::move(input_json),
          .policy_snapshot_json_  = "{}",
          .budget_snapshot_json_  = "{}",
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
      has_non_finite_input ? std::optional<store::rpc_failure_outcome>{store::rpc_failure_outcome{
                                 .error_code_ = "invalid_argument", .error_message_ = "input numbers must be finite"}}
                           : std::nullopt);
  if (!created) {
    auto failure = service_error(std::move(created.error()));
    if (failure.code() == error_code::conflict)
      return std::unexpected(std::move(failure));
    if (failure.code() == error_code::failed_precondition && failure.message().find('\n') != std::string_view::npos) {
      const auto split = failure.message().find('\n');
      return std::unexpected(
          service_error(store::rpc_failure_outcome{.error_code_    = std::string(failure.message().substr(0, split)),
                                                   .error_message_ = std::string(failure.message().substr(split + 1))}));
    }
    return std::unexpected(std::move(failure));
  }

  auto run = protobuf_run(*_repository, *created);
  if (!run) {
    return std::unexpected(std::move(run.error()));
  }
  start_run_response response;
  *response.mutable_run() = std::move(*run);
  return response;
}

auto run_service::get_run(const get_run_request& request) const -> std::expected<get_run_response, error> {
  if (request.run_id().empty()) {
    return std::unexpected(error(error_code::invalid_argument, "run_id is required"));
  }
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
  if (request.has_console_session_id()) {
    prepare_run_follow_request authorization;
    authorization.set_console_session_id(request.console_session_id());
    authorization.set_run_id(request.run_id());
    authorization.set_after_sequence(request.after_sequence());
    if (auto authorized = prepare_run_follow(authorization, principal); !authorized)
      return std::unexpected(std::move(authorized.error()));
  }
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
  if (request.has_console_session_id()) {
    prepare_run_follow_request authorization;
    authorization.set_console_session_id(request.console_session_id());
    authorization.set_run_id(request.run_id());
    authorization.set_after_sequence(request.after_sequence());
    if (auto authorized = prepare_run_follow(authorization, principal); !authorized)
      return std::unexpected(std::move(authorized.error()));
  }
  // Validate the run exists BEFORE any sink call (not_found/invalid_argument
  // must be returned without invoking the sink — scenario 1506).
  auto run_check = _repository->run(request.run_id());
  if (!run_check) {
    return std::unexpected(service_error(std::move(run_check.error())));
  }
  if (!*run_check) {
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  }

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

  std::uint64_t cursor = request.after_sequence();

  while (true) {
    if (stop.stop_requested()) {
      return {};
    }

    auto stored_events = _repository->events(request.run_id(), cursor);
    if (!stored_events) {
      return std::unexpected(service_error(std::move(stored_events.error())));
    }

    for (const auto& stored_event : *stored_events) {
      if (stop.stop_requested()) {
        return {};
      }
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
      cursor = stored_event.sequence_;
      if (is_terminal_event(stored_event.event_type_)) {
        return {};
      }
    }

    if (stop.stop_requested()) {
      return {};
    }

    // A caller may resume from a cursor that already includes the terminal
    // event. In that case there is nothing to deliver and no future commit to
    // wake a notifier or polling follower, so terminate from the projection.
    auto current = _repository->run(request.run_id());
    if (!current) {
      return std::unexpected(service_error(std::move(current.error())));
    }
    if (!*current) {
      return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
    }
    if (is_terminal_status((**current).status_) && (**current).last_event_sequence_ <= cursor) {
      return {};
    }

    if (_notifier != nullptr) {
      // Hint-driven: block until a hint arrives for this run or stop is requested.
      auto hint = _notifier->wait(request.run_id(), cursor, stop);
      if (!hint.has_value()) {
        // Stop requested or notifier quiesced — exit cleanly.
        return {};
      }
    } else {
      // Poll fallback: sleep for the configured interval in short chunks so
      // that stop requests are honoured promptly without requiring a
      // condition-variable / stop_callback setup.
      auto remaining = _poll_interval;
      while (remaining > std::chrono::milliseconds::zero() && !stop.stop_requested()) {
        const auto chunk = std::min(remaining, std::chrono::milliseconds{5});
        std::this_thread::sleep_for(chunk);
        remaining -= chunk;
      }
      if (stop.stop_requested()) {
        return {};
      }
    }
  }
}

} // namespace centurion::service
