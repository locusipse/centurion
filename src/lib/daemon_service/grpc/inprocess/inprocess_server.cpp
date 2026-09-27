/**
 * @file
 * @brief Implements the in-process gRPC server used for canonical parity paths.
 *
 * The server registers the supported service slice against an in-process channel and routes calls through the same
 * application services, dispatch semantics, and completion runtime as external listeners.
 * @see inprocess_server.hpp
 * @see centurion.daemon.grpc_runtime
 */
#include "inprocess_server.hpp"

#include "embedded_reference.hpp"
#include "local_reference.hpp"
#include "rpc_dispatch.hpp"
#include "run.grpc.pb.h"
#include "run_service.hpp"

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <functional>
#include <grpcpp/grpcpp.h>
#include <grpcpp/server_builder.h>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

import centurion.async;
import centurion.daemon.grpc_runtime;

// Plain (non-module) translation unit. It owns the gRPC and Protobuf include
// boundary (which cannot compile inside a C++ module unit on the pinned
// toolchain — see ../../CMakeLists.txt), bridges gRPC completion-queue events
// into the task-5290 `completion_adapter`, and routes every RPC through the
// shared `centurion::service::dispatch_*` boundary onto the one owning
// `run_service`. It never owns a workflow transition or persistence projection.

namespace centurion::daemon {

namespace casync = centurion::async;
namespace cs     = centurion::service;

// ---------------------------------------------------------------------------
// gRPC-facing normalization helpers (transport mapping only; no application
// state). The canonical `ErrorDetail` is carried verbatim in the gRPC status'
// error-details field so any transport reproduces the identical normalized
// error, independent of the coarser gRPC status code.
// ---------------------------------------------------------------------------
namespace {

auto to_status_code(cs::error_code code) noexcept -> ::grpc::StatusCode {
  switch (code) {
  case cs::error_code::unauthenticated:
    return ::grpc::StatusCode::UNAUTHENTICATED;
  case cs::error_code::permission_denied:
    return ::grpc::StatusCode::PERMISSION_DENIED;
  case cs::error_code::invalid_argument:
    return ::grpc::StatusCode::INVALID_ARGUMENT;
  case cs::error_code::not_found:
    return ::grpc::StatusCode::NOT_FOUND;
  case cs::error_code::already_exists:
    return ::grpc::StatusCode::ALREADY_EXISTS;
  case cs::error_code::conflict:
  case cs::error_code::aborted:
    return ::grpc::StatusCode::ABORTED;
  case cs::error_code::failed_precondition:
    return ::grpc::StatusCode::FAILED_PRECONDITION;
  case cs::error_code::resource_exhausted:
    return ::grpc::StatusCode::RESOURCE_EXHAUSTED;
  case cs::error_code::unavailable:
    return ::grpc::StatusCode::UNAVAILABLE;
  case cs::error_code::deadline_exceeded:
    return ::grpc::StatusCode::DEADLINE_EXCEEDED;
  case cs::error_code::cancelled:
    return ::grpc::StatusCode::CANCELLED;
  case cs::error_code::internal:
    return ::grpc::StatusCode::INTERNAL;
  }
  return ::grpc::StatusCode::INTERNAL;
}

/** @brief The blocking dispatch result, normalized for a gRPC terminal status. */
struct gate_outcome {
  bool               ok_{};                         /**< True when the response message was populated. */
  ::grpc::StatusCode code_{::grpc::StatusCode::OK}; /**< Mapped gRPC status code on failure. */
  std::string        message_;                      /**< Canonical diagnostic on failure. */
  std::string        error_details_;                /**< Serialized canonical `ErrorDetail` on failure. */
};

auto failure_outcome(const cs::error& failure) -> gate_outcome {
  return gate_outcome{
      .ok_            = false,
      .code_          = to_status_code(failure.code()),
      .message_       = std::string(failure.message()),
      .error_details_ = failure.detail().SerializeAsString(),
  };
}

auto to_grpc_status(const gate_outcome& outcome) -> ::grpc::Status {
  if (outcome.ok_) {
    return ::grpc::Status::OK;
  }
  return ::grpc::Status(outcome.code_, outcome.message_, outcome.error_details_);
}

auto success_outcome() -> gate_outcome {
  gate_outcome outcome;
  outcome.ok_ = true;
  return outcome;
}

/**
 * @brief The retryable refusal returned once the owning host stopped accepting durable writes (ADR-0051).
 *
 * `unavailable` and nothing else: the caller retries the identical request against the next host and
 * resolves it from the same durable state. The refusal is taken before the shared dispatch boundary,
 * so it commits nothing at all -- not even the redacted audit record that boundary writes -- which is
 * what keeps it clear of ADR-0048's ban on a durable refusal ahead of a replay.
 */
auto draining_outcome() -> gate_outcome {
  return failure_outcome(cs::error(cs::error_code::unavailable, "host is draining and is not accepting new durable writes"));
}

/**
 * @brief Await a synchronous job on a daemon executor, resuming on the I/O executor.
 *
 * The coroutine is suspended while the job runs, so the referenced request and
 * response frame locals are accessed by exactly one thread at a time. The
 * continuation is always posted back through the coroutine's own executor (the
 * libuv I/O loop), never resumed inline on the worker that ran the job.
 *
 * The target is `async::executor` (base) rather than the blocking pool
 * specifically: non-mutating RPCs run on the bounded blocking pool, while a
 * mutating RPC's durable commit runs on the daemon's serialized writer queue
 * (ADR-0032 "SQLite mutations use the serialized writer queue"). A mutation
 * supplies `on_saturation_`, so a saturated/stopped writer queue yields a
 * classified outcome instead of running the durable commit off-queue — a
 * mutation is never executed outside the one serialized writer.
 */
template <typename Fn>
class blocking_invoke {
  casync::executor*                        _executor;
  Fn                                       _fn;
  std::optional<std::invoke_result_t<Fn&>> _on_saturation;
  std::optional<std::invoke_result_t<Fn&>> _result;

public:
  blocking_invoke(casync::executor* executor, Fn fn, std::optional<std::invoke_result_t<Fn&>> on_saturation = std::nullopt)
      : _executor(executor), _fn(std::move(fn)), _on_saturation(std::move(on_saturation)) {
  }

