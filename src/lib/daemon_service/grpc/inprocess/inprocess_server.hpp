/**
 * @file
 * @brief Declares lifecycle and channel access for the in-process gRPC server.
 *
 * Engine composition and parity tests use this exceptional private header to host the canonical service slice without
 * creating filesystem or network authority.
 * @see embedded_reference.hpp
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

// This header is deliberately free of gRPC and Protocol Buffer types so it can
// be included from module units and headers alike: gRPC/Protobuf headers cannot
// compile inside a C++ module unit on the pinned toolchain (see
// ../../CMakeLists.txt). Only `grpc::Channel` is forward-declared so the trusted
// in-process channel can be handed to a client stub by a plain translation unit;
// no gRPC header is required to *declare* the boundary. The implementation
// (inprocess_server.cpp) is a plain translation unit that owns the async
// `RunService` server, its completion queue, and the `run_service` dispatch
// boundary — the same header-boundary pattern `tcp_listener` uses.

namespace grpc {
class Channel;
} // namespace grpc

namespace centurion::async {
class executor;
class io_executor;
class blocking_executor;
} // namespace centurion::async

namespace centurion::daemon {

/**
 * @brief In-process gRPC `RunService` adapter over the one embedded application boundary (ADR-0032, task 5291).
 *
 * This is the in-process transport in ADR-0032's parity set. It hosts a real
 * asynchronous gRPC `RunService` server reachable only through gRPC's in-process
 * channel — no socket, no TLS — and routes every admitted RPC through the shared
 * `centurion::service::dispatch_*` boundary onto the one owning
 * `centurion::service::run_service`. It is a compatibility adapter over the one
 * application authority, never a second one: it owns no workflow transition,
 * request-ledger decision, or persistence projection.
 *
 * ## Concurrency (ADR-0032 "gRPC completion and shutdown ownership")
 *
 * The server owns gRPC's completion-queue drain thread; that thread owns no
 * Centurion application state and never blocks on database work — it only
 * forwards each `(tag, ok)` completion into the task-5290
 * `completion_adapter`, which resumes RPC coroutines exclusively through the
 * daemon's libuv I/O executor. Each RPC coroutine belongs to the adapter's one
 * structured scope; the synchronous `run_service`/SQLite dispatch is offloaded
 * to the bounded blocking executor and never runs on the I/O loop or a gRPC
 * poller thread, and never spans a coroutine suspension.
 *
 * ## Shutdown
 *
 * `shutdown` reuses the 5290 ordering: stop admission (gRPC server shutdown),
 * request cancellation and drain active calls within the deadline, fence late
 * completion producers, then join the completion-queue drain thread — all before
 * the caller destroys the I/O executor, the blocking executor, or any repository.
 */
class inprocess_server {
public:
  /** @brief Construction and runtime configuration for the in-process listener. */
  struct config {
    std::filesystem::path database_path_;     /**< Migrated SQLite database opened per call. */
    std::string           policy_snapshot_{}; /**< Resolved canonical policy used by every StartRun admission. */
    std::string           budget_snapshot_{}; /**< Resolved canonical budget used by every StartRun admission. */
    async::io_executor*   io_executor_{};     /**< Daemon-owned libuv I/O executor; must outlive the server. */
    async::blocking_executor*
        blocking_executor_{};            /**< Bounded synchronous read executor for non-mutating RPCs; must outlive the server. */
    async::executor* writer_executor_{}; /**< Daemon-owned serialized writer queue; every mutating RPC's durable commit runs here
                                            (ADR-0032). Must outlive the server. */
    std::size_t               max_inflight_{256};    /**< Bounded concurrently admitted completion records. */
    std::chrono::milliseconds drain_deadline_{5000}; /**< Time active RPC coroutines are given to finish at shutdown. */
    service::admission_probe  admission_{};  /**< Drain-aware admission probe supplied by the host that owns this process's
                                                lifecycle (ADR-0050). Forwarded into the `run_service` this adapter composes per
                                                StartRun dispatch, so the lease is taken at the durable boundary rather than here.
                                                Empty admits every start, which is correct for a server with no host lifecycle to
                                                drain; set both of this pair or neither (decision 1096), which `create` enforces.
                                                @see centurion::runtime::runtime_configuration::admission_probe_ */
    service::quiescence_probe quiescence_{}; /**< Drain-aware probe for durable writes (ADR-0051), taken on every mutating arm
                                                this adapter serves. `StartRun` is the only one: the in-process adapter registers
                                                exactly three methods, and the other two are reads. Empty permits every write.
                                                @see centurion::service::quiescence_probe for the per-transport rule. */
  };

  /**
   * @brief Build and start the async in-process `RunService` server.
   * @param configuration Database path, executors, and bounded runtime limits.
   * @return A running server exposing an in-process channel, or a human-readable failure.
   */
  [[nodiscard]] static auto create(config configuration) -> std::expected<std::unique_ptr<inprocess_server>, std::string>;

  /** @brief Shut the server down (idempotent) and join every gRPC-owned thread. */
  ~inprocess_server();

  /** @brief Servers cannot be copied. */
  inprocess_server(const inprocess_server&) = delete;

  /** @brief Servers cannot be copy-assigned. */
  auto operator=(const inprocess_server&) -> inprocess_server& = delete;

  /** @brief Servers cannot be moved while completion records and coroutines hold `this`. */
  inprocess_server(inprocess_server&&) = delete;

  /** @brief Servers cannot be move-assigned while completion records and coroutines hold `this`. */
  auto operator=(inprocess_server&&) -> inprocess_server& = delete;

  /**
   * @brief Return a client channel connected to this server in-process.
   * @return A gRPC in-process channel; a `RunService::Stub` built over it reaches only this server.
   * @note In-process only: the returned channel performs no socket or TLS I/O.
   */
  [[nodiscard]] auto in_process_channel() -> std::shared_ptr<grpc::Channel>;

  /**
   * @brief Perform the ADR-0032 shutdown ordering: stop, cancel, drain, fence, join.
   *
   * Idempotent. No gRPC-owned thread, completion record, or RPC coroutine
   * outlives this call, so the caller may then destroy the executors safely.
   */
  auto shutdown() noexcept -> void;

private:
  struct impl;
  std::unique_ptr<impl> _impl;

  explicit inprocess_server(std::unique_ptr<impl> implementation) noexcept;
};

} // namespace centurion::daemon
