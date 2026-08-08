/**
 * @file
 * @brief Implements the CLI engine's one-shot run and workspace operations.
 *
 * Transport selection, endpoint discovery, request-identity generation, and daemon capability gating live here so the
 * command layer holds formatting and exit-code policy only.
 * @see centurion.cli.engine
 */
module;

#include "console_ingress.hpp"
#include "grpc_ingress.hpp"
#include "ingress.hpp"
#include "tcp_ingress.hpp"

module centurion.cli.engine;

import centurion.config;
import centurion.crypto;
import std;

namespace centurion::cli {
namespace {

auto configuration_failure(std::string_view message) -> ingress_error {
  return ingress_error{.code_ = ingress_error_code::invalid_argument, .message_ = std::string(message)};
}

/**
 * @brief Report whether the selected client profile routes through gRPC.
 *
 * Reads only the configuration profile, so it classifies a discovery failure
 * without contacting the daemon.
 */
auto use_grpc(const std::optional<std::filesystem::path>& config_directory) -> std::expected<bool, ingress_error> {
  auto layout = config::resolve_paths(config_directory);
  if (!layout) {
    return std::unexpected(configuration_failure(layout.error().message()));
  }
  auto settings = config::load_client_settings(*layout);
  if (!settings) {
    return std::unexpected(configuration_failure(settings.error().message()));
  }
  return settings->transport_ != config::client_transport::loopback;
}

/** @brief Which advertised workspace protocol version an operation requires. */
enum class workspace_authority { registry, selection };

/**
 * @brief Resolve a loopback endpoint for a workspace operation the daemon can actually serve.
 *
 * The workspace surface has no gRPC counterpart, so a gRPC profile fails closed
 * rather than silently falling back to loopback. The advertised version is then
 * gated per authority, because registration and selection are advertised
 * separately.
 */
auto workspace_endpoint(const std::optional<std::filesystem::path>& config_directory, workspace_authority authority)
    -> std::expected<tcp_endpoint, ingress_error> {
  auto grpc_selected = use_grpc(config_directory);
  if (!grpc_selected) {
    return std::unexpected(std::move(grpc_selected.error()));
  }
  if (*grpc_selected) {
    return std::unexpected(
        ingress_error{.code_    = ingress_error_code::failed_precondition,
                      .message_ = "selected gRPC listener does not expose WorkspaceService; refusing a loopback fallback"});
  }
  auto endpoint = resolve_tcp_endpoint(config_directory);
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  auto capabilities = workspace_capabilities_over_tcp(*endpoint);
  if (!capabilities) {
    return std::unexpected(std::move(capabilities.error()));
  }
  const auto advertised =
      authority == workspace_authority::selection ? capabilities->selection_version_ : capabilities->registry_version_;
  if (!capabilities->serving_ || advertised < 1U) {
    return std::unexpected(ingress_error{.code_    = ingress_error_code::unavailable,
                                         .message_ = "daemon workspace capability is unavailable or degraded"});
  }
  return *endpoint;
}

auto fresh_request_id() -> std::string {
  crypto::uuid_v7_source identifiers;
  return identifiers();
}

} // namespace

auto start_run(std::optional<std::filesystem::path> config_directory, const start_run_input& input)
    -> std::expected<start_run_outcome, ingress_error> {
  auto grpc_selected = use_grpc(config_directory);
  if (!grpc_selected) {
    return std::unexpected(std::move(grpc_selected.error()));
  }
  if (*grpc_selected) {
    auto endpoint = resolve_grpc_endpoint(config_directory);
    if (!endpoint) {
      return std::unexpected(std::move(endpoint.error()));
    }
    return start_run_over_grpc(*endpoint, input);
  }
  auto endpoint = resolve_tcp_endpoint(config_directory);
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  return start_run_over_tcp(*endpoint, input);
}

auto show_run(std::optional<std::filesystem::path> config_directory, const show_run_input& input)
    -> std::expected<show_run_outcome, ingress_error> {
  auto grpc_selected = use_grpc(config_directory);
  if (!grpc_selected) {
    return std::unexpected(std::move(grpc_selected.error()));
  }
  if (*grpc_selected) {
    auto endpoint = resolve_grpc_endpoint(config_directory);
    if (!endpoint) {
      return std::unexpected(std::move(endpoint.error()));
    }
    return show_run_over_grpc(*endpoint, input);
  }
  auto endpoint = resolve_tcp_endpoint(config_directory);
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  return show_run_over_tcp(*endpoint, input);
}

auto watch_run(std::optional<std::filesystem::path> config_directory, const watch_run_input& input,
               const watch_run_line_sink& sink, std::stop_token stop) -> std::expected<void, ingress_error> {
  auto grpc_selected = use_grpc(config_directory);
  if (!grpc_selected) {
    return std::unexpected(std::move(grpc_selected.error()));
  }
  if (*grpc_selected) {
    auto endpoint = resolve_grpc_endpoint(config_directory);
    if (!endpoint) {
      return std::unexpected(std::move(endpoint.error()));
    }
    return watch_run_over_grpc(*endpoint, input, sink, std::move(stop));
  }
  auto endpoint = resolve_tcp_endpoint(config_directory);
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  return watch_run_over_tcp(*endpoint, input, sink, std::move(stop));
}

auto list_workspaces(std::optional<std::filesystem::path> config_directory)
    -> std::expected<std::vector<workspace_record>, ingress_error> {
  auto endpoint = workspace_endpoint(config_directory, workspace_authority::registry);
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  return list_workspaces_over_tcp(*endpoint);
}

auto register_host_workspace(std::optional<std::filesystem::path> config_directory, std::string_view canonical_root,
                             std::optional<std::string> display_name) -> std::expected<workspace_record, ingress_error> {
  auto endpoint = workspace_endpoint(config_directory, workspace_authority::registry);
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  return register_host_workspace_over_tcp(*endpoint, fresh_request_id(), canonical_root, std::move(display_name));
}

auto register_installed_workspace(std::optional<std::filesystem::path> config_directory, std::string request_id,
                                  std::string_view workspace_id, std::string_view canonical_host_root,
                                  std::string_view daemon_root, std::optional<std::string> display_name)
    -> std::expected<workspace_record, ingress_error> {
  auto endpoint = workspace_endpoint(config_directory, workspace_authority::registry);
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  return register_installed_workspace_over_tcp(*endpoint, std::move(request_id), workspace_id, canonical_host_root, daemon_root,
                                               std::move(display_name));
}

auto unregister_workspace(std::optional<std::filesystem::path> config_directory, std::optional<std::string> request_id,
                          std::string_view workspace_id, std::uint64_t expected_revision)
    -> std::expected<workspace_record, ingress_error> {
  auto endpoint = workspace_endpoint(config_directory, workspace_authority::registry);
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  return unregister_workspace_over_tcp(*endpoint, std::move(request_id).value_or(fresh_request_id()), workspace_id,
                                       expected_revision);
}

auto select_workspace(std::optional<std::filesystem::path> config_directory, std::string_view console_session_id,
                      std::string_view workspace_id, std::uint64_t expected_revision)
    -> std::expected<workspace_selection_record, ingress_error> {
  auto endpoint = workspace_endpoint(config_directory, workspace_authority::selection);
  if (!endpoint) {
    return std::unexpected(std::move(endpoint.error()));
  }
  return select_workspace_over_tcp(*endpoint, fresh_request_id(), console_session_id, workspace_id, expected_revision);
}

} // namespace centurion::cli
