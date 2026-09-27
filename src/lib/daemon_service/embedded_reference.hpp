/**
 * @file
 * @brief Declares the embedded reference surface for canonical service operations.
 *
 * The header exposes private composition hooks for in-process run and artifact calls while preserving shared RPC audit
 * and dispatch semantics.
 * @see embedded_reference.cpp
 * @see local_reference.hpp
 */
#pragma once

#include "rpc_audit.hpp"
#include "rpc_dispatch.hpp"
#include "run_service.hpp"

#include <expected>
#include <filesystem>
#include <functional>
#include <vector>

// Plain-translation-unit-only header (it reaches generated Protobuf types via
// run_service.hpp). The embedded RunService reference adapter: it opens its own
// SQLite handle, builds the minimal embedded `run_service` composition, and
// routes through the shared `centurion::service::dispatch_*` boundary — exactly
// what the in-process gRPC handler does on the server side. Exposing it lets the
// parity harness drive both transports through one boundary, and keeps the
// `run_service` construction (and the store types' module attachment) inside the
// adapter library, where it already reconciles with `run_service`'s definition.
//
// This mirrors the daemon `ingress::start_run_embedded` pattern: an embedded,
// trusted, in-process entrypoint over the one application authority.

namespace centurion::daemon {

/**
 * @brief Run a StartRun through the embedded adapter over the one application authority.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical StartRun request.
 * @param admission Optional drain-aware admission probe threaded from the host that owns this
 *                  process's lifecycle (ADR-0050). Empty admits everything, which is what a
 *                  composition with no host lifecycle to drain requires. Taken inside
 *                  `run_service`, at the durable boundary under the transaction that moves
 *                  lifecycle state -- refusing an admission is how a submission is kept out, so
 *                  the decision cannot be made earlier and be trusted.
 * @return The validated StartRun response, or the first canonical gate/service failure.
 */
[[nodiscard]] auto embedded_start_run(const std::filesystem::path& database_path, const service::start_run_request& request,
                                      service::audit_transport transport = service::audit_transport::embedded,
                                      std::string policy_snapshot = {}, std::string budget_snapshot = {},
                                      service::admission_probe admission = {})
    -> std::expected<service::start_run_response, service::error>;

/**
 * @brief Run a GetRun through the embedded adapter over the one application authority.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical GetRun request.
 * @return The validated GetRun response, or the first canonical gate/service failure.
 */
[[nodiscard]] auto embedded_get_run(const std::filesystem::path& database_path, const service::get_run_request& request,
                                    service::audit_transport transport = service::audit_transport::embedded)
    -> std::expected<service::get_run_response, service::error>;

/**
 * @brief Run a ListRunExecutions through the embedded adapter over the one application authority.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical ListRunExecutions request.
 * @return The validated page, or the first canonical gate/service failure.
 */
[[nodiscard]] auto embedded_list_run_executions(const std::filesystem::path&                database_path,
                                                const service::list_run_executions_request& request,
                                                service::audit_transport transport = service::audit_transport::embedded)
    -> std::expected<service::list_run_executions_response, service::error>;

/**
 * @brief Run a replay WatchRun through the embedded adapter over the one application authority.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical WatchRun request (replay_only honored by the service).
 * @param observer Adapter-provided response-bound observation before the single audit outcome is persisted.
 * @return The ordered replay responses, or the first canonical gate/service failure.
 */
[[nodiscard]] auto embedded_watch_run(const std::filesystem::path& database_path, const service::watch_run_request& request,
                                      service::audit_transport             transport = service::audit_transport::embedded,
                                      service::watch_run_terminal_observer observer  = {})
    -> std::expected<std::vector<service::watch_run_response>, service::error>;

} // namespace centurion::daemon
