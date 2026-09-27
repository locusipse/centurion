/**
 * @file
 * @brief Declares canonical RPC gating and stream-dispatch helpers.
 *
 * Embedded, loopback, Unix, and TLS adapters share this private contract so transport differences cannot bypass
 * authorization, idempotency, audit, deadline, cancellation, or watch semantics.
 * @see rpc_audit.hpp
 * @see rpc_semantics.hpp
 */
#pragma once

#include "rpc_audit.hpp"
#include "rpc_semantics.hpp"
#include "run_service.hpp"

#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

// This header includes `run_service.hpp` (generated Protobuf types) and is
// therefore a plain-translation-unit-only boundary, exactly like `run_service`
// and `tcp_listener`: no C++ module unit may include it on the pinned
// toolchain. Its implementation (rpc_dispatch.cpp) is a plain translation unit.

namespace centurion::service {

/**
 * @brief The single application-dispatch boundary every RPC transport routes through.
 *
 * ADR-0032 ("One application authority and one semantic contract") requires
 * that the embedded, in-process gRPC, Unix-socket gRPC, and TLS/TCP gRPC
 * adapters all invoke the *same* application operations behind the *same*
 * canonical gate sequence. These free functions are that one sequence:
 *
 *   validate_rpc_call -> authorize_rpc_scope -> authorize_rpc_capability ->
 *   validate_rpc_request -> validate_rpc_idempotency -> run_service.<operation>
 *   -> validate_rpc_response
 *
 * They own no durable state transition — `run_service` remains the sole owner
 * of workflow transitions, authorization, request-ledger decisions, and
 * persistence. A transport adapter that calls these functions is a compatibility
 * adapter over the one application authority, never a second one. The loopback
 * `tcp_listener` inlines an identical sequence (it predates this extraction);
 * new transports share this boundary so semantic drift between transports is
 * impossible by construction.
 */

/** @brief Normalized transport-independent gate inputs shared by every adapter. */
struct rpc_gate_context {
  rpc_call_context call_{}; /**< Deadline/cancellation call context. */
  std::string_view principal_{
      run_service::embedded_principal}; /**< Authenticated caller identity; the trusted embedded principal by default. */
  std::optional<std::span<const std::string>>
      authorization_scopes_{};              /**< Exact configured principal scopes; absent only for trusted embedded callers. */
  rpc_capability_probe capability_probe_{}; /**< Advertised-capability resolver; an empty probe disables the capability gate. */
  rpc_audit_recorder*  audit_recorder_{};   /**< Durable recorder owned by the adapter composition. */
  audit_transport audit_transport_{audit_transport::embedded}; /**< Normalized ingress transport; never application authority. */
};

/** @brief Adapter-owned observation of a completed replay before its one audit record is committed. */
using watch_run_terminal_observer = std::function<std::expected<void, error>(const std::vector<watch_run_response>& responses)>;

/**
 * @brief Result of dispatching a live WatchRun follow.
 *
 * The dispatcher owns audit recording for failures that occur before the
 * application admits the follow. Once admitted, the transport owns the one
 * terminal observation record because it alone can observe delivery and
 * serialization failures.
 */
struct follow_run_dispatch_result {
  std::expected<void, error> outcome_{};  /**< Canonical follow result. */
  bool                       admitted_{}; /**< True only after all pre-dispatch gates passed. */
};

/**
 * @brief Route an adapter-owned operation through the canonical RPC gate and audit boundary.
 *
 * The supplied invocation owns only the application-service call and response
 * projection.  Request validation, capability/deadline enforcement, response
 * ceiling validation (when performed by the invocation), and the single
 * redacted audit outcome remain centralized here.
 */
using rpc_operation_invocation = std::function<std::expected<void, error>()>;
[[nodiscard]] auto dispatch_rpc_operation(rpc_operation operation, const ::google::protobuf::Message& request,
                                          const rpc_gate_context& gate, const rpc_operation_invocation& invocation)
    -> std::expected<void, error>;

/**
 * @brief Construct the canonical direct-adapter WatchRun replay observer.
 * @param initial_cursor Exclusive replay cursor supplied by the caller.
 * @return An observer which enforces the response ceiling item-by-item.
 *
 * Direct adapters return the completed replay as a vector, so they cannot
 * preserve a partially written stream. They still use the same per-item bound
 * and typed last-safe cursor termination as streaming adapters before writing
 * their single terminal audit outcome.
 */
[[nodiscard]] auto make_direct_watch_run_terminal_observer(std::uint64_t initial_cursor) -> watch_run_terminal_observer;

/**
 * @brief Construct ADR-0034's typed, non-resumable WatchRun item termination.
 * @param last_safe_sequence Durable cursor immediately before the rejected response.
 * @return Canonical `internal` error carrying `StreamCursorDetail` inspection evidence.
 */
[[nodiscard]] auto watch_run_item_too_large_error(std::uint64_t last_safe_sequence) -> error;

/**
 * @brief Persist the single allowed WatchRun audit outcome after adapter observation.
 *
 * Dispatch records refusal and application failures itself. A successful replay is
 * intentionally handed to its adapter so response-bound validation and
 * serialization can determine the terminal status before this one record is
 * appended; adapters never gain application or persistence authority.
 */
[[nodiscard]] auto record_watch_run_outcome(const rpc_gate_context& gate, const std::expected<void, error>& outcome)
    -> std::expected<void, error>;

/**
 * @brief Route a StartRun call through the canonical gate sequence and the one application authority.
 * @param service Owning run service.
 * @param request Parsed StartRun request.
 * @param gate Normalized call context, principal, and capability probe.
 * @return The validated StartRun response, or the first canonical failure the gate sequence produced.
 */
[[nodiscard]] auto dispatch_start_run(run_service& service, const start_run_request& request, const rpc_gate_context& gate)
    -> std::expected<start_run_response, error>;

/**
 * @brief Route a StartBundleRun call through the canonical gate sequence and the one application authority.
 * @param service Owning run service.
 * @param request Parsed StartBundleRun request.
 * @param gate Normalized call context, principal, and capability probe.
 * @return The validated StartBundleRun response, or the first canonical failure the gate sequence produced.
 */
[[nodiscard]] auto dispatch_start_bundle_run(run_service& service, const start_bundle_run_request& request,
                                             const rpc_gate_context& gate) -> std::expected<start_bundle_run_response, error>;

/**
 * @brief Route a ListWorkflowBundles call through the canonical gate sequence and the one application authority.
 * @param service Owning run service.
 * @param request Parsed ListWorkflowBundles request.
 * @param gate Normalized call context, principal, and capability probe.
 * @return The authorized bundle page, or the first canonical failure the gate sequence produced.
 */
[[nodiscard]] auto dispatch_list_workflow_bundles(run_service& service, const list_workflow_bundles_request& request,
                                                  const rpc_gate_context& gate)
    -> std::expected<list_workflow_bundles_response, error>;

/**
 * @brief Route a GetRun call through the canonical gate sequence and the one application authority.
 * @param service Owning run service.
 * @param request Parsed GetRun request.
 * @param gate Normalized call context, principal, and capability probe.
 * @return The validated GetRun response, or the first canonical failure the gate sequence produced.
 */
[[nodiscard]] auto dispatch_get_run(run_service& service, const get_run_request& request, const rpc_gate_context& gate)
    -> std::expected<get_run_response, error>;

/**
 * @brief Route a ListRunExecutions call through the canonical gate sequence and the one application authority.
 * @param service Owning run service.
 * @param request Parsed ListRunExecutions request.
 * @param gate Normalized call context, principal, and capability probe.
 * @return The validated page, or the first canonical failure the gate sequence produced.
 */
[[nodiscard]] auto dispatch_list_run_executions(run_service& service, const list_run_executions_request& request,
                                                const rpc_gate_context& gate)
    -> std::expected<list_run_executions_response, error>;

/**
 * @brief Route a replay WatchRun call through the canonical gate sequence and the one application authority.
 *
 * The request's `replay_only` flag is honored by `run_service::watch_run`; the
 * bounded ordered replay vector is handed to the adapter for per-item response
 * validation and serialization. The adapter records that observed terminal
 * outcome through `record_watch_run_outcome` exactly once.
 *
 * @param service Owning run service.
 * @param request Parsed WatchRun request.
 * @param gate Normalized call context, principal, and capability probe.
 * @return The ordered replay responses, or the first canonical failure the gate sequence produced.
 */
[[nodiscard]] auto dispatch_watch_run(run_service& service, const watch_run_request& request, const rpc_gate_context& gate)
    -> std::expected<std::vector<watch_run_response>, error>;

/**
 * @brief Route a live WatchRun follow through the canonical gate sequence and audit boundary.
 * @param service Owning run service.
 * @param request Parsed WatchRun request.
 * @param sink Non-blocking response sink owned by the transport.
 * @param stop Transport cancellation token.
 * @param gate Normalized call context, principal, and capability probe.
 * @return Canonical follow result plus whether the transport owns its terminal audit record.
 */
[[nodiscard]] auto dispatch_follow_run(run_service& service, const watch_run_request& request, const event_sink& sink,
                                       std::stop_token stop, const rpc_gate_context& gate) -> follow_run_dispatch_result;

/**
 * @brief Route a CancelRun call through the canonical gate sequence and the one application authority.
 * @param service Owning run service.
 * @param request Parsed CancelRun request.
 * @param gate Normalized call context, principal, and capability probe.
 * @return The validated CancelRun response, or the first canonical failure the gate sequence produced.
 */
[[nodiscard]] auto dispatch_cancel_run(run_service& service, const cancel_run_request& request, const rpc_gate_context& gate)
    -> std::expected<cancel_run_response, error>;

} // namespace centurion::service