  [[nodiscard]] auto await_ready() const noexcept -> bool {
    return false;
  }

  template <typename Promise>
  auto await_suspend(std::coroutine_handle<Promise> continuation) -> void {
    auto* io  = std::addressof(continuation.promise().current_executor());
    auto  job = [this, continuation, io]() mutable {
      _result.emplace(_fn());
      io->post([continuation] { continuation.resume(); });
    };
    if (_executor->try_post(job) == casync::schedule_status::accepted) {
      return;
    }
    if (_on_saturation.has_value()) {
      // Serialized-writer discipline (ADR-0032): a mutation is never run off the
      // writer queue. On a saturated/stopped queue, surface the classified
      // outcome instead of executing the durable commit inline on the I/O thread.
      _result = std::move(_on_saturation);
      io->post([continuation] { continuation.resume(); });
      return;
    }
    // Non-mutating degradation path: the bounded blocking pool is saturated or
    // stopped, so run inline on the I/O thread. A documented overload
    // degradation, never the steady path — the daemon budgets the pool for its
    // admitted concurrency, and a read runs safely on its own SQLite handle.
    job();
  }

  auto await_resume() -> std::invoke_result_t<Fn&> {
    return std::move(*_result);
  }
};

/** @brief The classified outcome returned when the serialized writer queue cannot admit a mutation. */
auto writer_saturated_outcome() -> gate_outcome {
  return failure_outcome(cs::error(cs::error_code::resource_exhausted, "serialized writer queue is saturated"));
}

#include "../bounded_stream_bridge.inc"

} // namespace

// ---------------------------------------------------------------------------
// Server implementation.
//
// The in-process gRPC handlers invoke the embedded reference adapter
// (embedded_start_run / embedded_get_run / embedded_watch_run, declared in
// embedded_reference.hpp and owned by centurion::daemon_service) on the server
// side, so the embedded and in-process transports route through one shared
// boundary and cannot diverge.
// ---------------------------------------------------------------------------
struct inprocess_server::impl {
  config                                                     cfg_;
  std::unique_ptr<::centurion::v1::RunService::AsyncService> service_;
  std::unique_ptr<::grpc::ServerCompletionQueue>             server_cq_;
  std::unique_ptr<::grpc::Server>                            server_;
  std::shared_ptr<::grpc::Channel>                           channel_;
  std::unique_ptr<completion_adapter>                        adapter_;
  std::jthread                                               drain_;
  std::atomic_bool                                           shutdown_started_{};

