/**
 * @file
 * @brief Declares a protocol client with no execution dependency (ADR-0042, task 6471).
 *
 * This module exposes typed start/get/watch/cancel/interaction operations over the daemon's owner-only Unix gRPC
 * transport, using the same canonical `centurion.v1.RunService`/`InteractionService` semantics every other transport
 * shares. It links no daemon execution component: no `centurion::store`, `centurion::workflow`, `centurion::model`,
 * `centurion::activity`, or `centurion::extension` -- `cmake/architecture.cmake`'s `CLIENT_LIBRARY_DIRECTORY` rule
 * enforces that structurally at configure time, and `src/lib/CMakeLists.txt` orders this target before any of those
 * even exist as CMake targets.
 *
 * The value types below are declared in `client_types.hpp` (included in this file's global module fragment, below)
 * and re-exported here with `export using`, rather than declared directly in this module's purview. That split is
 * required, not stylistic: `client_bridge.cpp` is a plain translation unit that reaches generated Protobuf/gRPC
 * headers directly (they do not compile inside a C++ module unit on the pinned toolchain -- `docs/transport.md`'s
 * "invariant that shapes everything"), and an entity declared inside a module's purview -- exported or not -- can
 * only ever be defined by a unit of that same module. Keeping the shared types in the true global module is what
 * lets `client_bridge.cpp` provide the real implementation.
 * @see client_types.hpp
 * @see client.cpp
 * @see client_bridge.hpp
 * @see client_bridge.cpp
 * @see docs/adr/0042-consumer-boundary-for-library-consumption.md
 * @see docs/adr/0047-host-installed-bundle-admission.md
 */
module;

#include "client_types.hpp"

export module centurion.client;

import std;

