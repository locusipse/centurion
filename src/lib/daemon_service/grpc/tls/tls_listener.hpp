/**
 * @file
 * @brief Declares lifecycle and dependencies for the remote mutual-TLS listener.
 *
 * Engine composition supplies frozen service-plane policy, executors, stores, and console services through this
 * private boundary; the listener owns only authenticated transport adaptation.
 * @see centurion.config:service_plane
 * @see centurion.daemon.grpc_runtime
 */
#pragma once

#include "admission.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>

// This header is deliberately free of gRPC and Protocol Buffer types so it can
// be included from module units and headers alike: gRPC/Protobuf headers cannot
// compile inside a C++ module unit on the pinned toolchain (see
// ../../CMakeLists.txt). The implementation (tls_listener.cpp) is a plain
// translation unit that owns the async `RunService` server bound to a TCP
// endpoint with TLS 1.3 mutual authentication, its completion queue, and the
// routing through the shared `centurion::service::dispatch_*` boundary — the
// same header-boundary pattern the in-process and Unix-socket adapters use.

namespace centurion::async {
class executor;
class io_executor;
class blocking_executor;
} // namespace centurion::async

namespace centurion::config {
struct service_plane_snapshot;
} // namespace centurion::config

namespace centurion::service {
class console_engine;
} // namespace centurion::service

namespace centurion::daemon {

/**
 * @brief Optional remote gRPC `RunService` listener over TLS 1.3 mutual-auth TCP (ADR-0032, task 5293).
 *
 * This is the TLS/TCP transport in ADR-0032's parity set
 * (embedded · in-process gRPC · Unix-socket gRPC · **TLS/TCP gRPC**). It is the
 * sibling of the owner-only Unix listener, differing by a network bind and
 * mutual-TLS credentials instead of an owner-only socket. It hosts a real
 * asynchronous gRPC `RunService` server and routes every *admitted* RPC through
 * the shared `centurion::service::dispatch_*` boundary onto the one owning
 * `centurion::service::run_service`. It is a compatibility adapter over the one
 * application authority, never a second one.
 *
 * ## Default-off admission (ADR-0032 "Transport parity, identity, and secure configuration")
 *
 * Remote TLS/TCP is disabled by default. `create` binds a TCP port only when the
 * frozen `config::remote_service_listener` policy is `enabled_` *and* complete:
 * an explicit bind, TLS 1.3 mutual authentication, configured trust roots, a
 * server certificate and key, and a non-empty exact fingerprint→principal map.
 * If the complete remote policy is not present, `create` performs no bind at all
 * and returns the disabled result — remote admission stays off.
 *
 * ## Identity by exact leaf fingerprint only
 *
 * Each admitted call maps the SHA-256 of the presented leaf certificate's DER
 * encoding to exactly one configured principal and its scopes (see
 * `tls_identity.hpp`). Subject names, issuer text, CA membership alone, and
 * partial/normalized fingerprints do not select a principal. An absent,
 * malformed, untrusted, expired, or unmapped certificate fails closed — no
 * principal, reject — before any domain mutation. Untrusted/expired/absent are
 * refused by the TLS layer at handshake; a trusted-but-unmapped leaf is refused
 * by the post-handshake fingerprint check before dispatch. Authorization stays
 * per method/target inside `run_service` after authentication.
 *
 * ## Redacted peer material (ADR-0032)
 *
 * Certificate and key bytes stay outside SQLite and logs. Only redacted version
 * digests are retained for audit/effective-config (see `describe_remote_material`).
 *
 * ## Concurrency and shutdown (ADR-0032 "gRPC completion and shutdown ownership")
 *
 * Completion and shutdown ownership are identical to the Unix and in-process
 * adapters: the completion-queue drain thread owns no application state and only
 * forwards `(tag, ok)` into the task-5290 `completion_adapter`, RPC coroutines
 * resume exclusively through the daemon's libuv I/O executor, and synchronous
 * `run_service`/SQLite work is offloaded to the bounded blocking executor.
 * `shutdown` performs the fixed ordering — stop admission, cancel, drain within
 * the deadline, fence late producers, join gRPC-owned pollers — before the
 * executors or repositories are destroyed.
 */
class tls_listener {
public:
  /** @brief Construction and runtime configuration for the remote TLS listener. */
  struct config {
    /**
     * @brief Frozen service-plane snapshot; its `remote_` policy is consumed, never re-parsed.
     *
     * Config load already validated the bind, the readable real-file trust-root,
     * certificate, and key references, and the exact fingerprint authority map.
     * Must outlive the listener.
     */
    const ::centurion::config::service_plane_snapshot* snapshot_{};
    std::filesystem::path                              database_path_; /**< Migrated SQLite database opened per call. */
    std::string         policy_snapshot_{}; /**< Resolved canonical policy used by every StartRun admission. */
    std::string         budget_snapshot_{}; /**< Resolved canonical budget used by every StartRun admission. */
    async::io_executor* io_executor_{};     /**< Daemon-owned libuv I/O executor; must outlive the listener. */
    async::blocking_executor*
        blocking_executor_{}; /**< Bounded synchronous read executor for non-mutating RPCs; must outlive the listener. */
    async::executor* writer_executor_{}; /**< Daemon-owned serialized writer queue; every mutating RPC's durable commit runs here
                                            (ADR-0032). Must outlive the listener. */
    service::console_engine* console_engine_{}; /**< Daemon-shared console engine/notifier used by live console and model follows;
                                                   must outlive listener. */
    std::size_t               max_inflight_{256};    /**< Bounded concurrently admitted completion records. */
    std::chrono::milliseconds drain_deadline_{5000}; /**< Time active RPC coroutines are given to finish at shutdown. */
    service::admission_probe  admission_{};  /**< Drain-aware admission probe supplied by the host that owns this process's
                                                lifecycle (ADR-0050). Forwarded into the `run_service` this listener composes per
                                                StartRun dispatch, so the lease is taken at the durable boundary rather than here.
                                                Empty admits every start, which is correct for a listener with no host lifecycle
                                                to drain; set both of this pair or neither (decision 1096), which `create`
                                                enforces. @see centurion::runtime::runtime_configuration::admission_probe_ */
    service::quiescence_probe quiescence_{}; /**< Drain-aware probe for durable writes (ADR-0051), taken on every mutating arm
                                                this transport serves -- `StartRun`, `BeginArtifactUpload`, `UploadArtifact`,
                                                `CommitArtifactUpload`, `AbortArtifactUpload`. Empty permits every write.
                                                @see centurion::service::quiescence_probe for the per-transport rule. */
  };