  /**
   * @brief Take the ADR-0051 quiescence lease for one durable write, or report that the host drains.
   *
   * Engaged-but-null is the unprobed composition, which permits everything; `std::nullopt` is the
   * refusal. The returned lease is held in the caller's coroutine frame across the dispatch, so the
   * owning host's bounded drain cannot return while the durable write it encloses is still running.
   * A lease is a wait rather than a decision, so enclosing the writer-queue wait as well is
   * conservative in the safe direction -- the drain waits slightly longer than it must, never less.
   */
  [[nodiscard]] auto enter_write() const -> std::optional<cs::quiescence_lease> {
    if (!cfg_.quiescence_) {
      return cs::quiescence_lease{};
    }
    auto lease = cfg_.quiescence_();
    if (!lease) {
      return std::nullopt;
    }
    return lease;
  }

  template <typename Response>
  auto observe_stream_completion(completion_operation completed, std::shared_ptr<bounded_stream_bridge<Response>> bridge)
      -> casync::task<void> {
    static_cast<void>(co_await completed.wait(std::stop_token{}));
    bridge->cancel();
    bridge->complete_call();
  }

  template <typename Response, typename Producer>
  auto relay_stream(::grpc::ServerAsyncWriter<Response>& writer, Producer producer,
                    std::shared_ptr<bounded_stream_bridge<Response>> bridge) -> casync::task<gate_outcome> {
    auto admitted = cfg_.blocking_executor_->try_post(
        [bridge, producer = std::move(producer)]() mutable { bridge->complete_producer(producer(*bridge)); });
    if (admitted != casync::schedule_status::accepted)
      co_return failure_outcome(cs::error(cs::error_code::resource_exhausted, "blocking stream admission is saturated"));
    for (;;) {
      auto next = co_await bridge->next();
      if (!next) {
        co_await bridge->producer_completion();
        co_return next.error();
      }
      if (!*next) {
        co_await bridge->producer_completion();
        break;
      }
      auto write = adapter_->begin_operation();
      if (!write) {
        bridge->cancel();
        co_await bridge->producer_completion();
        co_return failure_outcome(cs::error(cs::error_code::cancelled, "gRPC stream admission closed"));
      }
      writer.Write(**next, write->tag());
      if (co_await write->wait(std::stop_token{}) != completion_outcome::succeeded) {
        bridge->cancel();
        co_await bridge->producer_completion();
        co_return failure_outcome(cs::error(cs::error_code::cancelled, "gRPC stream consumer cancelled"));
      }
    }
    co_return success_outcome();
  }