export namespace centurion::client {

using centurion::client::answer_interaction_input;
using centurion::client::answer_interaction_outcome;
using centurion::client::bundle_snapshot;
using centurion::client::cancel_run_input;
using centurion::client::capability_readiness;
using centurion::client::control_outcome;
using centurion::client::endpoint;
using centurion::client::error;
using centurion::client::error_code;
using centurion::client::list_run_executions_input;
using centurion::client::list_run_executions_outcome;
using centurion::client::list_workflow_bundles_input;
using centurion::client::list_workflow_bundles_outcome;
using centurion::client::run_event;
using centurion::client::run_event_sink;
using centurion::client::run_execution;
using centurion::client::run_snapshot;
using centurion::client::start_bundle_run_input;
using centurion::client::start_bundle_run_outcome;
using centurion::client::start_run_input;

/**
 * @brief Resolve a configured Unix or TLS gRPC endpoint, rejecting loopback profiles.
 * @param config_directory_override Optional non-default `~/.centurion`-shaped configuration root.
 * @return The resolved endpoint, or a classified failure to load or interpret it.
 */
auto resolve_endpoint(std::optional<std::filesystem::path> config_directory_override = std::nullopt)
    -> std::expected<endpoint, error>;

/**
 * @brief Idempotently admit or replay a `StartRun` call.
 * @param target Resolved daemon endpoint.
 * @param input Definition selection, canonical JSON input, and idempotency key.
 * @return The admitted or replayed run, or a classified failure.
 * @note Retrying with the same `request_id_` and input replays the same run; a
 *       changed input under that identity is refused as
 *       `error_code::conflict` -- never retryable with that input. The gRPC
 *       *status code* collapses `conflict` and `aborted` onto the same
 *       `ABORTED` value, but `ErrorDetail.code` and `ErrorDetail.retryable`
 *       carried on the wire (`grpc::Status::error_details()`) retain the
 *       distinction, and `classify()` decodes it; a caller sees the honest
 *       `aborted` only when the detail is absent or genuinely
 *       `ERROR_CODE_ABORTED`.
 */
auto start_run(const endpoint& target, const start_run_input& input) -> std::expected<run_snapshot, error>;

/**
 * @brief Idempotently admit or replay a non-console `StartBundleRun` call.
 * @param target Resolved daemon endpoint.
 * @param input Bundle selection, canonical JSON input, and idempotency key.
 * @return The admitted or replayed run and its frozen bundle, or a classified failure.
 *
 * A lost acknowledgement is recoverable: retrying with the same `request_id_`
 * and the same input replays the identical run and bundle. Retrying with the
 * same `request_id_` and *changed* input is refused, rather than silently
 * starting a different run under the same identity (ADR-0047's
 * idempotency-conflict rule) -- as `error_code::conflict`, which is never
 * retryable with that input. The gRPC *status code* collapses `conflict`
 * and `aborted` onto the same `ABORTED` value, but the distinction survives
 * on the wire in `ErrorDetail.code`/`ErrorDetail.retryable`
 * (`grpc::Status::error_details()`), which `classify()` decodes.
 *
 * @note This call is refused `error_code::unavailable` on a transport that has
 *       not armed the `centurion.workflow.bundles` capability -- see
 *       `probe_bundle_capability()`, which reports that absence explicitly
 *       rather than a caller inferring support from the proto declaration.
 */
auto start_bundle_run(const endpoint& target, const start_bundle_run_input& input)
    -> std::expected<start_bundle_run_outcome, error>;

/**
 * @brief List the host-installed bundles the authenticated principal may start.
 * @param target Resolved daemon endpoint.
 * @param input Bounded page selection.
 * @return One authorized, stably ordered page, or a classified failure.
 */
auto list_workflow_bundles(const endpoint& target, const list_workflow_bundles_input& input)
    -> std::expected<list_workflow_bundles_outcome, error>;

/**
 * @brief Determine whether `centurion.workflow.bundles` is armed on this transport.
 * @param target Resolved daemon endpoint.
 * @return `ready`/`unsupported`, or a classified failure that is not a capability refusal.
 *
 * The owner-only Unix listener routes no `Health.Check` at all (see
 * `docs/transport.md`), so this negotiates the one capability that matters to
 * this client directly: a bounded `ListWorkflowBundles` call. A capability
 * refusal is a distinctive `unavailable` with the canonical
 * `"required capability centurion.workflow.bundles is not advertised"`
 * message (`rpc_semantics.cpp::capability_refusal`), which this function
 * matches precisely so it is never confused with an unrelated transient
 * `unavailable` (for example a draining host); anything else it cannot
 * classify is returned as an error rather than guessed.
 */
auto probe_bundle_capability(const endpoint& target) -> std::expected<capability_readiness, error>;

/**
 * @brief Retrieve the current durable projection of one run through `GetRun`.
 * @param target Resolved daemon endpoint.
 * @param run_id Run identifier.
 * @return The current durable run snapshot, or a classified failure.
 */
auto get_run(const endpoint& target, std::string_view run_id) -> std::expected<run_snapshot, error>;

/**
 * @brief List one oldest-first page of a run's supervised launches through `ListRunExecutions` (decision 1157).
 * @param target Resolved daemon endpoint.
 * @param input Run and page selection.
 * @return The page, or a classified failure; a run the caller may not observe
 *   is the same not-found an absent run gives.
 */
auto list_run_executions(const endpoint& target, const list_run_executions_input& input)
    -> std::expected<list_run_executions_outcome, error>;

/**
 * @brief Follow a run's committed events with cursor-based reconnect.
 * @param target Resolved daemon endpoint.
 * @param run_id Run identifier.
 * @param after_sequence Exclusive replay cursor.
 * @param sink Invoked once per committed event; rejecting an event stops the follow with that failure.
 * @param stop Cooperative cancellation token for the follow.
 * @return Empty on a clean terminal stream, or the first unrecovered failure.
 *
 * Each accepted event advances only the client-local durable cursor. A
 * transient transport failure (`unavailable`, `deadline_exceeded`,
 * `resource_exhausted`) reconnects and resumes strictly after that cursor,
 * bounded by a small retry count; every other failure is returned as-is. No
 * event is ever delivered twice to the sink, and an empty history (no events
 * yet committed) is a normal, valid stream rather than an error.
 */
auto watch_run(const endpoint& target, std::string_view run_id, std::uint64_t after_sequence, const run_event_sink& sink,
               std::stop_token stop) -> std::expected<void, error>;

/**
 * @brief Cancel a run through selected-console lineage.
 * @param target Resolved daemon endpoint.
 * @param input Selected console session, run identifier, expected cursor, and idempotency key.
 * @return The stable original-or-achieved-state control outcome, or a classified failure.
 *
 * `CancelRun` keeps its existing selected-console semantics unchanged: a
 * bundle-admitted (non-console) run has no console session to name, so it
 * cannot be cancelled through this operation any more than through any other
 * transport. That is a residual boundary, not a defect this client papers
 * over -- see `docs/library-consumption.md`.
 */
auto cancel_run(const endpoint& target, const cancel_run_input& input) -> std::expected<control_outcome, error>;

/**
 * @brief Answer one durably parked interaction through selected-console lineage.
 * @param target Resolved daemon endpoint.
 * @param input Selected console session, interaction identifier, answer, and idempotency key.
 * @return The stable original-or-achieved-state answer outcome, or a classified failure.
 *
 * `InteractionService` is not registered on the owner-only Unix listener
 * (`src/lib/daemon_service/grpc/unix/README.md`): this call reports that
 * absence as `error_code::unimplemented` -- gRPC synthesizes `UNIMPLEMENTED`
 * immediately for a method belonging to no registered service at all, rather
 * than the call hanging until its deadline the way an unarmed method of a
 * *registered* service would. That is "missing adapter support reported, not
 * guessed from proto declarations": the caller learns unsupported-on-this-
 * transport as a clean, fast, classified failure.
 */
auto answer_interaction(const endpoint& target, const answer_interaction_input& input)
    -> std::expected<answer_interaction_outcome, error>;

} // namespace centurion::client
