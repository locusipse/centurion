/**
 * @file
 * @brief Declares lifecycle and dependencies for the loopback TCP listener.
 *
 * Engine composition supplies executors, services, notifier, token, and resource limits through this private boundary;
 * the listener contributes only authenticated framed transport behavior.
 * @see local_reference.hpp
 * @see console_service.hpp
 */
#pragma once

#include "admission.hpp"
#include "database_factory_handle.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

// This header is deliberately free of Protocol Buffer and `centurion.store`
// types so it can be included from the `centurion.daemon` module unit without
// dragging generated headers into a named-module translation unit. The
// implementation (tcp_listener.cpp) is a plain (non-module) translation unit
// that owns the Protobuf, socket, and `run_service` boundary — the same
// header-boundary pattern `centurion::service::run_service` and the daemon's
// `ingress` bridge already use.

namespace centurion::notify {
class run_notifier;
}
namespace centurion::async {
class blocking_executor;
class io_executor;
class thread_executor;
} // namespace centurion::async

namespace centurion::service {
class console_engine;

/**
 * @brief Loopback TCP transport slice for the embedded `centurion.v1` service.
 *
 * ADR-0003 selects a minimal loopback TCP framing of the existing
 * `centurion.v1` application services as the sole cross-boundary transport
 * between a host `centurion` CLI and a containerized `centuriond`, ahead of
 * the fuller Phase 2 gRPC socket adapter (tech-spec 468, decision "the
 * narrowest framing first"). This listener is that slice: it binds loopback
 * only and frames run operations plus console lifecycle/query and health
 * capability operations over TCP with semantics identical to the in-process
 * adapters.
 *
 * ## Threading
 *
 * The listening socket and every accepted connection are libuv handles owned
 * by the daemon's existing ADR-0002 I/O loop. Accept, read, write, disconnect,
 * and close callbacks therefore never block and require no transport-owned
 * threads. Parsed calls are admitted to the daemon's fixed-size blocking
 * executor for synchronous `run_service` and SQLite work; completions are
 * posted back to the I/O executor before touching a libuv handle.
 *
 * ## Store constraint
 *
 * Each connection worker opens its **own** SQLite connection to the same file
 * (WAL). `follow_run`'s contract explicitly requires a separate database
 * handle when a concurrent writer (the daemon's supervisors) is executing the
 * same run, and a per-connection handle satisfies that by construction.
 *
 * ## Auth (task 4992/4991/4993)
 *
 * Every framed request — unary or `WatchRun` — must present the loopback
 * bearer token (`~/.centurion/token`, `config::ensure_bearer_token`) before
 * it reaches the application service (tech-spec 468, "The host CLI
 * authenticates … with a bearer token" and "A call without a valid token is
 * rejected before it reaches the application service"). The request frame's
 * payload is `[64-byte hex token][serialized centurion.v1 request]`; the
 * `authenticate_frame` seam in tcp_listener.cpp slices and validates the
 * token prefix against `config::expected_token_` before the remaining bytes
 * are parsed as the method's Protobuf request. A missing or mismatched token
 * is rejected as a classified `invalid_argument` error frame (the wire
 * `centurion.v1.ErrorCode` enum has no dedicated unauthenticated/
 * permission-denied value, and this slice does not add one — see the wire
 * contract in tcp_listener.cpp).
 *
 * A successfully authenticated call receives an opaque principal derived from
 * the validated token with a one-way SHA-256 mapping. The raw credential is
 * never passed to or stored by the application service. StartRun dispatches
 * through the same durable `(principal, request_id)` ledger as embedded mode,
 * as required by accepted ADR-0005.
 *
 * ## Namespace bind (ADR-0004)
 *
 * The public API still has no address *parameter*: `config::bind_all_interfaces_`
 * is a closed boolean, not a general bind-address surface, and it is set by
 * `centuriond` from one container-only environment opt-in
 * (`CENTURION_CONTAINER_BIND=1`) and by nothing else — no CLI flag or
 * `~/.centurion/config` key can widen it. Left at its default `false`, the
 * socket is always bound to `127.0.0.1` and a non-loopback or public bind is
 * impossible by construction, exactly as before ADR-0004. Set `true` (only
 * ever done by `centuriond` inside a container), it binds every interface
 * *within that container's own network namespace* so a compose
 * host-`127.0.0.1`-published port can reach it; see ADR-0004 for why that is
 * still never a public/off-host bind.
 */
class tcp_listener {
public:
  /** @brief Construction and runtime configuration for the loopback listener. */
  struct config {
    std::filesystem::path   database_path_; /**< Identity-only database path retained for diagnostics and direct service tests. */
    database_factory_handle database_factory_{};   /**< Checked source for independently minted daemon connections. */
    std::uint16_t           port_{};               /**< Loopback port; 0 requests an ephemeral port. */
    notify::run_notifier*   notifier_{};           /**< Shared in-process notifier for live follow; null selects poll fallback. */
    std::chrono::milliseconds poll_interval_{250}; /**< Follow poll interval used only when no notifier is attached. */
    // These preserve the established direct-listener composition defaults. The
    // daemon composition overwrites both fields from its validated immutable
    // service-plane snapshot before the listener is made ready.
    std::size_t   artifact_chunk_bytes_{256U * 1024U};        /**< Frozen service-plane artifact transfer chunk ceiling. */
    std::uint64_t artifact_total_bytes_{64U * 1024U * 1024U}; /**< Frozen service-plane artifact object ceiling. */
    std::size_t   max_frame_bytes_{8U * 1024U * 1024U}; /**< Largest accepted frame payload; larger is a classified rejection. */
    std::size_t   max_stream_output_frames_{32}; /**< Maximum live responses admitted per connection but not yet written. */
    std::size_t   stream_output_refuse_nth_frame_{
        0};                      /**< Test-only: force the Nth stream frame on a connection to be refused (0 disables). */
    std::string expected_token_; /**< Required 64-character lowercase hex bearer token every request frame must present. */
    async::io_executor*       io_executor_{};       /**< Daemon-owned readiness executor; must outlive the listener. */
    async::blocking_executor* blocking_executor_{}; /**< Bounded synchronous service/store executor. */
    async::thread_executor*   writer_executor_{};   /**< Process-owned serialized queue for every mutating SQLite transaction. */
    console_engine* console_engine_{}; /**< Required daemon-owned console operations, reconciled before socket readiness. */
    // Resolved `workspace.tools.enabled`, frozen for the daemon invocation. It is
    // the configuration axis of workspace capability advertisement and nothing
    // else: it decides whether the daemon *tells* a client the workspace read
    // tool is on offer. It grants no authority, registers no tool, and does not
    // enable or disable the read runtime, which is gated per turn by the durable
    // grant and snapshot. Default `false` fails advertisement closed.
    bool        workspace_tools_enabled_{false}; /**< Frozen `workspace.tools.enabled`; advertisement opt-in only. */
    std::string run_policy_snapshot_{};          /**< Validated canonical policy for run admission. */
    std::string run_budget_snapshot_{};          /**< Validated canonical resource ceiling for run admission. */
    std::function<void(std::string_view, bool, bool)> control_signal_{}; /**< Stop workflow/activity work after control commit. */
    bool                                              bind_all_interfaces_{
        false}; /**< ADR-0004 container-only opt-in; see the class doc comment. Never set from a CLI flag. */
    // Whatever issues these leases must outlive the listener: a shutdown drains
    // queued writer jobs, and each releases the lease it carries as it is
    // destroyed. `centuriond` satisfies this by declaring its host lifecycle ahead
    // of its runtime (src/cmd/daemon/main.cpp).
    admission_probe admission_{};   /**< Drain-aware admission probe supplied by the host that owns this process's lifecycle
                                       (ADR-0050). Forwarded into the `run_service` this transport builds per dispatch, so the
                                       lease is taken at the durable boundary under the mutex that moves lifecycle state, never
                                       at the frame edge. Empty admits every start. */
    quiescence_probe quiescence_{}; /**< Drain-aware probe for durable writes against *existing* state, which take no admission
                                       lease because none of them is a new submission (ADR-0051). Covers every mutating method
                                       byte this transport routes — derived from `rpc_semantics(operation).mutating_`, not from
                                       a hand-kept list — including `PauseRun`, `ResumeRun` and `AnswerInteraction`, which no
                                       other transport serves. Empty permits every write. */
  };