  /** @brief Accept one StartRun call, re-arm the acceptor, dispatch, and answer. */
  auto serve_start_run() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return; // admission closed: shutdown began
    }
    ::grpc::ServerContext                                     context;
    cs::start_run_request                                     request;
    ::grpc::ServerAsyncResponseWriter<cs::start_run_response> responder(&context);
    service_->RequestStartRun(&context, &request, &responder, server_cq_.get(), server_cq_.get(), accept->tag());
    // Cancellation is disabled on every gRPC wait: the pending tag stays valid
    // for gRPC until it is delivered, so the ServerContext/responder frame is
    // never torn down under an outstanding operation. `server_->Shutdown()`
    // delivers pending tags with ok=false, which is how a wait unblocks at
    // shutdown instead of via structured cancellation.
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return; // server shutting down
    }
    adapter_->spawn_rpc(serve_start_run()); // preserve concurrency for the next call
    cs::start_run_response response;
    // StartRun is a mutation: its durable commit runs on the daemon's serialized
    // writer queue (ADR-0032), never on the multi-threaded blocking pool.
    //
    // Both lease classes, in their two different positions. The admission lease is the
    // *decision* and is taken inside `run_service`, at the durable boundary under the
    // transaction that moves lifecycle state; `cfg_.admission_` is forwarded there rather
    // than called here. The quiescence lease below is only a *wait*, and this adapter takes
    // one on every mutating arm -- of which this is the only one, which is exactly why it is
    // taken here rather than left to the admission lease: a transport whose sole durable
    // mutation is a new submission would otherwise carry a quiescence probe that nothing
    // ever calls, and a probe nothing calls is indistinguishable from one that was
    // forgotten. See the rule recorded on `cs::quiescence_probe`.
    auto         quiescence = enter_write();
    gate_outcome outcome;
    if (!quiescence) {
      outcome = draining_outcome();
    } else {
      outcome = co_await blocking_invoke(
          cfg_.writer_executor_,
          [this, &request, &response] {
            auto result = embedded_start_run(cfg_.database_path_, request, cs::audit_transport::grpc_in_process,
                                             cfg_.policy_snapshot_, cfg_.budget_snapshot_, cfg_.admission_);
            if (!result) {
              return failure_outcome(result.error());
            }
            response = std::move(*result);
            return success_outcome();
          },
          writer_saturated_outcome());
    }
    auto finish = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Accept one GetRun call, re-arm the acceptor, dispatch, and answer. */
  auto serve_get_run() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                                   context;
    cs::get_run_request                                     request;
    ::grpc::ServerAsyncResponseWriter<cs::get_run_response> responder(&context);
    service_->RequestGetRun(&context, &request, &responder, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_get_run());
    cs::get_run_response response;
    const gate_outcome   outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response] {
      auto result = embedded_get_run(cfg_.database_path_, request, cs::audit_transport::grpc_in_process);
      if (!result) {
        return failure_outcome(result.error());
      }
      response = std::move(*result);
      return success_outcome();
    });
    auto                 finish  = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  // Run inspection (decision 1157): the same shape as GetRun.
  auto serve_list_run_executions() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                                               context;
    cs::list_run_executions_request                                     request;
    ::grpc::ServerAsyncResponseWriter<cs::list_run_executions_response> responder(&context);
    service_->RequestListRunExecutions(&context, &request, &responder, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_list_run_executions());
    cs::list_run_executions_response response;
    const gate_outcome               outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response] {
      auto result = embedded_list_run_executions(cfg_.database_path_, request, cs::audit_transport::grpc_in_process);
      if (!result) {
        return failure_outcome(result.error());
      }
      response = std::move(*result);
      return success_outcome();
    });
    auto                             finish  = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Accept one WatchRun call and relay replay-only or bounded live delivery in order. */
  auto serve_watch_run() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext context;
    auto                  completed = adapter_->begin_operation();
    if (completed)
      context.AsyncNotifyWhenDone(completed->tag());
    cs::watch_run_request                             request;
    ::grpc::ServerAsyncWriter<cs::watch_run_response> writer(&context);
    service_->RequestWatchRun(&context, &request, &writer, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_watch_run());
    std::vector<cs::watch_run_response> events;
    gate_outcome                        outcome;
    if (!completed) {
      outcome = failure_outcome(cs::error(cs::error_code::resource_exhausted, "gRPC completion admission is saturated"));
    } else if (request.replay_only()) {
      outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &events] {
        auto result = embedded_watch_run(
            cfg_.database_path_, request, cs::audit_transport::grpc_in_process,
            [&request](const std::vector<cs::watch_run_response>& responses) -> std::expected<void, cs::error> {
              auto cursor = request.after_sequence();
              for (const auto& response : responses) {
                if (auto valid = cs::validate_rpc_response(cs::rpc_operation::watch_run, response); !valid)
                  return std::unexpected(cs::watch_run_item_too_large_error(cursor));
                cursor = response.event().sequence();
              }
              return {};
            });
        if (!result)
          return failure_outcome(result.error());
        events = std::move(*result);
        return success_outcome();
      });
    } else {
      auto bridge = std::make_shared<bounded_stream_bridge<cs::watch_run_response>>(128U, 8U * 1024U * 1024U);
      if (!adapter_->spawn_rpc(observe_stream_completion(std::move(*completed), bridge))) {
        bridge->cancel();
        bridge->complete_call();
      }
      outcome = co_await relay_stream(
          writer,
          [this, request](bounded_stream_bridge<cs::watch_run_response>& bridge) {
            const std::vector<std::string> scopes{"centurion.local.v1"};
            auto                           cursor = request.after_sequence();
            auto                           result = local_follow_run(
                cfg_.database_path_, request, cs::run_service::embedded_principal, scopes,
                [&bridge, &cursor](const cs::watch_run_response& response) {
                  if (auto valid = cs::validate_rpc_response(cs::rpc_operation::watch_run, response); !valid) {
                    bridge.close(failure_outcome(cs::watch_run_item_too_large_error(cursor)));
                    return false;
                  }
                  if (response.has_keepalive()) {
                    if (response.has_event() || response.keepalive().last_sequence() != cursor)
                      return false;
                  } else {
                    cursor = response.event().sequence();
                  }
                  return bridge.push(response);
                },
                bridge.stop_token(), cs::audit_transport::grpc_in_process);
            return result ? success_outcome() : failure_outcome(result.error());
          },
          bridge);
    }
    if (outcome.ok_ && request.replay_only()) {
      for (const auto& event : events) {
        auto write = adapter_->begin_operation();
        if (!write) {
          co_return;
        }
        writer.Write(event, write->tag());
        if (co_await write->wait(std::stop_token{}) != completion_outcome::succeeded) {
          co_return; // client is gone or shutdown began; do not attempt Finish
        }
      }
    }
    auto finish = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    writer.Finish(to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Perform the ADR-0032 shutdown ordering; idempotent. */
  auto do_shutdown() noexcept -> void {
    if (shutdown_started_.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    // 1. Stop admission and cancel in-flight calls at the gRPC boundary. Pending
    //    accept/write/finish tags are delivered (ok=false) via the drain thread,
    //    so every awaiting RPC coroutine resumes and unwinds without tearing
    //    down a ServerContext under an outstanding gRPC operation.
    server_->Shutdown(std::chrono::system_clock::now() + std::chrono::milliseconds(cfg_.drain_deadline_));
    // 2. Reuse the 5290 ordering: stop adapter admission, request cancellation,
    //    drain active RPC coroutines within the deadline, fence late producers,
    //    join the structured scope, then run the poller-join hook
    //    (server_cq_->Shutdown() + join the drain thread).
    adapter_->shutdown(cfg_.drain_deadline_);
  }
};

inprocess_server::inprocess_server(std::unique_ptr<impl> implementation) noexcept : _impl(std::move(implementation)) {
}

auto inprocess_server::create(config configuration) -> std::expected<std::unique_ptr<inprocess_server>, std::string> {
  // Both probes or neither (decision 1096). An empty probe pair is the legitimate "no host
  // lifecycle" composition every embedded, test and CLI caller relies on, so emptiness cannot also
  // be allowed to mean "half-wired": the two are indistinguishable at runtime, and the difference
  // between them is a drain that waits and one that does not.
  // @see centurion::runtime::runtime_configuration::admission_probe_ for the joint contract.
  if (static_cast<bool>(configuration.admission_) != static_cast<bool>(configuration.quiescence_)) {
    return std::unexpected(std::string("in-process gRPC server requires both host lifecycle probes or neither"));
  }
  if (configuration.io_executor_ == nullptr) {
    return std::unexpected(std::string("in-process gRPC server requires the daemon's I/O executor"));
  }
  if (configuration.blocking_executor_ == nullptr) {
    return std::unexpected(std::string("in-process gRPC server requires the daemon's blocking executor"));
  }
  if (configuration.writer_executor_ == nullptr) {
    return std::unexpected(std::string("in-process gRPC server requires the daemon's serialized writer executor"));
  }
  if (configuration.max_inflight_ == 0) {
    return std::unexpected(std::string("in-process gRPC server requires a non-zero in-flight record capacity"));
  }

  auto self  = std::make_unique<impl>();
  self->cfg_ = std::move(configuration);

  auto adapter = completion_adapter::create({.io_executor_ = self->cfg_.io_executor_, .max_inflight_ = self->cfg_.max_inflight_});
  if (!adapter) {
    return std::unexpected(adapter.error());
  }
  self->adapter_ = std::move(*adapter);
  self->service_ = std::make_unique<::centurion::v1::RunService::AsyncService>();

  ::grpc::ServerBuilder builder;
  builder.RegisterService(self->service_.get());
  self->server_cq_ = builder.AddCompletionQueue();
  self->server_    = builder.BuildAndStart();
  if (!self->server_) {
    return std::unexpected(std::string("in-process gRPC server failed to start"));
  }
  self->channel_ = self->server_->InProcessChannel(::grpc::ChannelArguments{});

  auto* raw = self.get();
  // The completion-queue drain thread owns no application state and never blocks
  // on database work: it only forwards each (tag, ok) into the bounded adapter.
  self->drain_ = std::jthread([raw] {
    void* tag          = nullptr;
    bool  delivered_ok = false;
    while (raw->server_cq_->Next(&tag, &delivered_ok)) {
      raw->adapter_->deliver(tag, delivered_ok);
    }
  });
  self->adapter_->attach_poller_join([raw] {
    raw->server_cq_->Shutdown();
    if (raw->drain_.joinable()) {
      raw->drain_.join();
    }
  });

  // Arm one acceptor per served RunService method on the I/O executor.
  raw->adapter_->spawn_rpc(raw->serve_start_run());
  raw->adapter_->spawn_rpc(raw->serve_get_run());
  raw->adapter_->spawn_rpc(raw->serve_list_run_executions());
  raw->adapter_->spawn_rpc(raw->serve_watch_run());

  return std::unique_ptr<inprocess_server>(new inprocess_server(std::move(self)));
}

inprocess_server::~inprocess_server() {
  _impl->do_shutdown();
}

auto inprocess_server::in_process_channel() -> std::shared_ptr<grpc::Channel> {
  return _impl->channel_;
}

auto inprocess_server::shutdown() noexcept -> void {
  _impl->do_shutdown();
}

} // namespace centurion::daemon
