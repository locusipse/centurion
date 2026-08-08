/**
 * @file
 * @brief Declares the canonical workspace registry and selection service.
 *
 * Loopback adapters invoke this private Protobuf-facing boundary; repository transactions own workspace identities,
 * owner grants, selection fences, revisions, and replay-safe request outcomes.
 * @see workspace_service.cpp
 * @see run_service.hpp
 */
#pragma once

#include "run_service.hpp"

#include <centurion/v1/workspace.pb.h>
#include <expected>
#include <string_view>

namespace centurion::store {
class rpc_request_repository;
class workspace_repository;
} // namespace centurion::store

namespace centurion::service {

/** @brief Daemon-owned workspace registry and explicit console-selection service. */
class workspace_service {
  store::workspace_repository*   _workspaces;
  store::rpc_request_repository* _requests;
  clock_source                   _clock;

public:
  /** @brief Attach to the durable workspace and request-ledger repositories. */
  explicit workspace_service(store::workspace_repository& workspaces, store::rpc_request_repository& requests,
                             clock_source clock = {});

  /** @brief Register or replay one validated daemon-visible root for the authenticated owner. */
  auto register_workspace(const ::centurion::v1::RegisterWorkspaceRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::RegisterWorkspaceResponse, error>;
  /** @brief Disable or replay release of one owner workspace revision. */
  auto unregister_workspace(const ::centurion::v1::UnregisterWorkspaceRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::UnregisterWorkspaceResponse, error>;
  /** @brief List one bounded page of safe owner-authorized workspace projections. */
  [[nodiscard]] auto list_workspaces(const ::centurion::v1::ListWorkspacesRequest& request, std::string_view principal) const
      -> std::expected<::centurion::v1::ListWorkspacesResponse, error>;
  /** @brief Show one safe owner-authorized workspace projection. */
  [[nodiscard]] auto show_workspace(const ::centurion::v1::ShowWorkspaceRequest& request, std::string_view principal) const
      -> std::expected<::centurion::v1::ShowWorkspaceResponse, error>;
  /** @brief Select or replay one exact workspace revision for an owned idle console. */
  auto select_workspace(const ::centurion::v1::SelectWorkspaceRequest& request, std::string_view principal)
      -> std::expected<::centurion::v1::SelectWorkspaceResponse, error>;

  /**
   * @brief Replace one principal's complete capability set on one owned workspace.
   *
   * The request states the set the subject ends with rather than capabilities to
   * add, because the durable grant carries a whole validated set and is immutable
   * in place; narrowing is the same call with fewer capabilities.
   * @param request Complete requested set fenced by the active grant's revision.
   * @param principal Authenticated caller, which must itself hold a grant on the workspace.
   * @return The grant the subject now holds, or a typed refusal.
   * @note Granting `WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE` succeeds and
   *       confers nothing executable: no compiled tool definition declares that
   *       capability, so no agent tool snapshot can carry one and no tool call can
   *       be admitted against it. The authority is durable before anything consumes it.
   */
  auto grant_workspace_capabilities(const ::centurion::v1::GrantWorkspaceCapabilitiesRequest& request,
                                    std::string_view                                          principal)
      -> std::expected<::centurion::v1::GrantWorkspaceCapabilitiesResponse, error>;

  /**
   * @brief Withdraw one principal's grant on one owned workspace wholesale.
   * @param request Subject and the grant revision the caller fences against.
   * @param principal Authenticated caller, which must itself hold a grant on the workspace.
   * @return The revoked grant, or a typed refusal. A subject holding no active
   *         grant is already in the requested state and is reported as achieved.
   */
  auto revoke_workspace_capabilities(const ::centurion::v1::RevokeWorkspaceCapabilitiesRequest& request,
                                     std::string_view                                           principal)
      -> std::expected<::centurion::v1::RevokeWorkspaceCapabilitiesResponse, error>;
};

} // namespace centurion::service
