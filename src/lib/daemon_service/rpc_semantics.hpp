/**
 * @file
 * @brief Declares canonical RPC operation identities and behavioral contracts.
 *
 * The private registry is the single service-plane source for request validation, idempotency, resumability,
 * capabilities, authorization scopes, deadlines, and status mapping.
 * @see rpc_dispatch.hpp
 * @see rpc_audit.hpp
 */
#pragma once

#include "run_service.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <google/protobuf/message.h>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>

namespace centurion::service {

/** @brief Canonical operation identities for the currently implemented application-service surface. */
enum class rpc_operation {
  start_run,
  get_run,
  watch_run,
  prepare_run_follow,
  pause_run,
  resume_run,
  cancel_run,
  create_console,
  get_console,
  list_consoles,
  close_console,
  submit_console,
  watch_console,
  command_catalog,
  refresh_models,
  list_models,
  explain_model,
  get_console_model_selection,
  select_console_model,
  watch_models,
  check_health,
  list_interactions,
  answer_interaction,
  register_workspace,
  unregister_workspace,
  list_workspaces,
  show_workspace,
  select_workspace,
  get_agent_turn,
  get_artifact,
  list_artifacts,
  download_artifact,
  begin_artifact_upload,
  upload_artifact,
  get_artifact_upload,
  commit_artifact_upload,
  abort_artifact_upload,
  start_bundle_run,
  list_workflow_bundles,
  list_run_executions,
};

/**
 * @brief Number of `rpc_operation` enumerators — the single statement of the enum's extent.
 *
 * Every exhaustive sweep over the operation enum bounds itself with this, never
 * by naming the enumerator that happened to be last when it was written. A
 * hard-coded final enumerator keeps compiling and keeps passing after the enum
 * grows, while silently proving nothing about anything appended after it; that
 * defect shipped four times across this codebase before it was found.
 *
 * The constant itself cannot go stale unnoticed: `declared_capability_source`
 * below is an exhaustive switch with no `default:`, so appending an enumerator is
 * already a build error in this header, and the maintainer fixing it is looking
 * at this line. `rpc_semantics.cpp` additionally pins `policies.size()` to it.
 */
inline constexpr std::size_t rpc_operation_count = static_cast<std::size_t>(rpc_operation::list_run_executions) + 1U;

/**
 * @brief Idempotency behavior fixed for one public operation.
 *
 * `offset_resume` describes a generation-fenced client-streamed upload whose
 * exactly-once guarantee is realized by the durable committed offset, not by a
 * per-request-id ledger row (ADR-0032). Such an operation still carries a durable
 * request identity that correlates the chunk stream to its `BeginArtifactUpload`
 * ledger admission and to the redacted RPC audit record, but reusing that identity
 * across chunks is by design: duplicate or replayed chunks are absorbed by the
 * committed-offset resume, so no per-chunk ledger is persisted. This is distinct
 * from `request_ledger`, which would (misleadingly, for a stream) imply a durable
 * per-request-id dedup row.
 */
enum class rpc_idempotency { read_only, request_ledger, achieved_state, stream_cursor, offset_resume };

/** @brief Immutable canonical semantics for one public operation. */
struct rpc_operation_semantics {
  std::string_view          name_;       /**< Fully qualified method name. */
  std::string_view          capability_; /**< Required health capability, or empty for the baseline run/health surface. */
  std::size_t               maximum_request_bytes_;  /**< Maximum serialized request bytes, excluding transport credentials. */
  std::size_t               maximum_response_bytes_; /**< Maximum serialized unary response or individual stream item bytes. */
  std::chrono::milliseconds default_deadline_;       /**< Deadline used when the caller supplies none. */
  std::chrono::milliseconds maximum_deadline_;       /**< Largest caller-supplied deadline. */
  rpc_idempotency           idempotency_;            /**< Durable replay/achieved-state contract. */
  bool                      mutating_;               /**< True when a durable commit may occur. */
  bool                      accepts_field_mask_;     /**< True only for an explicitly supported mask projection/update. */
};

/** @brief Normalized transport-independent call context. */
struct rpc_call_context {
  std::chrono::steady_clock::time_point    started_at_{std::chrono::steady_clock::now()}; /**< Admission time. */
  std::optional<std::chrono::milliseconds> requested_deadline_{};                         /**< Caller deadline, when supplied. */
  std::stop_token                          stop_{};                                       /**< Cooperative cancellation source. */
};

/**
 * @brief Resolve one daemon capability key against the advertised health surface.
 * @param capability Canonical capability key declared by an operation.
 * @return The advertised version, or `nullopt` when the daemon advertises no such
 *         capability at all. A version of zero means advertised but currently
 *         degraded, which is the owning service's decision, not a dispatch gate.
 */
using rpc_capability_probe = std::function<std::optional<std::uint32_t>(std::string_view capability)>;

/**
 * @brief The probe that must be composed for one declared capability key to resolve.
 *
 * A key is resolved by exactly one of three composable sources: `console_service`
 * answers its own `centurion.console.*`, `centurion.interactions`, and
 * `centurion.agent.*` keys directly; `workspace_capability_probe` answers the
 * `centurion.workspace.*` keys; `artifact_capability_probe` answers the
 * `centurion.artifacts.*` keys. A transport that does not compose the source a
 * routed operation needs gets `nullopt` for structural reasons rather than because
 * the daemon is unready — an invisible always-refuse that is indistinguishable, at
 * runtime, from a correct fail-closed refusal.
 */
enum class capability_probe_source : unsigned {
  none      = 0U, /**< The baseline run/health surface, which declares no key and is never gated. */
  console   = 1U, /**< Resolved by `console_service::advertised_capability` itself. */
  workspace = 2U, /**< Resolved only behind `workspace_capability_probe`. */
  artifact  = 4U, /**< Resolved only behind `artifact_capability_probe`. */
  bundle    = 8U, /**< Resolved only behind `bundle_capability_probe`. */
};

/** @brief Combine probe sources into the mask a gate composition supplies. */
[[nodiscard]] constexpr auto operator|(capability_probe_source left, capability_probe_source right) -> capability_probe_source {
  return static_cast<capability_probe_source>(static_cast<unsigned>(left) | static_cast<unsigned>(right));
}

/**
 * @brief The probe source that resolves @p operation's declared capability key.
 *
 * The switch is deliberately exhaustive with no `default`, so an added operation
 * fails to compile until its key's source is stated. `rpc_semantics.cpp` proves
 * this classification agrees with the capability column of the policies table, so
 * the two cannot drift.
 */
[[nodiscard]] consteval auto declared_capability_source(rpc_operation operation) -> capability_probe_source {
  switch (operation) {
  case rpc_operation::start_run:
  case rpc_operation::list_run_executions:
  case rpc_operation::get_run:
  case rpc_operation::watch_run:
  case rpc_operation::check_health:
    return capability_probe_source::none;
  case rpc_operation::prepare_run_follow:
  case rpc_operation::pause_run:
  case rpc_operation::resume_run:
  case rpc_operation::cancel_run:
  case rpc_operation::create_console:
  case rpc_operation::get_console:
  case rpc_operation::list_consoles:
  case rpc_operation::close_console:
  case rpc_operation::submit_console:
  case rpc_operation::watch_console:
  case rpc_operation::command_catalog:
  case rpc_operation::refresh_models:
  case rpc_operation::list_models:
  case rpc_operation::explain_model:
  case rpc_operation::get_console_model_selection:
  case rpc_operation::select_console_model:
  case rpc_operation::watch_models:
  case rpc_operation::list_interactions:
  case rpc_operation::answer_interaction:
  case rpc_operation::get_agent_turn:
    return capability_probe_source::console;
  case rpc_operation::register_workspace:
  case rpc_operation::unregister_workspace:
  case rpc_operation::list_workspaces:
  case rpc_operation::show_workspace:
  case rpc_operation::select_workspace:
    return capability_probe_source::workspace;
  case rpc_operation::get_artifact:
  case rpc_operation::list_artifacts:
  case rpc_operation::download_artifact:
  case rpc_operation::begin_artifact_upload:
  case rpc_operation::upload_artifact:
  case rpc_operation::get_artifact_upload:
  case rpc_operation::commit_artifact_upload:
  case rpc_operation::abort_artifact_upload:
    return capability_probe_source::artifact;
  case rpc_operation::start_bundle_run:
  case rpc_operation::list_workflow_bundles:
    return capability_probe_source::bundle;
  }
  return capability_probe_source::none;
}

/**
 * @brief Whether a gate composed of @p composed resolves every key @p routed declares.
 *
 * Each gate composition site states the operations dispatched through it and the
 * probe sources it composed, and asserts this at compile time. Commit `0967c654`
 * made "an operation with no declared key" a build error; this is the same
 * invisible-hole class one layer down — "an operation whose declared key this
 * transport's probe can never answer". Both fail the build rather than shipping a
 * surface that looks gated and refuses everything.
 *
 * An operation classified `none` needs no source: `authorize_rpc_capability`
 * returns early on an empty key, so a gate composed with no probe at all is
 * correct for exactly the baseline run/health surface.
 */
template <std::size_t routed_count>
[[nodiscard]] consteval auto capability_probe_covers(const std::array<rpc_operation, routed_count>& routed,
                                                     capability_probe_source                        composed) -> bool {
  for (const auto operation : routed) {
    const auto required = static_cast<unsigned>(declared_capability_source(operation));
    if ((required & ~static_cast<unsigned>(composed)) != 0U)
      return false;
  }
  return true;
}

/** @brief Return the canonical contract for one shipped operation. */
[[nodiscard]] auto rpc_semantics(rpc_operation operation) noexcept -> const rpc_operation_semantics&;

/**
 * @brief Report whether one operation is a bounded replay-to-live server stream.
 * @param operation Canonical operation identity.
 * @return True when the operation resumes from a durable stream cursor (ADR-0032).
 * @note Streams are exempt from the unary post-dispatch deadline boundary: their
 *       frames are produced incrementally and must never be retroactively discarded.
 */
[[nodiscard]] auto rpc_streams(rpc_operation operation) noexcept -> bool;

/**
 * @brief Return the deadline a transport requests when its wire carries no caller deadline.
 * @param operation Canonical operation identity.
 * @return The operation maximum for durable streams, otherwise the operation default.
 * @note Without this, a long-lived stream would inherit the unary default deadline
 *       and be terminated far below its declared `maximum_deadline_`.
 */
[[nodiscard]] auto rpc_transport_deadline(rpc_operation operation) noexcept -> std::chrono::milliseconds;

/**
 * @brief Enforce the operation's declared capability key at the dispatch boundary.
 * @param operation Canonical operation identity.
 * @param probe Advertised-capability resolver; an empty probe disables the gate.
 * @return Nothing, or `unavailable` when the daemon advertises no such capability.
 * @note Operations declaring an empty capability are the baseline run/health surface
 *       and are never gated here.
 * @note This gate binds the declared key to the advertised health surface: a row whose
 *       capability the daemon never advertises fails closed instead of serving an
 *       operation outside the published contract. It deliberately does **not** gate on
 *       a *degraded* (version-zero) capability — the health map projects console command
 *       availability, so doing so would, for example, make a durable agent-turn read
 *       require a configured model provider.
 * @note The refusal's code and message are uniform across every operation. A
 *       `centurion.v1.WorkspaceService` method additionally carries a typed
 *       `WorkspaceErrorDetail` whose `reason` is `CAPABILITY_UNAVAILABLE` and whose
 *       `required_capability` names the unresolved key, so a client can distinguish an
 *       unavailable capability from a generic failure. No other operation carries it:
 *       the detail is workspace-shaped and must not be widened onto a surface where no
 *       workspace operation was attempted. The reason is deliberately uniform — the
 *       three advertisement axes collapse into one `nullopt` before reaching this gate,
 *       and reporting which axis failed would disclose deployment configuration and
 *       per-principal authorization to a caller that was just refused.
 * @note Which operations are *admitted* is unchanged by the detail; this reports on a
 *       refusal that already happens.
 */
[[nodiscard]] auto authorize_rpc_capability(rpc_operation operation, const rpc_capability_probe& probe)
    -> std::expected<void, error>;

/**
 * @brief Return the exact authenticated-principal scope required by one operation.
 * @param operation Canonical operation identity.
 * @return Stable scope token enforced for configured network principals, or
 *         empty when the operation has no configured network adapter yet.
 */
[[nodiscard]] auto rpc_authorization_scope(rpc_operation operation) noexcept -> std::string_view;

/**
 * @brief Enforce an authenticated principal's configured per-method scope.
 * @param operation Canonical operation identity.
 * @param scopes Exact configured scope set for the authenticated principal.
 * @return Nothing, or `permission_denied` when the required scope is absent.
 * @note `centurion.local.v1` is the explicit owner-only local-listener authority;
 *       remote certificate principals must carry the granular operation scope.
 */
[[nodiscard]] auto authorize_rpc_scope(rpc_operation operation, std::span<const std::string> scopes)
    -> std::expected<void, error>;

/**
 * @brief Enforce the operation's declared idempotency class against a parsed request.
 * @param operation Canonical operation identity.
 * @param request Parsed canonical request message.
 * @return Nothing, or `invalid_argument` when the request contradicts the declared class.
 * @note `request_ledger` operations must carry a non-empty durable request identity;
 *       `read_only` and `stream_cursor` operations must not carry one at all.
 */
[[nodiscard]] auto validate_rpc_idempotency(rpc_operation operation, const ::google::protobuf::Message& request)
    -> std::expected<void, error>;

/** @brief Validate deadline and cancellation at a pre- or post-commit safe point. */
[[nodiscard]] auto validate_rpc_call(rpc_operation operation, const rpc_call_context& context, bool durable_commit = false)
    -> std::expected<void, error>;

/** @brief Validate serialized size, UTF-8, enums, and unknown fields for a parsed request. */
[[nodiscard]] auto validate_rpc_request(rpc_operation operation, const ::google::protobuf::Message& request,
                                        const rpc_call_context& context = {}) -> std::expected<void, error>;

/** @brief Validate the canonical serialized response ceiling. */
[[nodiscard]] auto validate_rpc_response(rpc_operation operation, const ::google::protobuf::Message& response)
    -> std::expected<void, error>;

/** @brief Validate a canonical non-overlapping allowlisted field mask and a non-empty effective update. */
[[nodiscard]] auto validate_field_mask(std::span<const std::string_view> paths, std::span<const std::string_view> allowlist,
                                       std::span<const std::string_view> immutable_paths, bool has_effective_update)
    -> std::expected<void, error>;

} // namespace centurion::service