  /**
   * @brief Bind a loopback TCP socket and start accepting connections.
   * @param configuration Database path, port, follow, and auth configuration.
   * @return A running listener, or a human-readable configuration/bind/socket failure.
   * @pre `config::expected_token_` is exactly 64 lowercase hexadecimal characters.
   * @note The socket is bound to `127.0.0.1` unless `config::bind_all_interfaces_`
   *       is set (ADR-0004, container-only); there is no address parameter,
   *       so a public bind outside that one closed boolean is impossible by
   *       construction.
   */
  [[nodiscard]] static auto create(config configuration) -> std::expected<std::unique_ptr<tcp_listener>, std::string>;

  /** @brief Stop accepting and tear down every active loop-owned connection. */
  ~tcp_listener();

  /** @brief Listeners cannot be copied. */
  tcp_listener(const tcp_listener&) = delete;

  /** @brief Listeners cannot be copy-assigned. */
  auto operator=(const tcp_listener&) -> tcp_listener& = delete;

  /** @brief Listeners cannot be moved while loop callbacks hold `this`. */
  tcp_listener(tcp_listener&&) = delete;

  /** @brief Listeners cannot be move-assigned while their worker threads hold `this`. */
  auto operator=(tcp_listener&&) -> tcp_listener& = delete;

  /**
   * @brief Return the loopback port the listener is bound to.
   * @return Bound port; the resolved ephemeral port when `config::port_` was 0.
   */
  [[nodiscard]] auto port() const noexcept -> std::uint16_t;

  /**
   * @brief Report whether the listener actually bound loopback-only.
   * @return True when the bound address is `127.0.0.1` (the default and every
   *         non-container invocation); false only when `config::bind_all_interfaces_`
   *         was set and the socket bound every interface in the process's
   *         network namespace (ADR-0004). Derived from the real bound address
   *         (`getsockname`), not merely echoed from the requested configuration.
   */
  [[nodiscard]] auto loopback_only() const noexcept -> bool;

  /**
   * @brief Stop accepting, cancel active follows, and drain every connection.
   *
   * Idempotent. Stops loop-owned admission, closes every accepted handle,
   * requests cooperative stop on admitted blocking work, and waits until all
   * loop callbacks and blocking jobs have drained. No handle outlives this call.
   */
  auto shutdown() noexcept -> void;

private:
  struct impl;
  std::unique_ptr<impl> _impl;

  explicit tcp_listener(std::unique_ptr<impl> implementation) noexcept;
};

} // namespace centurion::service
