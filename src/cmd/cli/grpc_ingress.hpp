/**
 * @file
 * @brief Declares CLI-private gRPC endpoint and run operations.
 *
 * The header isolates generated gRPC integration from the module-based CLI and presents the same ingress result
 * vocabulary used by the loopback adapter.
 * @see ingress.hpp
 * @see grpc_ingress.cpp
 */
#pragma once

#include "ingress.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace centurion::v1 {
class RunExecution;
} // namespace centurion::v1

namespace centurion::cli {

/** @brief Protocol-only gRPC endpoint selected from the CLI/TUI client profile. */
struct grpc_endpoint {
  std::string               target_;      /**< Literal gRPC Unix or TLS target. */
  bool                      tls_{};       /**< Whether mutual TLS credentials are required. */
  std::filesystem::path     trust_roots_; /**< TLS server trust roots. */
  std::filesystem::path     certificate_; /**< TLS client certificate chain. */
  std::filesystem::path     private_key_; /**< TLS client private key. */
  std::chrono::milliseconds deadline_{};  /**< Bounded caller deadline. */
};

/** @brief Resolve a configured Unix or TLS gRPC endpoint, rejecting loopback profiles. */
auto resolve_grpc_endpoint(std::optional<std::filesystem::path> config_directory_override)
    -> std::expected<grpc_endpoint, ingress_error>;

/** @brief Start a run through the selected authenticated gRPC endpoint. */
auto start_run_over_grpc(const grpc_endpoint& endpoint, const start_run_input& input)
    -> std::expected<start_run_outcome, ingress_error>;

/** @brief Retrieve a run through the selected authenticated gRPC endpoint. */
auto show_run_over_grpc(const grpc_endpoint& endpoint, const show_run_input& input)
    -> std::expected<show_run_outcome, ingress_error>;

/** @brief One `RunExecution` as `run executions` prints it; shared by the gRPC and TCP paths. */
auto execution_summary_of(const ::centurion::v1::RunExecution& row) -> execution_summary;

/** @brief List every supervised launch of one run through `ListRunExecutions`, all pages. */
auto list_executions_over_grpc(const grpc_endpoint& endpoint, const show_run_input& input)
    -> std::expected<list_executions_outcome, ingress_error>;

/**
 * @brief Follow a run with cooperative cancellation and cursor-based reconnect.
 * @note Each accepted event advances only the client-local durable cursor; an
 *       unavailable/deadline transport reconnect resumes after that cursor.
 */
auto watch_run_over_grpc(const grpc_endpoint& endpoint, const watch_run_input& input, const watch_run_line_sink& sink,
                         std::stop_token stop) -> std::expected<void, ingress_error>;

} // namespace centurion::cli
