/**
 * @file
 * @brief Declares loopback request decoding and canonical service routing.
 *
 * The TCP listener invokes this private boundary after framing; it centralizes authentication, dispatch, and response
 * encoding while application services own durable behavior.
 * @see tcp_listener.hpp
 * @see rpc_dispatch.hpp
 */
#pragma once

#include "console_service.hpp"
#include "rpc_audit.hpp"
#include "rpc_dispatch.hpp"
#include "run_service.hpp"

#include <expected>
#include <filesystem>
#include <functional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

// Plain-translation-unit-only header (it reaches generated Protobuf types via
// run_service.hpp). The *local* RunService reference adapter: it opens its own
// SQLite handle, builds the minimal `run_service` composition, and routes
// through the shared `centurion::service::dispatch_*` boundary — exactly what
// `embedded_reference` does, except it presents an EXPLICIT authenticated
// principal instead of the trusted embedded principal.
//
// This is the daemon-service seam the owner-only Unix-socket gRPC listener
// (task 5292, ADR-0032 "Transport parity, identity, and secure configuration")
// dispatches through. The listener authenticates the local owner from its
// frozen `unix_service_listener` policy and maps that configured identity to
// exactly one principal; these functions carry that principal into the one
// shared canonical gate sequence. They own no workflow transition, request-
// ledger decision, or persistence projection — `run_service` remains the sole
// application authority, and `dispatch_*` the one boundary every transport
// shares, so the Unix listener is a compatibility adapter over that one
// authority, never a second one. Filesystem access to the socket is never
// identity: the principal is a fixed configuration mapping, and authorization
// stays per method and target inside `run_service` after authentication.

namespace centurion::daemon {

/**
 * @brief Run a StartRun through the local adapter over the one application authority.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical StartRun request.
 * @param principal Explicit authenticated principal mapped from the local listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @return The validated StartRun response, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_start_run(const std::filesystem::path& database_path, const service::start_run_request& request,
                                   std::string_view principal, std::span<const std::string> authorization_scopes,
                                   service::audit_transport transport = service::audit_transport::unix)
    -> std::expected<service::start_run_response, service::error>;

/**
 * @brief Run a GetRun through the local adapter over the one application authority.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical GetRun request.
 * @param principal Explicit authenticated principal mapped from the local listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @return The validated GetRun response, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_get_run(const std::filesystem::path& database_path, const service::get_run_request& request,
                                 std::string_view principal, std::span<const std::string> authorization_scopes,
                                 service::audit_transport transport = service::audit_transport::unix)
    -> std::expected<service::get_run_response, service::error>;

/**
 * @brief Run a replay WatchRun through the local adapter over the one application authority.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical WatchRun request (replay_only honored by the service).
 * @param principal Explicit authenticated principal mapped from the local listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @param observer Adapter-provided response-bound observation before the single audit outcome is persisted.
 * @return The ordered replay responses, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_watch_run(const std::filesystem::path& database_path, const service::watch_run_request& request,
                                   std::string_view principal, std::span<const std::string> authorization_scopes,
                                   service::audit_transport             transport = service::audit_transport::unix,
                                   service::watch_run_terminal_observer observer  = {})
    -> std::expected<std::vector<service::watch_run_response>, service::error>;

/**
 * @brief Follow a WatchRun stream through the canonical gate and one terminal audit record.
 *
 * Unlike @ref local_watch_run this function does not collect the follow into a
 * vector. The transport-owned sink is called while the producer remains live,
 * allowing a bounded transport bridge to apply cancellation and backpressure.
 *
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical WatchRun request.
 * @param principal Explicit authenticated principal mapped from the listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param sink Non-blocking transport sink for one response.
 * @param stop Transport cancellation token.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return Empty on a normal terminal stream, or its canonical failure.
 */
[[nodiscard]] auto local_follow_run(const std::filesystem::path& database_path, const service::watch_run_request& request,
                                    std::string_view principal, std::span<const std::string> authorization_scopes,
                                    const service::event_sink& sink, std::stop_token stop,
                                    service::audit_transport transport = service::audit_transport::unix)
    -> std::expected<void, service::error>;

/**
 * @brief Replay authorized console entries through the local authenticated service composition.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical WatchConsole request.
 * @param principal Explicit authenticated principal mapped from the listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param sink Non-blocking transport sink for one response.
 * @param stop Transport cancellation token.
 * @param shared_engine Daemon-shared console engine/notifier; null creates a call-local fallback for replay requests.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return Empty on a normal terminal stream, or its canonical failure.
 */
[[nodiscard]] auto local_watch_console(const std::filesystem::path&                database_path,
                                       const ::centurion::v1::WatchConsoleRequest& request, std::string_view principal,
                                       std::span<const std::string>                authorization_scopes,
                                       const service::console_service::watch_sink& sink, std::stop_token stop = {},
                                       service::console_engine* shared_engine = nullptr,
                                       service::audit_transport transport     = service::audit_transport::unix)
    -> std::expected<void, service::error>;

/**
 * @brief Replay authorized model catalog revisions through the local authenticated service composition.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical WatchModels request.
 * @param principal Explicit authenticated principal mapped from the listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param sink Non-blocking transport sink for one response.
 * @param stop Transport cancellation token.
 * @param shared_engine Daemon-shared console engine/notifier; required for live follow and optional for replay.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return Empty on a normal terminal stream, or its canonical failure.
 */
[[nodiscard]] auto local_watch_models(const std::filesystem::path&               database_path,
                                      const ::centurion::v1::WatchModelsRequest& request, std::string_view principal,
                                      std::span<const std::string>                      authorization_scopes,
                                      const service::console_service::model_watch_sink& sink, std::stop_token stop = {},
                                      service::console_engine* shared_engine = nullptr,
                                      service::audit_transport transport     = service::audit_transport::unix)
    -> std::expected<void, service::error>;

} // namespace centurion::daemon
