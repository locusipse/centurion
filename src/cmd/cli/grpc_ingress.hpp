/**
 * @file
 * @brief Declares CLI-private gRPC endpoint, capability, run, and artifact operations.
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
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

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

/** @brief Server-advertised capability versions used to fail closed before optional operations. */
struct service_capabilities {
  std::map<std::string, std::uint32_t> versions_; /**< Exact health capability map. */

  /** @brief Test whether a capability is advertised at a non-zero version. */
  [[nodiscard]] auto supports(std::string_view capability, std::uint32_t minimum_version = 1U) const -> bool;
};

/** @brief One immutable artifact downloaded entirely through ArtifactService. */
struct artifact_download {
  std::string            artifact_id_;  /**< Daemon artifact identity. */
  std::vector<std::byte> bytes_;        /**< Exact streamed content bytes. */
  std::uint64_t          size_bytes_{}; /**< Terminal daemon size evidence. */
  std::vector<std::byte> sha256_;       /**< Terminal daemon SHA-256 evidence. */
};

/** @brief Resolve a configured Unix or TLS gRPC endpoint, rejecting loopback profiles. */
auto resolve_grpc_endpoint(std::optional<std::filesystem::path> config_directory_override)
    -> std::expected<grpc_endpoint, ingress_error>;

/**
 * @brief Negotiate capabilities through the daemon HealthService.
 * @return Advertised versions, or a failed-precondition error when the selected
 *         gRPC listener does not expose HealthService; no local capability is synthesized.
 */
auto negotiate_grpc_capabilities(const grpc_endpoint& endpoint) -> std::expected<service_capabilities, ingress_error>;

/** @brief Start a run through the selected authenticated gRPC endpoint. */
auto start_run_over_grpc(const grpc_endpoint& endpoint, const start_run_input& input)
    -> std::expected<start_run_outcome, ingress_error>;

/** @brief Retrieve a run through the selected authenticated gRPC endpoint. */
auto show_run_over_grpc(const grpc_endpoint& endpoint, const show_run_input& input)
    -> std::expected<show_run_outcome, ingress_error>;

/**
 * @brief Follow a run with cooperative cancellation and cursor-based reconnect.
 * @note Each accepted event advances only the client-local durable cursor; an
 *       unavailable/deadline transport reconnect resumes after that cursor.
 */
auto watch_run_over_grpc(const grpc_endpoint& endpoint, const watch_run_input& input, const watch_run_line_sink& sink,
                         std::stop_token stop) -> std::expected<void, ingress_error>;

/**
 * @brief Download and verify authorized artifact bytes from offset zero.
 * @note The client never opens a workspace path. A nonzero caller offset is
 *       rejected because it has no trusted prefix hash state; transport
 *       reconnects resume internally from the last complete metadata-sized
 *       chunk already accepted into memory.
 */
auto download_artifact_over_grpc(const grpc_endpoint& endpoint, const service_capabilities& capabilities,
                                 std::string_view console_session_id, std::string_view artifact_id, std::uint64_t offset,
                                 std::stop_token stop) -> std::expected<artifact_download, ingress_error>;

} // namespace centurion::cli
