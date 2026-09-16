/**
 * @file
 * @brief Declares lifecycle and dependencies for the owner-only Unix listener.
 *
 * Engine composition uses this private header to bind the service-plane socket to canonical services and executors
 * without exposing generated gRPC types through the daemon module interface.
 * @see centurion.config:service_plane
 * @see grpc_cq_pump.hpp
 */
#pragma once

#include "admission.hpp"

#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// This header is deliberately free of gRPC and Protocol Buffer types so it can
// be included from module units and headers alike: gRPC/Protobuf headers cannot
// compile inside a C++ module unit on the pinned toolchain (see
// ../../CMakeLists.txt). The implementation (unix_listener.cpp) is a plain
// translation unit that owns the async `RunService` server bound to an
// owner-only Unix-domain socket, its completion queue, and the routing through
// the shared `centurion::service::dispatch_*` boundary — the same header-
// boundary pattern the in-process adapter and the TLS/TCP listener (../tls) use.

namespace centurion::async {
class executor;
class io_executor;
class blocking_executor;
} // namespace centurion::async

namespace centurion::service {
class console_engine;
} // namespace centurion::service

namespace centurion::daemon {

/**
 * @brief Owner-only local gRPC `RunService` listener over a Unix-domain socket (ADR-0032, task 5292).
 *
 * This is the Unix-socket transport in ADR-0032's parity set
 * (embedded · in-process gRPC · **Unix-socket gRPC** · TLS/TCP gRPC). It hosts a
 * real asynchronous gRPC `RunService` server bound to an instance-fixed socket
 * beneath the persistent owner-only runtime directory, and routes every admitted
 * RPC through the shared `centurion::service::dispatch_*` boundary onto the one
 * owning `centurion::service::run_service`. It is a compatibility adapter over
 * the one application authority, never a second one.
 *
 * ## Identity (ADR-0032 "Transport parity, identity, and secure configuration")
 *
 * The configured local identity from the frozen `unix_service_listener` policy
 * maps to exactly one authenticated principal (`config::principal_`) and its
 * scopes. That principal is carried into the shared dispatch boundary; filesystem
 * access to the socket is never accepted as identity or as broader authorization,
 * and per-method/per-target authorization stays inside `run_service` after
 * authentication. The socket's parent directory and the socket itself are
 * owner-only; unsafe ownership, permissions, replacement, or path shape fails
 * before the listener is ready.
 *
 * ## Bind-time stale-socket recovery (decision 835)
 *
 * The socket name is fixed per daemon version, not unique per run, so an unclean
 * exit leaves a stale socket file this listener must clear at bind time (config
 * load deliberately no longer rejects an existing socket path). Before binding,
 * `create` probes the path: an existing socket whose peer refuses connection is
 * stale and is unlinked then rebound; a socket with a live listener answering
 * means another instance is running and startup fails rather than stomping it; an
 * absent path binds fresh. A foreign-owned or non-socket path is refused, never
 * replaced.
 *
 * ## Concurrency and shutdown (ADR-0032 "gRPC completion and shutdown ownership")
 *
 * Completion and shutdown ownership are identical to the in-process adapter: the
 * completion-queue drain thread owns no application state and only forwards
 * `(tag, ok)` into the task-5290 `completion_adapter`, RPC coroutines resume
 * exclusively through the daemon's libuv I/O executor, and synchronous
 * `run_service`/SQLite work is offloaded to the bounded blocking executor.
 * `shutdown` performs the fixed ordering — stop admission, cancel, drain within
 * the deadline, fence late producers, join gRPC-owned pollers — before the
 * executors or repositories are destroyed, then unlinks the owned socket.
 */
class unix_listener {
public:
  /** @brief Construction and runtime configuration for the owner-only Unix listener. */
  struct config {
    std::filesystem::path    socket_;            /**< Instance-fixed socket beneath the owner-only runtime directory. */
    std::string              principal_;         /**< Explicit authenticated principal for the mapped local identity. */
    std::vector<std::string> scopes_;            /**< Explicit local authority carried with the principal. */
    std::filesystem::path    database_path_;     /**< Migrated SQLite database opened per call. */
    std::string              policy_snapshot_{}; /**< Resolved canonical policy used by every StartRun admission. */
    std::string              budget_snapshot_{}; /**< Resolved canonical budget used by every StartRun admission. */
    async::io_executor*      io_executor_{};     /**< Daemon-owned libuv I/O executor; must outlive the listener. */
    async::blocking_executor*
        blocking_executor_{}; /**< Bounded synchronous read executor for non-mutating RPCs; must outlive the listener. */
    async::executor* writer_executor_{}; /**< Daemon-owned serialized writer queue; every mutating RPC's durable commit runs here
                                            (ADR-0032). Must outlive the listener. */
    service::console_engine* console_engine_{}; /**< Daemon-shared console engine/notifier used by the live console and model
                                                   follows. Required: `create` rejects a null engine rather than degrading every
                                                   follow to a call-local replay-only fallback. Must outlive the listener. */
    std::size_t subscriber_items_{128U};        /**< Per-subscriber queued item ceiling for served streams. */
    std::size_t subscriber_bytes_{8U * 1024U * 1024U}; /**< Per-subscriber queued serialized-byte ceiling for served streams. */
    std::size_t max_inflight_{256};                    /**< Bounded concurrently admitted completion records. */
    std::chrono::milliseconds drain_deadline_{5000};   /**< Time active RPC coroutines are given to finish at shutdown. */
    service::admission_probe  admission_{};  /**< Drain-aware admission probe supplied by the host that owns this process's
                                                lifecycle (ADR-0050). Empty admits every start, which is correct for a listener
                                                with no host lifecycle to drain. */
    service::quiescence_probe quiescence_{}; /**< Drain-aware probe for durable writes against *existing* state, which take no
                                                admission lease because none of them is a new submission (ADR-0051). Covers
                                                exactly the five mutating methods *this* transport registers -- `CancelRun`,
                                                `CreateConsoleSession`, `SubmitConsoleInput`, `CloseConsoleSession`,
                                                `SelectConsoleModel`. It does not reach `PauseRun`, `ResumeRun` or
                                                `AnswerInteraction`, which this listener does not serve; those are `tcp_listener`
                                                methods, and that transport now carries both probes and leases them (task 6742).
                                                Empty permits every write. */
  };

