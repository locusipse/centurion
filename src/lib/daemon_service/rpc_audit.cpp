/**
 * @file
 * @brief Implements canonical RPC audit recording and redaction.
 *
 * Calls record bounded transport, principal, operation, outcome, and timing evidence through the store audit repository
 * while excluding payloads and secrets according to operation semantics.
 * @see rpc_audit.hpp
 * @see rpc_semantics.hpp
 */
#include "rpc_audit.hpp"

#include <array>
#include <memory>
#include <utility>

import centurion.crypto;
import centurion.store;

namespace centurion::service {
namespace {

// Split a fully qualified operation name ("pkg.Svc.Method") into its service and
// method halves at the final dot. A name with no dot records an empty method.
auto split_operation_name(std::string_view name) -> std::pair<std::string, std::string> {
  const auto dot = name.rfind('.');
  if (dot == std::string_view::npos)
    return {std::string(name), std::string{}};
  return {std::string(name.substr(0, dot)), std::string(name.substr(dot + 1U))};
}

// Canonical lowercase status token for one classified service error. The tokens
// match the durable column's grammar (`[a-z0-9_.-]`) and stay stable across releases.
auto status_token(error_code code) -> std::string {
  switch (code) {
  case error_code::unauthenticated:
    return "unauthenticated";
  case error_code::permission_denied:
    return "permission_denied";
  case error_code::invalid_argument:
    return "invalid_argument";
  case error_code::not_found:
    return "not_found";
  case error_code::already_exists:
    return "already_exists";
  case error_code::conflict:
    return "conflict";
  case error_code::aborted:
    return "aborted";
  case error_code::failed_precondition:
    return "failed_precondition";
  case error_code::resource_exhausted:
    return "resource_exhausted";
  case error_code::unavailable:
    return "unavailable";
  case error_code::deadline_exceeded:
    return "deadline_exceeded";
  case error_code::cancelled:
    return "cancelled";
  case error_code::internal:
    return "internal";
  }
  return "internal";
}

auto store_transport(audit_transport transport) -> store::rpc_audit_transport {
  switch (transport) {
  case audit_transport::embedded:
    return store::rpc_audit_transport::embedded;
  case audit_transport::loopback:
    return store::rpc_audit_transport::loopback;
  case audit_transport::grpc_in_process:
    return store::rpc_audit_transport::grpc_in_process;
  case audit_transport::unix:
    return store::rpc_audit_transport::unix;
  case audit_transport::tls:
    return store::rpc_audit_transport::tls;
  }
  return store::rpc_audit_transport::embedded;
}

// Persist one already-redacted entry, mapping any durable-store failure to a
// classified service error (the audit log is internal infrastructure).
auto persist(store::rpc_audit_repository& repository, const store::rpc_audit_entry& entry) -> std::expected<void, error> {
  if (auto recorded = repository.record(entry); !recorded)
    return std::unexpected(error(error_code::internal, std::string(recorded.error().message())));
  return {};
}

// Populate the shared, always-redacted fields of one audit entry from the call.
auto base_entry(const rpc_audit_recorder::call& invocation, std::string id) -> store::rpc_audit_entry {
  auto [service, method] = split_operation_name(rpc_semantics(invocation.operation_).name_);
  store::rpc_audit_entry entry;
  entry.id_             = std::move(id);
  entry.rpc_request_id_ = invocation.rpc_request_id_;
  entry.principal_      = redact_reference(invocation.principal_);
  entry.transport_      = store_transport(invocation.transport_);
  entry.service_        = std::move(service);
  entry.method_         = std::move(method);
  if (invocation.target_kind_)
    entry.target_kind_ = std::string(*invocation.target_kind_);
  if (invocation.target_id_)
    entry.target_id_ = std::string(*invocation.target_id_);
  entry.peer_json_ = "{}";
  return entry;
}

} // namespace

auto redact_reference(std::string_view value) -> std::string {
  return "sha256:" + crypto::sha256_hex(value).substr(0, 32U);
}

rpc_audit_recorder::rpc_audit_recorder(store::rpc_audit_repository& repository, audit_id_source identifiers, clock_source clock)
    : _repository(std::addressof(repository)), _identifiers(std::move(identifiers)), _clock(std::move(clock)) {
  if (!_identifiers)
    _identifiers = [source = std::make_shared<crypto::uuid_v7_source>()] { return (*source)(); };
  if (!_clock)
    _clock = [] { return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()); };
}

auto rpc_audit_recorder::record_denied(const call& invocation, const error& denial) -> std::expected<void, error> {
  auto entry           = base_entry(invocation, _identifiers());
  entry.authorization_ = store::rpc_audit_authorization::denied;
  entry.status_code_   = status_token(denial.code());
  entry.created_at_    = _clock();
  return persist(*_repository, entry);
}

auto rpc_audit_recorder::record_completed(const call& invocation, const std::expected<void, error>& outcome)
    -> std::expected<void, error> {
  auto entry           = base_entry(invocation, _identifiers());
  entry.authorization_ = store::rpc_audit_authorization::allowed;
  entry.created_at_    = _clock();
  const auto streams   = rpc_streams(invocation.operation_);
  if (outcome) {
    entry.status_code_ = "ok";
    if (streams)
      entry.stream_termination_ = store::rpc_audit_stream_termination::completed;
    return persist(*_repository, entry);
  }
  const auto code    = outcome.error().code();
  entry.status_code_ = status_token(code);
  switch (code) {
  case error_code::deadline_exceeded:
    entry.deadline_class_ = store::rpc_audit_deadline_class::server;
    if (streams)
      entry.stream_termination_ = store::rpc_audit_stream_termination::deadline_exceeded;
    break;
  case error_code::cancelled:
    entry.cancellation_class_ = store::rpc_audit_cancellation_class::pre_commit;
    if (streams)
      entry.stream_termination_ = store::rpc_audit_stream_termination::cancelled;
    break;
  case error_code::resource_exhausted:
    // A bounded server stream that overflows its item/byte limit terminates as
    // resource_exhausted; record that canonical stream-overflow termination.
    if (streams)
      entry.stream_termination_ = store::rpc_audit_stream_termination::resource_exhausted;
    break;
  default:
    break;
  }
  return persist(*_repository, entry);
}

} // namespace centurion::service
