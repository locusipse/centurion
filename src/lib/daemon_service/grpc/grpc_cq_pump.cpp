/**
 * @file
 * @brief Implements owned pumping of a gRPC completion queue.
 *
 * A dedicated lifecycle drains completion tags into the module-based completion adapter and coordinates shutdown so no
 * callback or coroutine resumes after its listener is destroyed.
 * @see grpc_cq_pump.hpp
 * @see centurion.daemon.grpc_runtime
 */
#include "grpc_cq_pump.hpp"

#include <atomic>
#include <grpcpp/completion_queue.h>
#include <thread>
#include <utility>

namespace centurion::daemon {

struct grpc_cq_pump::impl {
  deliver_fn              deliver_;            /**< Forwarded every delivered `(tag, ok)` pair. */
  ::grpc::CompletionQueue queue_;              /**< The queue gRPC operations are started against. */
  std::atomic_bool        shutdown_started_{}; /**< Guards the single `Shutdown` call. */
  std::jthread            drain_;              /**< Dedicated `Next` loop; owns no application state. */
};

auto grpc_cq_pump::create(deliver_fn deliver) -> std::expected<std::unique_ptr<grpc_cq_pump>, std::string> {
  if (!deliver) {
    return std::unexpected(std::string("grpc_cq_pump requires a delivery callback"));
  }
  auto implementation      = std::make_unique<impl>();
  implementation->deliver_ = std::move(deliver);
  auto* raw                = implementation.get();
  implementation->drain_   = std::jthread([raw] {
    void* tag          = nullptr;
    bool  delivered_ok = false;
    while (raw->queue_.Next(&tag, &delivered_ok)) {
      raw->deliver_(tag, delivered_ok);
    }
  });
  return std::unique_ptr<grpc_cq_pump>(new grpc_cq_pump(std::move(implementation)));
}

grpc_cq_pump::grpc_cq_pump(std::unique_ptr<impl> implementation) noexcept : _impl(std::move(implementation)) {
}

grpc_cq_pump::~grpc_cq_pump() {
  shutdown_and_join();
}

auto grpc_cq_pump::native_queue_handle() noexcept -> void* {
  return std::addressof(_impl->queue_);
}

auto grpc_cq_pump::shutdown_and_join() noexcept -> void {
  if (!_impl->shutdown_started_.exchange(true, std::memory_order_acq_rel)) {
    _impl->queue_.Shutdown();
  }
  if (_impl->drain_.joinable()) {
    _impl->drain_.join();
  }
}

} // namespace centurion::daemon
