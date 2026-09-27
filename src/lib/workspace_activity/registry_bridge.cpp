/**
 * @file
 * @brief Implements the registration bridge over the Protobuf workspace service.
 * @see registry_bridge.hpp
 */
#include "registry_bridge.hpp"

#include <string_view>
#include <workspace_service.hpp>

import centurion.store;

namespace centurion::workspace_activity::bridge {
namespace {

auto failure_of(const service::error& failure) -> registry_failure {
  const auto code = failure.code() == service::error_code::invalid_argument      ? "invalid_root"
                    : failure.code() == service::error_code::not_found           ? "unknown_workspace"
                    : failure.code() == service::error_code::conflict            ? "conflict"
                    : failure.code() == service::error_code::failed_precondition ? "failed_precondition"
                                                                                 : "refused";
  return registry_failure{.code = code, .message = std::string(failure.message())};
}

auto result_of(const ::centurion::v1::Workspace& workspace, bool replayed) -> registry_result {
  return registry_result{.workspace_id = workspace.id(), .revision = workspace.revision(), .replayed = replayed};
}

} // namespace

auto register_root(const std::filesystem::path& database, const std::string& owner, const std::string& request_id,
                   const std::string& root, const std::optional<std::string>& display_name, bool read_only)
    -> std::expected<registry_result, registry_failure> {
  auto opened = store::database::open(store::options{.path_ = database});
  if (!opened) {
    return std::unexpected(registry_failure{.code = "ledger_unavailable", .message = std::string(opened.error().message())});
  }
  ::centurion::v1::RegisterWorkspaceRequest request;
  request.set_request_id(request_id);
  auto* registration = request.mutable_registration();
  registration->set_mode(::centurion::v1::WORKSPACE_REGISTRATION_MODE_HOST_NATIVE);
  registration->set_canonical_host_path(root);
  registration->set_daemon_path(root);
  registration->set_mount_mode(read_only ? ::centurion::v1::WORKSPACE_MOUNT_MODE_READ_ONLY
                                         : ::centurion::v1::WORKSPACE_MOUNT_MODE_READ_WRITE);
  if (display_name) {
    request.set_display_name(*display_name);
  }
  store::workspace_repository   workspaces(*opened);
  store::rpc_request_repository requests(*opened);
  service::workspace_service    service(workspaces, requests);
  auto                          registered = service.register_workspace(request, owner);
  if (!registered) {
    return std::unexpected(failure_of(registered.error()));
  }
  return result_of(registered->result().workspace(), registered->result().replayed());
}

auto unregister_root(const std::filesystem::path& database, const std::string& owner, const std::string& request_id,
                     const std::string& workspace_id, std::uint64_t revision)
    -> std::expected<registry_result, registry_failure> {
  auto opened = store::database::open(store::options{.path_ = database});
  if (!opened) {
    return std::unexpected(registry_failure{.code = "ledger_unavailable", .message = std::string(opened.error().message())});
  }
  ::centurion::v1::UnregisterWorkspaceRequest request;
  request.set_request_id(request_id);
  request.set_workspace_id(workspace_id);
  request.set_expected_revision(revision);
  store::workspace_repository   workspaces(*opened);
  store::rpc_request_repository requests(*opened);
  service::workspace_service    service(workspaces, requests);
  auto                          released = service.unregister_workspace(request, owner);
  if (!released) {
    return std::unexpected(failure_of(released.error()));
  }
  return result_of(released->result().workspace(), released->result().replayed());
}

} // namespace centurion::workspace_activity::bridge
