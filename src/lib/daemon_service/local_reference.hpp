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
 * @param admission Optional drain-aware admission probe threaded from the host that owns this
 *                  process's lifecycle. Empty admits everything, which is what a composition with
 *                  no host lifecycle to drain requires.
 * @return The validated StartRun response, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_start_run(const std::filesystem::path& database_path, const service::start_run_request& request,
                                   std::string_view principal, std::span<const std::string> authorization_scopes,
                                   service::audit_transport transport = service::audit_transport::unix,
                                   std::string policy_snapshot = {}, std::string budget_snapshot = {},
                                   service::admission_probe admission = {})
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
 * @brief Run a ListRunExecutions through the local adapter over the one application authority.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical ListRunExecutions request.
 * @param principal Explicit authenticated principal mapped from the local listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @return The validated page, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_list_run_executions(const std::filesystem::path&                database_path,
                                             const service::list_run_executions_request& request, std::string_view principal,
                                             std::span<const std::string> authorization_scopes,
                                             service::audit_transport     transport = service::audit_transport::unix)
    -> std::expected<service::list_run_executions_response, service::error>;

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
 * @brief Start one host-installed bundle through the local adapter over the one application authority.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical StartBundleRun request carrying the request-ledger admission identity.
 * @param principal Explicit authenticated principal mapped from the local listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @param policy_snapshot Frozen effective policy admitted with the run.
 * @param budget_snapshot Frozen effective budgets admitted with the run.
 * @param admission Optional drain-aware admission probe threaded from the host that owns this
 *                  process's lifecycle. Empty admits everything, which is what a composition with
 *                  no host lifecycle to drain requires.
 * @return The admitted or replayed run with its bundle, or the first canonical gate/service failure.
 */
[[nodiscard]] auto
local_start_bundle_run(const std::filesystem::path& database_path, const service::start_bundle_run_request& request,
                       std::string_view principal, std::span<const std::string> authorization_scopes,
                       service::audit_transport transport = service::audit_transport::unix, std::string policy_snapshot = {},
                       std::string budget_snapshot = {}, service::admission_probe admission = {})
    -> std::expected<service::start_bundle_run_response, service::error>;

/**
 * @brief List the bundles one authenticated principal may start through the local adapter.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical ListWorkflowBundles request.
 * @param principal Explicit authenticated principal mapped from the local listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return The authorized bundle page, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_list_workflow_bundles(const std::filesystem::path&                  database_path,
                                               const service::list_workflow_bundles_request& request, std::string_view principal,
                                               std::span<const std::string> authorization_scopes,
                                               service::audit_transport     transport = service::audit_transport::unix)
    -> std::expected<service::list_workflow_bundles_response, service::error>;

/**
 * @brief Cancel a run through selected-console lineage via the local adapter over the one application authority.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical CancelRun request, which must name a valid selected console session.
 * @param principal Explicit authenticated principal mapped from the local listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return The validated CancelRun response, or the first canonical gate/service failure.
 *
 * `CancelRun` keeps its existing console-lineage semantics unchanged: this
 * adapter only extends transport reach, exactly as the Unix listener's console
 * surface does, and a bundle-admitted run without a console session cannot be
 * cancelled through it any more than through any other transport.
 */
[[nodiscard]] auto local_cancel_run(const std::filesystem::path& database_path, const service::cancel_run_request& request,
                                    std::string_view principal, std::span<const std::string> authorization_scopes,
                                    service::audit_transport transport = service::audit_transport::unix)
    -> std::expected<service::cancel_run_response, service::error>;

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

