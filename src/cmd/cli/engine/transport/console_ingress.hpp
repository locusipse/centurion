/**
 * @file
 * @brief Declares the CLI-private loopback console ingress contract.
 *
 * This exceptional header shares wire records and console operations between the conventional TCP implementation and
 * module-based console controller without exposing them as public reusable APIs.
 * @see console_controller.cppm
 * @see tcp_ingress.hpp
 */
#pragma once

#include "ingress.hpp"
#include "tcp_ingress.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace centurion::cli {

/** @brief Transport-neutral durable console-session projection. */
struct console_session_record {
  std::string                id_;
  std::optional<std::string> title_;
  std::string                status_;
  std::uint64_t              last_entry_sequence_{};
};

/** @brief Transport-neutral linked-run projection carried by an entry. */
struct console_run_link_record {
  std::string run_id_;
  std::string relationship_;
};

/** @brief Transport-neutral current projection of a linked workflow run. */
struct console_run_record {
  std::string   run_id_;
  std::string   status_;
  std::uint64_t last_event_sequence_{};
};

/** @brief Transport-neutral status transition from one linked run's history. */
struct console_run_status_record {
  std::string                run_id_;
  std::optional<std::string> status_;
  std::uint64_t              sequence_{};
};

/** @brief Daemon-authorized instruction to follow one linked run from an explicit cursor. */
struct console_follow_directive_record {
  std::string   console_session_id_;
  std::string   run_id_;
  std::uint64_t after_sequence_{};
  std::uint64_t current_sequence_{};
};

/** @brief Transport-neutral argument metadata from the daemon command catalog. */
struct console_command_argument_record {
  std::string              name_;
  bool                     required_{};
  bool                     repeated_{};
  std::vector<std::string> candidates_;
};

/** @brief Transport-neutral command metadata supplied by the daemon. */
struct console_command_record {
  std::string                                  key_;
  std::vector<std::string>                     path_;
  std::string                                  summary_;
  std::string                                  usage_;
  bool                                         mutating_{};
  bool                                         available_{};
  std::optional<std::string>                   required_capability_;
  std::vector<console_command_argument_record> arguments_;
};

/** @brief Versioned authoritative command catalog supplied by the daemon. */
struct console_command_catalog_record {
  std::uint32_t                       version_{};
  std::vector<console_command_record> commands_;
};

/** @brief Bounded daemon-owned model identity used only for CLI presentation and completion. */
struct model_catalog_completion_record {
  std::string provider_;
  std::string model_;
  bool        selection_eligible_{};
};

/** @brief One bounded exact model row returned by the daemon catalog service. */
struct model_catalog_record {
  std::string provider_;
  std::string model_;
  std::string state_;
  std::string reason_;
  bool        selection_eligible_{};
};

/** @brief Shared authority boundary for one daemon model-catalog page. */
struct model_catalog_snapshot_record {
  std::string   key_;
  std::uint64_t catalog_revision_{};
  std::string   availability_evidence_;
};

/** @brief One bounded page of exact daemon model identities. */
struct model_catalog_page_record {
  std::string                       page_token_;
  std::string                       next_page_token_;
  std::vector<model_catalog_record> models_;
  model_catalog_snapshot_record     snapshot_;
};

/** @brief Current or newly committed durable console model selection. */
struct console_model_selection_record {
  std::string                console_session_id_;
  std::uint64_t              revision_{};
  std::string                mode_;
  std::optional<std::string> provider_;
  std::optional<std::string> model_;
};

/** @brief One durable model catalog watch cursor notification. */
struct model_catalog_revision_record {
  std::uint64_t sequence_{};
};

/** @brief Bounded outcome of an authenticated daemon model refresh. */
struct model_refresh_record {
  std::uint64_t catalog_revision_{};
};

/** @brief Transport-neutral committed console entry. */
struct console_entry_record {
  std::string                                      id_;
  std::string                                      console_session_id_;
  std::uint64_t                                    sequence_{};
  std::string                                      kind_;
  std::string                                      content_json_;
  std::optional<std::string>                       turn_status_;
  std::vector<console_run_link_record>             run_links_;
  std::optional<std::string>                       text_;
  std::optional<std::string>                       status_;
  std::optional<std::string>                       summary_;
  std::optional<std::string>                       run_id_;
  std::optional<console_follow_directive_record>   follow_directive_;
  bool                                             shows_command_catalog_{};
  std::optional<std::size_t>                       pending_interaction_count_;
  std::vector<std::string>                         pending_interaction_ids_;
  bool                                             replaces_pending_interactions_{};
  std::optional<std::string>                       resolved_interaction_id_;
  std::vector<std::pair<std::string, std::string>> structured_fields_;
  std::vector<std::string>                         terminal_interaction_ids_;
};