  /**
   * @brief Validate ownership, recover any stale socket, and start the async Unix `RunService` server.
   * @param configuration Socket path, mapped principal, database path, executors, and bounded limits.
   * @return A running listener bound to the owner-only socket, or a human-readable startup failure.
   */
  [[nodiscard]] static auto create(config configuration) -> std::expected<std::unique_ptr<unix_listener>, std::string>;

  /** @brief Shut the listener down (idempotent), join every gRPC-owned thread, and unlink the owned socket. */
  ~unix_listener();

  /** @brief Listeners cannot be copied. */
  unix_listener(const unix_listener&) = delete;

  /** @brief Listeners cannot be copy-assigned. */
  auto operator=(const unix_listener&) -> unix_listener& = delete;

  /** @brief Listeners cannot be moved while completion records and coroutines hold `this`. */
  unix_listener(unix_listener&&) = delete;

  /** @brief Listeners cannot be move-assigned while completion records and coroutines hold `this`. */
  auto operator=(unix_listener&&) -> unix_listener& = delete;

  /**
   * @brief Return the absolute path of the bound owner-only socket.
   * @return The socket path clients reach via a `unix:` gRPC target.
   */
  [[nodiscard]] auto socket_path() const -> const std::filesystem::path&;

  /**
   * @brief Perform the ADR-0032 shutdown ordering, then unlink the owned socket.
   *
   * Idempotent. No gRPC-owned thread, completion record, or RPC coroutine
   * outlives this call, so the caller may then destroy the executors safely.
   */
  auto shutdown() noexcept -> void;

private:
  struct impl;
  std::unique_ptr<impl> _impl;

  explicit unix_listener(std::unique_ptr<impl> implementation) noexcept;
};

/**
 * @brief Clean up a socket left after THIS process's bind attempt failed — unless a foreign daemon is live on it (task 5504, decision 835).
 *
 * A failed bind means this process never established a live listener at the path,
 * so the file present is either its own leftover, a stale file, or — in the
 * accepted decision-835 bind-race window — the now-live socket of a competing
 * daemon that won the bind after this process's pre-bind probe. Unconditionally
 * unlinking would let the losing binder delete the winner's live socket. This
 * removes the path only when it is a socket with no live listener answering;
 * a live foreign listener, a non-socket path, an absent path, or an
 * unclassifiable probe leaves the filesystem untouched.
 *
 * @param socket Absolute socket path from the failed bind attempt.
 * @return `true` only when a stale socket was removed.
 * @note Exposed for the owner-only listener's own bind-failure path and its
 *       focused decision-835/5504 test; it is not part of the serving surface.
 */
[[nodiscard]] auto unlink_socket_after_failed_bind(const std::filesystem::path& socket) noexcept -> bool;

} // namespace centurion::daemon