/**
 * @brief List authorized console sessions through the local authenticated service composition.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical ListConsoleSessions request.
 * @param principal Explicit authenticated principal mapped from the listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return The authorized session page, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_list_consoles(const std::filesystem::path&                       database_path,
                                       const ::centurion::v1::ListConsoleSessionsRequest& request, std::string_view principal,
                                       std::span<const std::string> authorization_scopes,
                                       service::audit_transport     transport = service::audit_transport::unix)
    -> std::expected<::centurion::v1::ListConsoleSessionsResponse, service::error>;

/**
 * @brief Create a durable console session through the local authenticated service composition.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical CreateConsoleSession request, carrying the request-ledger admission identity.
 * @param principal Explicit authenticated principal mapped from the listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return The created (or idempotently replayed) session, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_create_console(const std::filesystem::path&                        database_path,
                                        const ::centurion::v1::CreateConsoleSessionRequest& request, std::string_view principal,
                                        std::span<const std::string> authorization_scopes,
                                        service::audit_transport     transport = service::audit_transport::unix)
    -> std::expected<::centurion::v1::CreateConsoleSessionResponse, service::error>;

/**
 * @brief Submit console input through the local authenticated service composition.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical SubmitConsoleInput request, carrying the request-ledger admission identity.
 * @param principal Explicit authenticated principal mapped from the listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return The submission disposition, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_submit_console(const std::filesystem::path&                      database_path,
                                        const ::centurion::v1::SubmitConsoleInputRequest& request, std::string_view principal,
                                        std::span<const std::string> authorization_scopes,
                                        service::audit_transport     transport = service::audit_transport::unix)
    -> std::expected<::centurion::v1::SubmitConsoleInputResponse, service::error>;

/**
 * @brief Close a console session through the local authenticated service composition.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical CloseConsoleSession request, carrying the request-ledger admission identity.
 * @param principal Explicit authenticated principal mapped from the listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return The closed (or idempotently replayed) session, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_close_console(const std::filesystem::path&                       database_path,
                                       const ::centurion::v1::CloseConsoleSessionRequest& request, std::string_view principal,
                                       std::span<const std::string> authorization_scopes,
                                       service::audit_transport     transport = service::audit_transport::unix)
    -> std::expected<::centurion::v1::CloseConsoleSessionResponse, service::error>;

/**
 * @brief Return the daemon's versioned command catalog through the local authenticated service composition.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical GetConsoleCommandCatalog request.
 * @param principal Explicit authenticated principal mapped from the listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return The versioned command catalog, or the first canonical gate/service failure. Commits nothing.
 */
[[nodiscard]] auto local_command_catalog(const std::filesystem::path&                            database_path,
                                         const ::centurion::v1::GetConsoleCommandCatalogRequest& request,
                                         std::string_view principal, std::span<const std::string> authorization_scopes,
                                         service::audit_transport transport = service::audit_transport::unix)
    -> std::expected<::centurion::v1::GetConsoleCommandCatalogResponse, service::error>;

/**
 * @brief List the daemon's known models through the local authenticated service composition.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical ListModels request.
 * @param principal Explicit authenticated principal mapped from the listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return The known model list, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_list_models(const std::filesystem::path&              database_path,
                                     const ::centurion::v1::ListModelsRequest& request, std::string_view principal,
                                     std::span<const std::string> authorization_scopes,
                                     service::audit_transport     transport = service::audit_transport::unix)
    -> std::expected<::centurion::v1::ListModelsResponse, service::error>;

/**
 * @brief Explain one model through the local authenticated service composition.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical ExplainModel request.
 * @param principal Explicit authenticated principal mapped from the listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return The model explanation, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_explain_model(const std::filesystem::path&                database_path,
                                       const ::centurion::v1::ExplainModelRequest& request, std::string_view principal,
                                       std::span<const std::string> authorization_scopes,
                                       service::audit_transport     transport = service::audit_transport::unix)
    -> std::expected<::centurion::v1::ExplainModelResponse, service::error>;

/**
 * @brief Read a console's current model selection through the local authenticated service composition.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical GetConsoleModelSelection request.
 * @param principal Explicit authenticated principal mapped from the listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return The current model selection, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_get_console_model_selection(const std::filesystem::path&                            database_path,
                                                     const ::centurion::v1::GetConsoleModelSelectionRequest& request,
                                                     std::string_view                                        principal,
                                                     std::span<const std::string>                            authorization_scopes,
                                                     service::audit_transport transport = service::audit_transport::unix)
    -> std::expected<::centurion::v1::GetConsoleModelSelectionResponse, service::error>;

/**
 * @brief Select a console's model through the local authenticated service composition.
 * @param database_path Migrated SQLite database opened for this call.
 * @param request Canonical SelectConsoleModel request, carrying the request-ledger admission identity.
 * @param principal Explicit authenticated principal mapped from the listener policy.
 * @param authorization_scopes Exact configured method scopes carried with @p principal.
 * @param transport Normalized ingress transport recorded in the durable RPC audit.
 * @return The updated model selection, or the first canonical gate/service failure.
 */
[[nodiscard]] auto local_select_console_model(const std::filesystem::path&                      database_path,
                                              const ::centurion::v1::SelectConsoleModelRequest& request,
                                              std::string_view principal, std::span<const std::string> authorization_scopes,
                                              service::audit_transport transport = service::audit_transport::unix)
    -> std::expected<::centurion::v1::SelectConsoleModelResponse, service::error>;

} // namespace centurion::daemon
