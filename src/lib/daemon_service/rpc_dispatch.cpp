/**
 * @file
 * @brief Implements the canonical authorization, semantics, audit, and invocation gate.
 *
 * Transport adapters submit normalized calls here; the gate verifies operation support and scopes, applies deadlines
 * and cancellation, records audit evidence, and invokes exactly one application operation.
 * @see rpc_dispatch.hpp
 * @see rpc_semantics.hpp
 */
#include "rpc_dispatch.hpp"

#include "centurion/v1/common.pb.h"

#include <utility>

// Plain (non-module) translation unit: it freely includes the generated
// Protobuf types reachable through run_service.hpp, which do not compile inside
// a named-module unit on the pinned toolchain (see service/CMakeLists.txt).

namespace centurion::service {

namespace {

template <typename Result>
auto record_outcome(rpc_operation operation, const rpc_gate_context& gate, Result result, bool authorization_denied = false)
    -> Result {
  if (gate.audit_recorder_ == nullptr) {
    return result;
  }
  std::expected<void, error> outcome;
  if (!result) {
    outcome = std::unexpected(result.error());
  }
  const rpc_audit_recorder::call call{
      .operation_ = operation, .principal_ = gate.principal_, .transport_ = gate.audit_transport_};
  const auto recorded = authorization_denied && !outcome ? gate.audit_recorder_->record_denied(call, outcome.error())
                                                         : gate.audit_recorder_->record_completed(call, outcome);
  if (!recorded) {
    return std::unexpected(recorded.error());
  }
  return result;
}

/**
 * @brief Run the transport-independent pre-dispatch gate sequence for one operation.
 * @param operation Canonical operation identity.
 * @param request Parsed canonical request.
 * @param gate Shared call context, principal, and capability probe.
 * @return Empty on success, or the first canonical failure.
 * @note The order — call validity, principal scope, capability authorization,
 *       request validation, declared idempotency class — prevents an under-scoped
 *       authenticated caller from reaching capability or domain projections.
 */
auto run_pre_dispatch_gates(rpc_operation operation, const ::google::protobuf::Message& request, const rpc_gate_context& gate)
    -> std::expected<void, error> {
  if (auto valid = validate_rpc_call(operation, gate.call_); !valid) {
    return std::unexpected(valid.error());
  }
  if (gate.authorization_scopes_) {
    if (auto valid = authorize_rpc_scope(operation, *gate.authorization_scopes_); !valid) {
      return std::unexpected(valid.error());
    }
  }
  if (auto valid = authorize_rpc_capability(operation, gate.capability_probe_); !valid) {
    return std::unexpected(valid.error());
  }
  if (auto valid = validate_rpc_request(operation, request, gate.call_); !valid) {
    return std::unexpected(valid.error());
  }
  return validate_rpc_idempotency(operation, request);
}

} // namespace

auto dispatch_rpc_operation(rpc_operation operation, const ::google::protobuf::Message& request, const rpc_gate_context& gate,
                            const rpc_operation_invocation& invocation) -> std::expected<void, error> {
  if (auto gated = run_pre_dispatch_gates(operation, request, gate); !gated)
    return record_outcome(operation, gate, std::expected<void, error>(std::unexpected(gated.error())),
                          gated.error().code() == error_code::permission_denied);
  if (!invocation)
    return record_outcome(operation, gate,
                          std::expected<void, error>(std::unexpected(error(error_code::internal, "missing RPC invocation"))));
  return record_outcome(operation, gate, invocation());
}

auto watch_run_item_too_large_error(std::uint64_t last_safe_sequence) -> error {
  ::centurion::v1::StreamCursorDetail cursor;
  cursor.set_stream(std::string(rpc_semantics(rpc_operation::watch_run).name_));
  cursor.set_last_safe_sequence(last_safe_sequence);
  ::google::protobuf::Any detail;
  if (!detail.PackFrom(cursor))
    return error(error_code::internal, "stream item exceeds the serialization bound on its own");
  return error(error_code::internal, "stream item exceeds the serialization bound on its own", std::move(detail));
}

auto make_direct_watch_run_terminal_observer(std::uint64_t initial_cursor) -> watch_run_terminal_observer {
  return [cursor = initial_cursor](const std::vector<watch_run_response>& responses) mutable -> std::expected<void, error> {
    for (const auto& response : responses) {
      if (auto valid = validate_rpc_response(rpc_operation::watch_run, response); !valid)
        return std::unexpected(watch_run_item_too_large_error(cursor));
      cursor = response.event().sequence();
    }
    return {};
  };
}

auto record_watch_run_outcome(const rpc_gate_context& gate, const std::expected<void, error>& outcome)
    -> std::expected<void, error> {
  if (gate.audit_recorder_ == nullptr)
    return {};
  const rpc_audit_recorder::call call{
      .operation_ = rpc_operation::watch_run, .principal_ = gate.principal_, .transport_ = gate.audit_transport_};
  return gate.audit_recorder_->record_completed(call, outcome);
}

auto dispatch_start_run(run_service& service, const start_run_request& request, const rpc_gate_context& gate)
    -> std::expected<start_run_response, error> {
  constexpr auto operation = rpc_operation::start_run;
  if (auto gated = run_pre_dispatch_gates(operation, request, gate); !gated) {
    return record_outcome(operation, gate, std::expected<start_run_response, error>(std::unexpected(gated.error())),
                          gated.error().code() == error_code::permission_denied);
  }
  auto response = service.start_run(request, gate.principal_);
  if (!response) {
    return record_outcome(operation, gate, std::expected<start_run_response, error>(std::unexpected(response.error())));
  }
  if (auto valid = validate_rpc_response(operation, *response); !valid) {
    return record_outcome(operation, gate, std::expected<start_run_response, error>(std::unexpected(valid.error())));
  }
  return record_outcome(operation, gate, std::move(response));
}

auto dispatch_start_bundle_run(run_service& service, const start_bundle_run_request& request, const rpc_gate_context& gate)
    -> std::expected<start_bundle_run_response, error> {
  constexpr auto operation = rpc_operation::start_bundle_run;
  if (auto gated = run_pre_dispatch_gates(operation, request, gate); !gated) {
    return record_outcome(operation, gate, std::expected<start_bundle_run_response, error>(std::unexpected(gated.error())),
                          gated.error().code() == error_code::permission_denied);
  }
  auto response = service.start_bundle_run(request, gate.principal_);
  if (!response) {
    return record_outcome(operation, gate, std::expected<start_bundle_run_response, error>(std::unexpected(response.error())));
  }
  if (auto valid = validate_rpc_response(operation, *response); !valid) {
    return record_outcome(operation, gate, std::expected<start_bundle_run_response, error>(std::unexpected(valid.error())));
  }
  return record_outcome(operation, gate, std::move(response));
}

auto dispatch_list_workflow_bundles(run_service& service, const list_workflow_bundles_request& request,
                                    const rpc_gate_context& gate) -> std::expected<list_workflow_bundles_response, error> {
  constexpr auto operation = rpc_operation::list_workflow_bundles;
  if (auto gated = run_pre_dispatch_gates(operation, request, gate); !gated) {
    return record_outcome(operation, gate, std::expected<list_workflow_bundles_response, error>(std::unexpected(gated.error())),
                          gated.error().code() == error_code::permission_denied);
  }
  auto response = service.list_bundles(request, gate.principal_);
  if (!response) {
    return record_outcome(operation, gate,
                          std::expected<list_workflow_bundles_response, error>(std::unexpected(response.error())));
  }
  if (auto valid = validate_rpc_response(operation, *response); !valid) {
    return record_outcome(operation, gate, std::expected<list_workflow_bundles_response, error>(std::unexpected(valid.error())));
  }
  return record_outcome(operation, gate, std::move(response));
}

auto dispatch_list_run_executions(run_service& service, const list_run_executions_request& request, const rpc_gate_context& gate)
    -> std::expected<list_run_executions_response, error> {
  constexpr auto operation = rpc_operation::list_run_executions;
  using result             = std::expected<list_run_executions_response, error>;
  if (auto gated = run_pre_dispatch_gates(operation, request, gate); !gated) {
    return record_outcome(operation, gate, result(std::unexpected(gated.error())),
                          gated.error().code() == error_code::permission_denied);
  }
  auto response = service.list_executions(request, gate.principal_);
  if (!response) {
    return record_outcome(operation, gate, result(std::unexpected(response.error())));
  }
  if (auto valid = validate_rpc_response(operation, *response); !valid) {
    return record_outcome(operation, gate, result(std::unexpected(valid.error())));
  }
  return record_outcome(operation, gate, std::move(response));
}

auto dispatch_get_run(run_service& service, const get_run_request& request, const rpc_gate_context& gate)
    -> std::expected<get_run_response, error> {
  constexpr auto operation = rpc_operation::get_run;
  if (auto gated = run_pre_dispatch_gates(operation, request, gate); !gated) {
    return record_outcome(operation, gate, std::expected<get_run_response, error>(std::unexpected(gated.error())),
                          gated.error().code() == error_code::permission_denied);
  }
  auto response = service.get_run(request, gate.principal_);
  if (!response) {
    return record_outcome(operation, gate, std::expected<get_run_response, error>(std::unexpected(response.error())));
  }
  if (auto valid = validate_rpc_response(operation, *response); !valid) {
    return record_outcome(operation, gate, std::expected<get_run_response, error>(std::unexpected(valid.error())));
  }
  return record_outcome(operation, gate, std::move(response));
}

auto dispatch_watch_run(run_service& service, const watch_run_request& request, const rpc_gate_context& gate)
    -> std::expected<std::vector<watch_run_response>, error> {
  constexpr auto operation = rpc_operation::watch_run;
  if (auto gated = run_pre_dispatch_gates(operation, request, gate); !gated) {
    return record_outcome(operation, gate, std::expected<std::vector<watch_run_response>, error>(std::unexpected(gated.error())),
                          gated.error().code() == error_code::permission_denied);
  }
  auto responses = service.watch_run(request, gate.principal_);
  if (!responses) {
    return record_outcome(operation, gate,
                          std::expected<std::vector<watch_run_response>, error>(std::unexpected(responses.error())));
  }
  // A stream adapter validates and serializes each response independently so it
  // can retain already-delivered frames and attach its typed last-safe cursor to
  // an oversized-item termination. Validating the complete replay here would
  // replace that non-resumable boundary with an untyped resource-exhausted
  // failure before the adapter can classify it.
  return responses;
}

auto dispatch_follow_run(run_service& service, const watch_run_request& request, const event_sink& sink, std::stop_token stop,
                         const rpc_gate_context& gate) -> follow_run_dispatch_result {
  constexpr auto operation = rpc_operation::watch_run;
  if (auto gated = run_pre_dispatch_gates(operation, request, gate); !gated) {
    return {.outcome_  = record_outcome(operation, gate, std::expected<void, error>(std::unexpected(gated.error())),
                                        gated.error().code() == error_code::permission_denied),
            .admitted_ = false};
  }
  // Like replay WatchRun, the adapter's sink can reject a response after the
  // application has produced it. Leave the one successful/admitted outcome for
  // the adapter to observe and record, preserving the single audit record's
  // terminal truth without giving the adapter application authority.
  return {.outcome_ = service.follow_run(request, sink, stop, gate.principal_), .admitted_ = true};
}

auto dispatch_cancel_run(run_service& service, const cancel_run_request& request, const rpc_gate_context& gate)
    -> std::expected<cancel_run_response, error> {
  constexpr auto operation = rpc_operation::cancel_run;
  if (auto gated = run_pre_dispatch_gates(operation, request, gate); !gated) {
    return record_outcome(operation, gate, std::expected<cancel_run_response, error>(std::unexpected(gated.error())),
                          gated.error().code() == error_code::permission_denied);
  }
  auto response = service.cancel_run(request, gate.principal_);
  if (!response) {
    return record_outcome(operation, gate, std::expected<cancel_run_response, error>(std::unexpected(response.error())));
  }
  if (auto valid = validate_rpc_response(operation, *response); !valid) {
    return record_outcome(operation, gate, std::expected<cancel_run_response, error>(std::unexpected(valid.error())));
  }
  return record_outcome(operation, gate, std::move(response));
}

} // namespace centurion::service