/** @brief Durable outcome returned after daemon-side input classification. */
struct console_submission_record {
  std::string                         disposition_;
  std::optional<console_entry_record> input_entry_;
  std::optional<console_entry_record> result_entry_;
};

/** @brief Safe daemon workspace projection with canonical roots omitted. */
struct workspace_record {
  std::string                id_;
  std::uint64_t              revision_{};
  std::optional<std::string> display_name_;
  std::string                status_;
  std::string                registration_mode_;
  std::string                mount_mode_;
};

/** @brief Explicit daemon-owned console workspace selection. */
struct workspace_selection_record {
  std::string      console_session_id_;
  workspace_record workspace_;
};

/** @brief Health-negotiated executable workspace protocol versions. */
struct workspace_capability_record {
  bool          serving_{};
  std::uint32_t registry_version_{};
  std::uint32_t selection_version_{};
};

auto workspace_capabilities_over_tcp(const tcp_endpoint& endpoint) -> std::expected<workspace_capability_record, ingress_error>;
auto list_workspaces_over_tcp(const tcp_endpoint& endpoint) -> std::expected<std::vector<workspace_record>, ingress_error>;
auto register_host_workspace_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view canonical_root,
                                      std::optional<std::string> display_name) -> std::expected<workspace_record, ingress_error>;
auto register_installed_workspace_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view workspace_id,
                                           std::string_view canonical_host_root, std::string_view daemon_root,
                                           std::optional<std::string> display_name)
    -> std::expected<workspace_record, ingress_error>;
auto unregister_workspace_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view workspace_id,
                                   std::uint64_t expected_revision) -> std::expected<workspace_record, ingress_error>;
auto select_workspace_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view console_session_id,
                               std::string_view workspace_id, std::uint64_t expected_revision)
    -> std::expected<workspace_selection_record, ingress_error>;

using console_entry_sink          = std::function<std::expected<void, ingress_error>(const console_entry_record&)>;
using console_run_status_sink     = std::function<std::expected<void, ingress_error>(const console_run_status_record&)>;
using model_catalog_revision_sink = std::function<std::expected<void, ingress_error>(const model_catalog_revision_record&)>;

auto console_content_equal(std::string_view left, std::string_view right) -> bool;

auto create_console_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::optional<std::string> title)
    -> std::expected<console_session_record, ingress_error>;
auto get_console_over_tcp(const tcp_endpoint& endpoint, std::string_view session_id)
    -> std::expected<console_session_record, ingress_error>;
auto list_consoles_over_tcp(const tcp_endpoint& endpoint, bool include_closed)
    -> std::expected<std::vector<console_session_record>, ingress_error>;
auto close_console_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view session_id)
    -> std::expected<console_session_record, ingress_error>;
auto get_console_command_catalog_over_tcp(const tcp_endpoint& endpoint)
    -> std::expected<console_command_catalog_record, ingress_error>;
auto list_model_completion_records_over_tcp(const tcp_endpoint& endpoint)
    -> std::expected<std::vector<model_catalog_completion_record>, ingress_error>;
auto list_models_over_tcp(const tcp_endpoint& endpoint, std::string page_token)
    -> std::expected<model_catalog_page_record, ingress_error>;
auto get_console_model_selection_over_tcp(const tcp_endpoint& endpoint, std::string_view session_id)
    -> std::expected<console_model_selection_record, ingress_error>;
auto select_console_model_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view session_id,
                                   std::uint64_t expected_revision, std::optional<std::string> provider,
                                   std::optional<std::string> model)
    -> std::expected<console_model_selection_record, ingress_error>;
auto refresh_models_over_tcp(const tcp_endpoint& endpoint, std::string request_id)
    -> std::expected<model_refresh_record, ingress_error>;
auto watch_models_over_tcp(const tcp_endpoint& endpoint, std::uint64_t after_revision, bool replay_only,
                           const model_catalog_revision_sink& sink, std::stop_token stop) -> std::expected<void, ingress_error>;
auto submit_console_over_tcp(const tcp_endpoint& endpoint, std::string request_id, std::string_view session_id,
                             std::string_view input) -> std::expected<console_submission_record, ingress_error>;
auto watch_console_over_tcp(const tcp_endpoint& endpoint, std::string_view session_id, std::uint64_t after_sequence,
                            bool replay_only, const console_entry_sink& sink, std::stop_token stop)
    -> std::expected<void, ingress_error>;
auto get_linked_run_over_tcp(const tcp_endpoint& endpoint, std::string_view run_id)
    -> std::expected<console_run_record, ingress_error>;
auto watch_linked_run_over_tcp(const tcp_endpoint& endpoint, std::string_view run_id, std::uint64_t after_sequence,
                               const console_run_status_sink& sink, std::stop_token stop,
                               std::optional<std::string_view> console_session_id = std::nullopt)
    -> std::expected<void, ingress_error>;

} // namespace centurion::cli
