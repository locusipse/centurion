#pragma once

#include "run_service.hpp"

#include <chrono>
#include <cstddef>
#include <expected>
#include <google/protobuf/message.h>
#include <optional>
#include <span>
#include <stop_token>
#include <string_view>

namespace centurion::service {

/** @brief Canonical operation identities for the currently implemented application-service surface. */
enum class rpc_operation {
  start_run,
  get_run,
  watch_run,
  prepare_run_follow,
  pause_run,
  resume_run,
  cancel_run,
  create_console,
  get_console,
  list_consoles,
  close_console,
  submit_console,
  watch_console,
  command_catalog,
  refresh_models,
  list_models,
  explain_model,
  get_console_model_selection,
  select_console_model,
  watch_models,
  check_health,
  list_interactions,
  answer_interaction,
  register_workspace,
  unregister_workspace,
  list_workspaces,
  show_workspace,
  select_workspace,
  get_agent_turn,
};

/** @brief Idempotency behavior fixed for one public operation. */
enum class rpc_idempotency { read_only, request_ledger, achieved_state, stream_cursor };

/** @brief Immutable canonical semantics for one public operation. */
struct rpc_operation_semantics {
  std::string_view          name_;       /**< Fully qualified method name. */
  std::string_view          capability_; /**< Required health capability, or empty for the baseline run/health surface. */
  std::size_t               maximum_request_bytes_;  /**< Maximum serialized request bytes, excluding transport credentials. */
  std::size_t               maximum_response_bytes_; /**< Maximum serialized unary response or individual stream item bytes. */
  std::chrono::milliseconds default_deadline_;       /**< Deadline used when the caller supplies none. */
  std::chrono::milliseconds maximum_deadline_;       /**< Largest caller-supplied deadline. */
  rpc_idempotency           idempotency_;            /**< Durable replay/achieved-state contract. */
  bool                      mutating_;               /**< True when a durable commit may occur. */
  bool                      accepts_field_mask_;     /**< True only for an explicitly supported mask projection/update. */
};

/** @brief Normalized transport-independent call context. */
struct rpc_call_context {
  std::chrono::steady_clock::time_point    started_at_{std::chrono::steady_clock::now()}; /**< Admission time. */
  std::optional<std::chrono::milliseconds> requested_deadline_{};                         /**< Caller deadline, when supplied. */
  std::stop_token                          stop_{};                                       /**< Cooperative cancellation source. */
};

/** @brief Return the canonical contract for one shipped operation. */
[[nodiscard]] auto rpc_semantics(rpc_operation operation) noexcept -> const rpc_operation_semantics&;

/** @brief Validate deadline and cancellation at a pre- or post-commit safe point. */
[[nodiscard]] auto validate_rpc_call(rpc_operation operation, const rpc_call_context& context, bool durable_commit = false)
    -> std::expected<void, error>;

/** @brief Validate serialized size, UTF-8, enums, and unknown fields for a parsed request. */
[[nodiscard]] auto validate_rpc_request(rpc_operation operation, const ::google::protobuf::Message& request,
                                        const rpc_call_context& context = {}) -> std::expected<void, error>;

/** @brief Validate the canonical serialized response ceiling. */
[[nodiscard]] auto validate_rpc_response(rpc_operation operation, const ::google::protobuf::Message& response)
    -> std::expected<void, error>;

/** @brief Validate a canonical non-overlapping allowlisted field mask and a non-empty effective update. */
[[nodiscard]] auto validate_field_mask(std::span<const std::string_view> paths, std::span<const std::string_view> allowlist,
                                       std::span<const std::string_view> immutable_paths, bool has_effective_update)
    -> std::expected<void, error>;

} // namespace centurion::service
