/**
 * @file
 * @brief Declares the CLI engine's one-shot run and workspace operations.
 *
 * The command layer issues every non-interactive verb through this module, which owns transport selection, endpoint
 * discovery, and daemon capability gating so no presentation layer sees a wire adapter.
 * @see ingress.hpp
 * @see centurion.cli.console_controller
 */
module;

#include "ingress.hpp"

export module centurion.cli.engine;

import std;

namespace centurion::cli {

/**
 * @brief Start one workflow run through the configured daemon transport.
 * @param config_directory Optional endpoint/auth discovery override.
 * @param input Definition, input JSON, and idempotency key.
 * @return Durable start outcome, or a classified failure.
 */
export auto start_run(std::optional<std::filesystem::path> config_directory, const start_run_input& input)
    -> std::expected<start_run_outcome, ingress_error>;

/**
 * @brief Read one run's committed state through the configured daemon transport.
 * @param config_directory Optional endpoint/auth discovery override.
 * @param input Run identifier.
 * @return Durable snapshot, or a classified failure.
 */
export auto show_run(std::optional<std::filesystem::path> config_directory, const show_run_input& input)
    -> std::expected<show_run_outcome, ingress_error>;

/**
 * @brief Follow one run's committed events until terminal or stopped.
 * @param config_directory Optional endpoint/auth discovery override.
 * @param input Run identifier and exclusive replay cursor.
 * @param sink Invoked once per committed event, in sequence order.
 * @param stop Cancellation token; a stop request drains promptly and exits cleanly.
 * @return Success, or a classified failure.
 */
export auto watch_run(std::optional<std::filesystem::path> config_directory, const watch_run_input& input,
                      const watch_run_line_sink& sink, std::stop_token stop) -> std::expected<void, ingress_error>;

/**
 * @brief List the safe projections of every authorized workspace.
 *
 * Resolves the endpoint and gates on the daemon's advertised workspace registry
 * version before reading, so an unavailable or degraded capability fails closed
 * rather than returning an empty registry.
 * @param config_directory Optional endpoint/auth discovery override.
 * @return Safe workspace projections, or a classified failure.
 */
export auto list_workspaces(std::optional<std::filesystem::path> config_directory)
    -> std::expected<std::vector<workspace_record>, ingress_error>;

/**
 * @brief Register a host-native workspace under a freshly generated request identity.
 * @param config_directory Optional endpoint/auth discovery override.
 * @param canonical_root Canonical host-native root sent only to the daemon.
 * @param display_name Optional safe operator label.
 * @return Registered workspace projection, or a classified failure.
 */
export auto register_host_workspace(std::optional<std::filesystem::path> config_directory, std::string_view canonical_root,
                                    std::optional<std::string> display_name) -> std::expected<workspace_record, ingress_error>;

/**
 * @brief Register an installed-stack workspace under a caller-supplied durable request identity.
 * @param config_directory Optional endpoint/auth discovery override.
 * @param request_id Stack-authority durable request identity.
 * @param workspace_id Stable daemon workspace identity.
 * @param canonical_host_root Canonical host-native root.
 * @param daemon_root Stack-authority daemon mount target.
 * @param display_name Optional safe operator label.
 * @return Registered workspace projection, or a classified failure.
 */
export auto register_installed_workspace(std::optional<std::filesystem::path> config_directory, std::string request_id,
                                         std::string_view workspace_id, std::string_view canonical_host_root,
                                         std::string_view daemon_root, std::optional<std::string> display_name)
    -> std::expected<workspace_record, ingress_error>;

/**
 * @brief Unregister one workspace against an expected revision.
 * @param config_directory Optional endpoint/auth discovery override.
 * @param request_id Durable request identity; a fresh UUIDv7 is generated when absent.
 * @param workspace_id Stable daemon workspace identity.
 * @param expected_revision Revision shown by a prior daemon projection.
 * @return Final workspace projection, or a classified failure.
 */
export auto unregister_workspace(std::optional<std::filesystem::path> config_directory, std::optional<std::string> request_id,
                                 std::string_view workspace_id, std::uint64_t expected_revision)
    -> std::expected<workspace_record, ingress_error>;

/**
 * @brief Bind one durable console to a workspace revision.
 *
 * Gates on the daemon's advertised workspace selection version rather than its
 * registry version, since selection and registration are separately advertised.
 * @param config_directory Optional endpoint/auth discovery override.
 * @param console_session_id Durable console receiving the selection.
 * @param workspace_id Stable daemon workspace identity.
 * @param expected_revision Revision shown by a prior daemon projection.
 * @return Console-bound selection, or a classified failure.
 */
export auto select_workspace(std::optional<std::filesystem::path> config_directory, std::string_view console_session_id,
                             std::string_view workspace_id, std::uint64_t expected_revision)
    -> std::expected<workspace_selection_record, ingress_error>;

} // namespace centurion::cli