  /**
   * @brief Report whether the snapshot's remote policy admits a TLS/TCP bind.
   * @param snapshot Frozen service-plane snapshot.
   * @return `true` only when the remote policy is enabled and complete (bind, all
   *         three references, and a non-empty fingerprint map). Default is `false`.
   */
  [[nodiscard]] static auto remote_admission_enabled(const ::centurion::config::service_plane_snapshot& snapshot) noexcept
      -> bool;

  /**
   * @brief Validate the complete remote policy and start the async TLS `RunService` server.
   * @param configuration Snapshot, database path, executors, and bounded limits.
   * @return A running listener bound to the configured TCP endpoint, the disabled
   *         result when remote admission is off (no bind performed), or a
   *         human-readable startup failure.
   */
  [[nodiscard]] static auto create(config configuration) -> std::expected<std::unique_ptr<tls_listener>, std::string>;

  /** @brief Shut the listener down (idempotent) and join every gRPC-owned thread. */
  ~tls_listener();

  /** @brief Listeners cannot be copied. */
  tls_listener(const tls_listener&) = delete;

  /** @brief Listeners cannot be copy-assigned. */
  auto operator=(const tls_listener&) -> tls_listener& = delete;

  /** @brief Listeners cannot be moved while completion records and coroutines hold `this`. */
  tls_listener(tls_listener&&) = delete;

  /** @brief Listeners cannot be move-assigned while completion records and coroutines hold `this`. */
  auto operator=(tls_listener&&) -> tls_listener& = delete;

  /**
   * @brief Return the configured TCP bind endpoint (`host:port` / `[ipv6]:port`).
   * @return The endpoint clients reach via a TLS gRPC target.
   */
  [[nodiscard]] auto bind_endpoint() const -> const std::string&;

  /**
   * @brief Return the actual port bound by gRPC (useful when the config binds port 0).
   * @return The listening TCP port.
   */
  [[nodiscard]] auto bound_port() const noexcept -> std::uint16_t;

  /**
   * @brief Perform the ADR-0032 shutdown ordering.
   *
   * Idempotent. No gRPC-owned thread, completion record, or RPC coroutine
   * outlives this call, so the caller may then destroy the executors safely.
   */
  auto shutdown() noexcept -> void;

private:
  struct impl;
  std::unique_ptr<impl> _impl;

  explicit tls_listener(std::unique_ptr<impl> implementation) noexcept;
};

} // namespace centurion::daemon
