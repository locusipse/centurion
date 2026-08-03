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
};

} // namespace centurion::service
