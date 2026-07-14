#pragma once

#include "ingress.hpp"

#include <cstdint>

// This header is deliberately free of Protocol Buffer and raw-socket types so
// it can be included from the `centurion.cli` module unit without dragging
// generated headers into a named-module translation unit. The implementation
// (tcp_ingress.cpp) is a plain (non-module) translation unit that owns the
// Protobuf and POSIX socket boundary — the same pattern `ingress.cpp` uses
// for the embedded transport and `centurion::service::tcp_listener` uses on
// the daemon side.

namespace centurion::cli {

/**
 * @brief Resolved loopback TCP endpoint and bearer credential for the daemon transport.
 *
 * Host, port, and token together are everything `start_run_over_tcp` /
 * `show_run_over_tcp` / `watch_run_over_tcp` need to frame a call; see
 * `resolve_tcp_endpoint` for how the port and token are discovered.
 */
struct tcp_endpoint {
  std::string   host_{"127.0.0.1"}; /**< Always loopback; there is no host override surface (tech-spec 468). */
  std::uint16_t port_{};            /**< Daemon's loopback TCP listener port. */
  std::string   token_;             /**< 64-character hex bearer token presented on every call (task 4992). */
};

/**
 * @brief Resolve the daemon's loopback TCP endpoint through `centurion::config`.
 *
 * Applies the same GAP-011-narrowed precedence the daemon's listener uses
 * (`centurion::config::resolve_endpoint_port`: built-in default <
 * `~/.centurion/config` < `CENTURION_PORT`) and reads the loopback bearer
 * token the daemon wrote (`centurion::config::ensure_bearer_token`), so a CLI
 * invocation with no `--database` flag targets exactly the endpoint the
 * daemon is actually listening on.
 *
 * @param config_directory_override Overrides `~/.centurion`; primarily tests
 *        (`--config-dir`) and the mapped-volume container CLI.
 * @return Resolved endpoint, or a classified `ingress_error`.
 */
auto resolve_tcp_endpoint(std::optional<std::filesystem::path> config_directory_override)
    -> std::expected<tcp_endpoint, ingress_error>;

/**
 * @brief Start a workflow run over the loopback TCP transport.
 *
 * Frames and sends a `StartRun` request per tech-spec 468's wire contract
 * (`[64-byte hex token][serialized centurion.v1 request]`), and produces the
 * identical `start_run_outcome`/`ingress_error` shapes `start_run` (embedded)
 * produces, so `dispatch` (src/cmd/cli/app.cpp) prints and exit-codes both
 * transports through one shared code path (task embedded-database-mode,
 * "embedded and TCP transports return identical service semantics").
 *
 * @param endpoint Resolved daemon endpoint and bearer token.
 * @param input    Definition, input JSON, and idempotency key (`database_path_` is ignored).
 * @return Durable start outcome, or a classified `ingress_error`.
 */
auto start_run_over_tcp(const tcp_endpoint& endpoint, const start_run_input& input)
    -> std::expected<start_run_outcome, ingress_error>;

/**
 * @brief Retrieve one run's committed status over the loopback TCP transport.
 * @param endpoint Resolved daemon endpoint and bearer token.
 * @param input    Run id (`database_path_` is ignored).
 * @return Durable snapshot, or a classified `ingress_error`.
 */
auto show_run_over_tcp(const tcp_endpoint& endpoint, const show_run_input& input)
    -> std::expected<show_run_outcome, ingress_error>;

/**
 * @brief Follow one run's committed events over the loopback TCP transport until terminal or stopped.
 *
 * Issues a live (non-`replay_only`) `WatchRun` and delivers each response to
 * @p sink in sequence order, exactly mirroring `watch_run`'s (embedded)
 * cancellation contract: a stop request drains the connection and returns
 * success, matching the SIGINT-during-watch contract (Decision 658).
 *
 * @param endpoint Resolved daemon endpoint and bearer token.
 * @param input    Run id, cursor, and poll interval (`database_path_` and
 *                 `poll_interval_` are ignored — the daemon's own notifier
 *                 drives live delivery, not client-side polling).
 * @param sink     Invoked once per event, in sequence order.
 * @param stop     Cancellation token; a stop request drains promptly and exits cleanly.
 * @return Success, or a classified `ingress_error`.
 */
auto watch_run_over_tcp(const tcp_endpoint& endpoint, const watch_run_input& input, const watch_run_line_sink& sink,
                        std::stop_token stop) -> std::expected<void, ingress_error>;

} // namespace centurion::cli
