/**
 * @file
 * @brief Declares the private gRPC completion-queue pump lifecycle.
 *
 * Listener implementations use this exceptional header to bridge generated gRPC queue events into
 * `centurion.daemon.grpc_runtime` while retaining explicit startup and shutdown ownership.
 * @see centurion.daemon.grpc_runtime
 */
#pragma once

#include <expected>
#include <functional>
#include <memory>
#include <string>

// This header is deliberately free of gRPC types so it can be included from
// module units and headers alike: gRPC headers cannot compile inside a C++
// module unit on the pinned toolchain (see service/CMakeLists.txt). The
// implementation (grpc_cq_pump.cpp) is a plain translation unit that owns the
// `grpc::CompletionQueue` and its drain thread — the same header-boundary
// pattern `tcp_listener` uses for libuv and Protobuf.

namespace centurion::daemon {

/**
 * @brief Owner of one gRPC completion queue and its single drain thread.
 *
 * The drain thread is the boundary the ADR-0032 poller-ownership rule draws:
 * it owns no Centurion application state and never blocks on database work —
 * it only forwards each delivered `(tag, ok)` pair to the configured delivery
 * callback (normally `completion_adapter::deliver`, which defers all real work
 * onto the daemon's libuv I/O executor). `shutdown_and_join` shuts the queue
 * down, drains every remaining event through the callback, and joins the
 * thread; wire it as the adapter's poller-join hook so the ADR-0032 ordering
 * — fence first, then join queue-owned threads before the libuv loop and
 * application repositories are destroyed — holds by construction.
 */
class grpc_cq_pump {
public:
  /** @brief Delivery callback receiving each completion tag and gRPC's `ok` flag. */
  using deliver_fn = std::function<void(void* tag, bool delivered_ok)>;

  /**
   * @brief Create a completion queue and start its drain thread.
   * @param deliver Non-null callback invoked on the drain thread for every delivered event.
   * @return A running pump, or a human-readable configuration failure.
   */
  [[nodiscard]] static auto create(deliver_fn deliver) -> std::expected<std::unique_ptr<grpc_cq_pump>, std::string>;

  /** @brief Shut down and join the drain thread when that has not happened yet. */
  ~grpc_cq_pump();

  /** @brief Pumps cannot be copied. */
  grpc_cq_pump(const grpc_cq_pump&) = delete;

  /** @brief Pumps cannot be copy-assigned. */
  auto operator=(const grpc_cq_pump&) -> grpc_cq_pump& = delete;

  /** @brief Pumps cannot move while the drain thread holds their implementation. */
  grpc_cq_pump(grpc_cq_pump&&) = delete;

  /** @brief Pumps cannot be move-assigned while the drain thread holds their implementation. */
  auto operator=(grpc_cq_pump&&) -> grpc_cq_pump& = delete;

  /**
   * @brief Return the completion queue for starting gRPC asynchronous operations.
   * @return Opaque `grpc::CompletionQueue*` valid for this pump's lifetime.
   * @note Exists so gRPC types stay out of this header; only plain translation
   *       units that already include gRPC headers may cast and use it.
   */
  [[nodiscard]] auto native_queue_handle() noexcept -> void*;

  /**
   * @brief Shut the queue down, drain every remaining event, and join the drain thread.
   *
   * Idempotent. Remaining events (including cancelled alarms and operations)
   * are still forwarded to the delivery callback before the thread exits, so
   * a fenced adapter can classify them as late completions.
   */
  auto shutdown_and_join() noexcept -> void;

private:
  struct impl;
  std::unique_ptr<impl> _impl;

  explicit grpc_cq_pump(std::unique_ptr<impl> implementation) noexcept;
};

} // namespace centurion::daemon
