/**
 * @file
 * @brief Implements the owner-local Unix-domain gRPC listener.
 *
 * The listener safely creates and removes the configured socket, registers the supported service slice, and funnels
 * calls through shared completion, audit, authorization, and dispatch machinery.
 * @see unix_listener.hpp
 * @see centurion.daemon.grpc_runtime
 */
#include "unix_listener.hpp"

#include "centurion/v1/console.grpc.pb.h"
#include "centurion/v1/run.grpc.pb.h"
#include "local_reference.hpp"
#include "rpc_dispatch.hpp"
#include "run_service.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <grpcpp/grpcpp.h>
#include <grpcpp/server_builder.h>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

import centurion.async;
import centurion.daemon.grpc_runtime;

// Plain (non-module) translation unit. It owns the gRPC and Protobuf include
// boundary (which cannot compile inside a C++ module unit on the pinned
// toolchain — see ../../CMakeLists.txt), bridges gRPC completion-queue events
// into the task-5290 `completion_adapter`, and routes every RPC through the
// shared `centurion::service::dispatch_*` boundary onto the one owning
// `run_service`, presenting the EXPLICIT local principal mapped from the frozen
// `unix_service_listener` policy. It never owns a workflow transition or
// persistence projection.
//
// The gRPC completion/shutdown handling is intentionally identical to the
// in-process adapter (task 5291) — the two transports share the ADR-0032
// completion-ownership discipline. What is unique here is the owner-only,
// stale-recovering Unix-socket bind (ADR-0032 "Transport parity, identity, and
// secure configuration" + decision 835).

namespace centurion::daemon {

namespace casync = centurion::async;
namespace cs     = centurion::service;

// ---------------------------------------------------------------------------
// gRPC-facing normalization helpers (transport mapping only; no application
// state). Identical to the in-process adapter: the canonical `ErrorDetail` is
// carried verbatim in the gRPC status' error-details field so any transport
// reproduces the identical normalized error, independent of the coarser gRPC
// status code.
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
  bool               ok_{};
  ::grpc::StatusCode code_{::grpc::StatusCode::OK};
  std::string        message_;
  std::string        error_details_;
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
 * @brief Await a synchronous job on a daemon executor, resuming on the I/O executor.
 *
 * Identical to the in-process adapter: the coroutine is suspended while the job
 * runs, the referenced request/response frame is touched by one thread at a
 * time, and the continuation always resumes through the coroutine's own executor
 * (the libuv I/O loop), never inline on the worker that ran the job.
 *
 * The target is `async::executor` (base): non-mutating RPCs run on the bounded
 * blocking pool, while a mutating RPC's durable commit runs on the daemon's
 * serialized writer queue (ADR-0032). A mutation supplies `on_saturation_`, so a
 * saturated/stopped writer queue yields a classified outcome instead of running
 * the durable commit off-queue.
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
      // writer queue. Surface the classified outcome instead of committing inline.
      _result = std::move(_on_saturation);
      io->post([continuation] { continuation.resume(); });
      return;
    }
    // Non-mutating degradation path: run inline so the coroutine still progresses.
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

/**
 * @brief The refusal a mutating call gets once the owning host has stopped accepting (ADR-0051).
 *
 * Transient and durably silent: nothing is written, so the identical operation is retried against
 * the next host and resolves from the same durable state. That is what lets this sit at the very
 * top of a handler without violating ADR-0048's positional rule -- the rule forbids a *durable*
 * refusal ahead of a replay, and this commits nothing to refuse with.
 */
auto draining_outcome() -> gate_outcome {
  return failure_outcome(cs::error(cs::error_code::unavailable, "host is draining and is not accepting new durable writes"));
}

// ---------------------------------------------------------------------------
// Owner-only + stale-socket bind-time recovery (ADR-0032 "Transport parity,
// identity, and secure configuration" + decision 835). These operate purely on
// the filesystem and a probe connection; they run before any server is built so
// an unsafe or contended path fails before readiness.
// ---------------------------------------------------------------------------

/** @brief Require the socket's parent directory to be an owner-owned mode-0700 directory. */
auto validate_owner_only_parent(const std::filesystem::path& directory) -> std::expected<void, std::string> {
  struct stat metadata{};
  if (::lstat(directory.c_str(), &metadata) != 0) {
    return std::unexpected(std::format("unix listener: socket parent {} cannot be inspected", directory.string()));
  }
  if (!S_ISDIR(metadata.st_mode) || metadata.st_uid != ::geteuid() || (metadata.st_mode & 0777) != 0700) {
    return std::unexpected(
        std::format("unix listener: socket parent {} must be an owner-owned directory with mode 0700", directory.string()));
  }
  return {};
}

/**
 * @brief Probe whether a live listener answers on an existing socket path.
 * @return `true` when a peer accepts the connection, `false` when the socket is
 *         stale (nobody is listening), or a failure string for an unclassifiable
 *         probe error.
 */
auto socket_has_live_listener(const std::filesystem::path& socket) -> std::expected<bool, std::string> {
  const auto&   native = socket.native();
  ::sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (native.size() >= sizeof(address.sun_path)) {
    return std::unexpected(std::format("unix listener: socket path {} exceeds the platform limit", socket.string()));
  }
  std::memcpy(address.sun_path, native.c_str(), native.size());

  const int probe = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (probe < 0) {
    return std::unexpected(std::format("unix listener: cannot create probe socket: {}", std::strerror(errno)));
  }
  const int result      = ::connect(probe, reinterpret_cast<::sockaddr*>(&address), sizeof(address));
  const int probe_errno = errno;
  ::close(probe);

  if (result == 0) {
    return true; // another instance is answering
  }
  if (probe_errno == ECONNREFUSED || probe_errno == ENOENT) {
    return false; // stale: bound file with no live listener, or vanished mid-probe
  }
  return std::unexpected(std::format("unix listener: cannot probe socket {}: {}", socket.string(), std::strerror(probe_errno)));
}

/**
 * @brief Validate the parent directory and clear any stale socket before binding.
 *
 * connect() → refused/ENOENT ⇒ stale ⇒ unlink; connect() → answered ⇒ another
 * instance ⇒ fail; lstat ENOENT ⇒ bind fresh. A foreign-owned or non-socket path
 * is refused, never replaced.
 */
auto prepare_socket_path(const std::filesystem::path& socket) -> std::expected<void, std::string> {
  if (!socket.is_absolute() || socket.filename().empty()) {
    return std::unexpected(std::format("unix listener: socket {} must be an absolute path with a filename", socket.string()));
  }
  if (auto parent = validate_owner_only_parent(socket.parent_path()); !parent) {
    return parent;
  }

  struct stat metadata{};
  if (::lstat(socket.c_str(), &metadata) != 0) {
    if (errno == ENOENT) {
      return {}; // bind fresh
    }
    return std::unexpected(
        std::format("unix listener: socket {} cannot be inspected: {}", socket.string(), std::strerror(errno)));
  }
  if (!S_ISSOCK(metadata.st_mode)) {
    return std::unexpected(std::format("unix listener: refusing to replace non-socket file at {}", socket.string()));
  }
  if (metadata.st_uid != ::geteuid()) {
    return std::unexpected(std::format("unix listener: refusing to replace socket {} owned by another user", socket.string()));
  }

  auto live = socket_has_live_listener(socket);
  if (!live) {
    return std::unexpected(live.error());
  }
  if (*live) {
    return std::unexpected(std::format("unix listener: another daemon instance is already listening on {}", socket.string()));
  }
  if (::unlink(socket.c_str()) != 0 && errno != ENOENT) {
    return std::unexpected(
        std::format("unix listener: cannot unlink stale socket {}: {}", socket.string(), std::strerror(errno)));
  }
  return {};
}

/** @brief Restrict the freshly bound socket to owner-only access and verify the result. */
auto enforce_socket_owner_only(const std::filesystem::path& socket) -> std::expected<void, std::string> {
  if (::chmod(socket.c_str(), S_IRUSR | S_IWUSR) != 0) {
    return std::unexpected(
        std::format("unix listener: cannot restrict socket {} to owner-only: {}", socket.string(), std::strerror(errno)));
  }
  struct stat metadata{};
  if (::lstat(socket.c_str(), &metadata) != 0) {
    return std::unexpected(
        std::format("unix listener: bound socket {} cannot be inspected: {}", socket.string(), std::strerror(errno)));
  }
  if (!S_ISSOCK(metadata.st_mode) || metadata.st_uid != ::geteuid() || (metadata.st_mode & 0077) != 0) {
    return std::unexpected(std::format("unix listener: bound socket {} is not owner-only", socket.string()));
  }
  return {};
}

#include "../bounded_stream_bridge.inc"

} // namespace

auto unlink_socket_after_failed_bind(const std::filesystem::path& socket) noexcept -> bool {
  // This process failed to bind, so it owns no live socket at this path. Inspect
  // what is there: a live listener answering means a competing daemon won the
  // bind race (decision 835) and owns the socket now — leave it. Only a socket
  // with no live listener (this process's own leftover, or a stale file) is safe
  // to remove; a non-socket path, an absent path, or an unclassifiable probe is
  // never touched.
  struct stat metadata{};
  if (::lstat(socket.c_str(), &metadata) != 0) {
    return false; // absent or uninspectable: nothing to remove
  }
  if (!S_ISSOCK(metadata.st_mode)) {
    return false; // never remove a non-socket path this process did not create
  }
  const auto live = socket_has_live_listener(socket);
  if (!live || *live) {
    return false; // an unclassifiable probe, or a live foreign listener: leave it
  }
  return ::unlink(socket.c_str()) == 0;
}

// ---------------------------------------------------------------------------
// Listener implementation. The gRPC handlers invoke the local reference adapter
// (local_start_run / local_get_run / local_watch_run, declared in
// local_reference.hpp and owned by centurion::daemon_service) with the mapped
// principal, so this transport routes through the one shared dispatch boundary
// and cannot diverge from the embedded or in-process transports.
// ---------------------------------------------------------------------------
struct unix_listener::impl {
  config                                                         cfg_;
  std::unique_ptr<::centurion::v1::RunService::AsyncService>     service_;
  std::unique_ptr<::centurion::v1::ConsoleService::AsyncService> console_service_;
  std::unique_ptr<::grpc::ServerCompletionQueue>                 server_cq_;
  std::unique_ptr<::grpc::Server>                                server_;
  std::unique_ptr<completion_adapter>                            adapter_;
  std::jthread                                                   drain_;
  std::atomic_bool                                               shutdown_started_{};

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

  /** @brief Accept one StartRun call, re-arm the acceptor, dispatch under the mapped principal, and answer. */
  auto serve_start_run() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return; // admission closed: shutdown began
    }
    ::grpc::ServerContext                                     context;
    cs::start_run_request                                     request;
    ::grpc::ServerAsyncResponseWriter<cs::start_run_response> responder(&context);
    service_->RequestStartRun(&context, &request, &responder, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return; // server shutting down
    }
    adapter_->spawn_rpc(serve_start_run()); // preserve concurrency for the next call
    cs::start_run_response response;
    // StartRun is a mutation: its durable commit runs on the daemon's serialized
    // writer queue (ADR-0032), never on the multi-threaded blocking pool.
    const gate_outcome outcome = co_await blocking_invoke(
        cfg_.writer_executor_,
        [this, &request, &response] {
          auto result = local_start_run(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_, cs::audit_transport::unix,
                                        cfg_.policy_snapshot_, cfg_.budget_snapshot_, cfg_.admission_);
          if (!result) {
            return failure_outcome(result.error());
          }
          response = std::move(*result);
          return success_outcome();
        },
        writer_saturated_outcome());
    auto finish = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Accept one StartBundleRun call, re-arm the acceptor, dispatch under the mapped principal, and answer. */
  auto serve_start_bundle_run() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return; // admission closed: shutdown began
    }
    ::grpc::ServerContext                                            context;
    cs::start_bundle_run_request                                     request;
    ::grpc::ServerAsyncResponseWriter<cs::start_bundle_run_response> responder(&context);
    service_->RequestStartBundleRun(&context, &request, &responder, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return; // server shutting down
    }
    adapter_->spawn_rpc(serve_start_bundle_run()); // preserve concurrency for the next call
    cs::start_bundle_run_response response;
    // A bundle start is a mutation, so its durable admission commits on the
    // serialized writer queue exactly as StartRun does.
    const gate_outcome outcome = co_await blocking_invoke(
        cfg_.writer_executor_,
        [this, &request, &response] {
          auto result =
              local_start_bundle_run(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_, cs::audit_transport::unix,
                                     cfg_.policy_snapshot_, cfg_.budget_snapshot_, cfg_.admission_);
          if (!result) {
            return failure_outcome(result.error());
          }
          response = std::move(*result);
          return success_outcome();
        },
        writer_saturated_outcome());
    auto finish = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Accept one ListWorkflowBundles call, re-arm the acceptor, dispatch under the mapped principal, and answer. */
  auto serve_list_workflow_bundles() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                                                 context;
    cs::list_workflow_bundles_request                                     request;
    ::grpc::ServerAsyncResponseWriter<cs::list_workflow_bundles_response> responder(&context);
    service_->RequestListWorkflowBundles(&context, &request, &responder, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_list_workflow_bundles());
    cs::list_workflow_bundles_response response;
    const gate_outcome                 outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response] {
      auto result =
          local_list_workflow_bundles(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_, cs::audit_transport::unix);
      if (!result) {
        return failure_outcome(result.error());
      }
      response = std::move(*result);
      return success_outcome();
    });
    auto                               finish  = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Accept one GetRun call, re-arm the acceptor, dispatch under the mapped principal, and answer. */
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
      auto result = local_get_run(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_);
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
      auto result = local_list_run_executions(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_);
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

  /**
   * @brief Accept one CancelRun call, re-arm the acceptor, dispatch under the mapped principal, and answer.
   *
   * `CancelRun` keeps its existing selected-console-lineage semantics
   * unchanged (transport exposure only, exactly like the console surface
   * armed below): a bundle-admitted run with no console session is refused
   * the same way it is on every other transport.
   */
  auto serve_cancel_run() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return; // admission closed: shutdown began
    }
    ::grpc::ServerContext                                      context;
    cs::cancel_run_request                                     request;
    ::grpc::ServerAsyncResponseWriter<cs::cancel_run_response> responder(&context);
    service_->RequestCancelRun(&context, &request, &responder, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return; // server shutting down
    }
    adapter_->spawn_rpc(serve_cancel_run()); // preserve concurrency for the next call
    cs::cancel_run_response response;
    // CancelRun is a mutation: its durable commit runs on the daemon's
    // serialized writer queue (ADR-0032), never on the multi-threaded blocking
    // pool.
    // The quiescence lease is taken *before* the write is dispatched and lives in this coroutine
    // frame across the `co_await`, so the owning host's bounded drain does not return while this
    // call's durable commit is still running (ADR-0051). Refused only once the host has stopped
    // accepting, and the refusal writes nothing.
    cs::quiescence_lease quiescence;
    if (cfg_.quiescence_) {
      quiescence = cfg_.quiescence_();
    }
    // Lazily: the refusal allocates a message, and the admitted path -- every call on a host that is
    // still accepting -- must not pay for an error it will never send.
    gate_outcome outcome;
    if (cfg_.quiescence_ && !quiescence) {
      outcome = draining_outcome();
    } else {
      outcome = co_await blocking_invoke(
          cfg_.writer_executor_,
          [this, &request, &response] {
            auto result =
                local_cancel_run(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_, cs::audit_transport::unix);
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

  /** @brief Accept one ListConsoleSessions call, re-arm the acceptor, dispatch under the mapped principal, and answer (read, blocking pool). */
  auto serve_list_consoles() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                                                           context;
    ::centurion::v1::ListConsoleSessionsRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::ListConsoleSessionsResponse> responder(&context);
    console_service_->RequestListConsoleSessions(&context, &request, &responder, server_cq_.get(), server_cq_.get(),
                                                 accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_list_consoles());
    ::centurion::v1::ListConsoleSessionsResponse response;
    const gate_outcome outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response] {
      auto result = local_list_consoles(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_);
      if (!result) {
        return failure_outcome(result.error());
      }
      response = std::move(*result);
      return success_outcome();
    });
    auto               finish  = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Accept one GetConsoleCommandCatalog call, re-arm the acceptor, dispatch, and answer (read, blocking pool). */
  auto serve_command_catalog() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                                                                context;
    ::centurion::v1::GetConsoleCommandCatalogRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::GetConsoleCommandCatalogResponse> responder(&context);
    console_service_->RequestGetConsoleCommandCatalog(&context, &request, &responder, server_cq_.get(), server_cq_.get(),
                                                      accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_command_catalog());
    ::centurion::v1::GetConsoleCommandCatalogResponse response;
    const gate_outcome outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response] {
      auto result = local_command_catalog(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_);
      if (!result) {
        return failure_outcome(result.error());
      }
      response = std::move(*result);
      return success_outcome();
    });
    auto               finish  = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Accept one ListModels call, re-arm the acceptor, dispatch, and answer (read, blocking pool). */
  auto serve_list_models() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                                                  context;
    ::centurion::v1::ListModelsRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::ListModelsResponse> responder(&context);
    console_service_->RequestListModels(&context, &request, &responder, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_list_models());
    ::centurion::v1::ListModelsResponse response;
    const gate_outcome                  outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response] {
      auto result = local_list_models(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_);
      if (!result) {
        return failure_outcome(result.error());
      }
      response = std::move(*result);
      return success_outcome();
    });
    auto                                finish  = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Accept one ExplainModel call, re-arm the acceptor, dispatch, and answer (read, blocking pool). */
  auto serve_explain_model() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                                                    context;
    ::centurion::v1::ExplainModelRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::ExplainModelResponse> responder(&context);
    console_service_->RequestExplainModel(&context, &request, &responder, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_explain_model());
    ::centurion::v1::ExplainModelResponse response;
    const gate_outcome outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response] {
      auto result = local_explain_model(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_);
      if (!result) {
        return failure_outcome(result.error());
      }
      response = std::move(*result);
      return success_outcome();
    });
    auto               finish  = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Accept one GetConsoleModelSelection call, re-arm the acceptor, dispatch, and answer (read, blocking pool). */
  auto serve_get_console_model_selection() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                                                                context;
    ::centurion::v1::GetConsoleModelSelectionRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::GetConsoleModelSelectionResponse> responder(&context);
    console_service_->RequestGetConsoleModelSelection(&context, &request, &responder, server_cq_.get(), server_cq_.get(),
                                                      accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_get_console_model_selection());
    ::centurion::v1::GetConsoleModelSelectionResponse response;
    const gate_outcome outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response] {
      auto result = local_get_console_model_selection(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_);
      if (!result) {
        return failure_outcome(result.error());
      }
      response = std::move(*result);
      return success_outcome();
    });
    auto               finish  = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Accept one CreateConsoleSession call, re-arm the acceptor, dispatch, and answer (mutation, writer executor). */
  auto serve_create_console() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                                                            context;
    ::centurion::v1::CreateConsoleSessionRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::CreateConsoleSessionResponse> responder(&context);
    console_service_->RequestCreateConsoleSession(&context, &request, &responder, server_cq_.get(), server_cq_.get(),
                                                  accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_create_console());
    ::centurion::v1::CreateConsoleSessionResponse response;
    // CreateConsoleSession is a mutation: its durable commit runs on the daemon's
    // serialized writer queue (ADR-0032), never on the multi-threaded blocking pool.
    // The quiescence lease is taken *before* the write is dispatched and lives in this coroutine
    // frame across the `co_await`, so the owning host's bounded drain does not return while this
    // call's durable commit is still running (ADR-0051). Refused only once the host has stopped
    // accepting, and the refusal writes nothing.
    cs::quiescence_lease quiescence;
    if (cfg_.quiescence_) {
      quiescence = cfg_.quiescence_();
    }
    // Lazily: the refusal allocates a message, and the admitted path -- every call on a host that is
    // still accepting -- must not pay for an error it will never send.
    gate_outcome outcome;
    if (cfg_.quiescence_ && !quiescence) {
      outcome = draining_outcome();
    } else {
      outcome = co_await blocking_invoke(
          cfg_.writer_executor_,
          [this, &request, &response] {
            auto result = local_create_console(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_);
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

  /** @brief Accept one SubmitConsoleInput call, re-arm the acceptor, dispatch, and answer (mutation, writer executor). */
  auto serve_submit_console() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                                                          context;
    ::centurion::v1::SubmitConsoleInputRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::SubmitConsoleInputResponse> responder(&context);
    console_service_->RequestSubmitConsoleInput(&context, &request, &responder, server_cq_.get(), server_cq_.get(),
                                                accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_submit_console());
    ::centurion::v1::SubmitConsoleInputResponse response;
    // SubmitConsoleInput is a mutation: its durable commit runs on the daemon's
    // serialized writer queue (ADR-0032), never on the multi-threaded blocking pool.
    // Serializing here is what makes concurrent submissions against one console
    // produce gapless, strictly ordered entry sequences.
    // The quiescence lease is taken *before* the write is dispatched and lives in this coroutine
    // frame across the `co_await`, so the owning host's bounded drain does not return while this
    // call's durable commit is still running (ADR-0051). Refused only once the host has stopped
    // accepting, and the refusal writes nothing.
    cs::quiescence_lease quiescence;
    if (cfg_.quiescence_) {
      quiescence = cfg_.quiescence_();
    }
    // Lazily: the refusal allocates a message, and the admitted path -- every call on a host that is
    // still accepting -- must not pay for an error it will never send.
    gate_outcome outcome;
    if (cfg_.quiescence_ && !quiescence) {
      outcome = draining_outcome();
    } else {
      outcome = co_await blocking_invoke(
          cfg_.writer_executor_,
          [this, &request, &response] {
            auto result = local_submit_console(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_);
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

  /** @brief Accept one CloseConsoleSession call, re-arm the acceptor, dispatch, and answer (mutation, writer executor). */
  auto serve_close_console() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                                                           context;
    ::centurion::v1::CloseConsoleSessionRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::CloseConsoleSessionResponse> responder(&context);
    console_service_->RequestCloseConsoleSession(&context, &request, &responder, server_cq_.get(), server_cq_.get(),
                                                 accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_close_console());
    ::centurion::v1::CloseConsoleSessionResponse response;
    // CloseConsoleSession is a mutation: its durable commit runs on the daemon's
    // serialized writer queue (ADR-0032), never on the multi-threaded blocking pool.
    // The quiescence lease is taken *before* the write is dispatched and lives in this coroutine
    // frame across the `co_await`, so the owning host's bounded drain does not return while this
    // call's durable commit is still running (ADR-0051). Refused only once the host has stopped
    // accepting, and the refusal writes nothing.
    cs::quiescence_lease quiescence;
    if (cfg_.quiescence_) {
      quiescence = cfg_.quiescence_();
    }
    // Lazily: the refusal allocates a message, and the admitted path -- every call on a host that is
    // still accepting -- must not pay for an error it will never send.
    gate_outcome outcome;
    if (cfg_.quiescence_ && !quiescence) {
      outcome = draining_outcome();
    } else {
      outcome = co_await blocking_invoke(
          cfg_.writer_executor_,
          [this, &request, &response] {
            auto result = local_close_console(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_);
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

  /** @brief Accept one SelectConsoleModel call, re-arm the acceptor, dispatch, and answer (mutation, writer executor). */
  auto serve_select_console_model() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                                                          context;
    ::centurion::v1::SelectConsoleModelRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::SelectConsoleModelResponse> responder(&context);
    console_service_->RequestSelectConsoleModel(&context, &request, &responder, server_cq_.get(), server_cq_.get(),
                                                accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_select_console_model());
    ::centurion::v1::SelectConsoleModelResponse response;
    // SelectConsoleModel is a mutation: its durable commit runs on the daemon's
    // serialized writer queue (ADR-0032), never on the multi-threaded blocking pool.
    // The quiescence lease is taken *before* the write is dispatched and lives in this coroutine
    // frame across the `co_await`, so the owning host's bounded drain does not return while this
    // call's durable commit is still running (ADR-0051). Refused only once the host has stopped
    // accepting, and the refusal writes nothing.
    cs::quiescence_lease quiescence;
    if (cfg_.quiescence_) {
      quiescence = cfg_.quiescence_();
    }
    // Lazily: the refusal allocates a message, and the admitted path -- every call on a host that is
    // still accepting -- must not pay for an error it will never send.
    gate_outcome outcome;
    if (cfg_.quiescence_ && !quiescence) {
      outcome = draining_outcome();
    } else {
      outcome = co_await blocking_invoke(
          cfg_.writer_executor_,
          [this, &request, &response] {
            auto result = local_select_console_model(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_);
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

  /**
   * @brief Serve the bounded console-entry replay-then-follow stream under the mapped principal.
   *
   * Ported from the TLS listener's `serve_watch_console` (tech spec 565,
   * "The streaming acceptor is ported, not rewritten") so the two transports
   * cannot drift in stream semantics. The structure is re-sited verbatim — the
   * same shared `bounded_stream_bridge` (bounded item/byte delivery, the
   * producer never waits on a slow client), the same
   * `AsyncNotifyWhenDone` → `observe_stream_completion` →
   * `bridge->cancel()` cancellation-on-disconnect path, the same
   * `relay_stream` producer/consumer loop, and the same tail that keeps the
   * `ServerContext` alive until gRPC reports the call complete. Only the
   * identity step differs, and only because this transport has no per-call
   * identity to authenticate: the TLS listener derives the principal from the
   * verified client leaf, while here the frozen listener policy's mapped
   * principal and scopes are used, and the audit transport is `unix`.
   */
  auto serve_watch_console() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext context;
    auto                  completed = adapter_->begin_operation();
    if (completed)
      context.AsyncNotifyWhenDone(completed->tag());
    ::centurion::v1::WatchConsoleRequest                             request;
    ::grpc::ServerAsyncWriter<::centurion::v1::WatchConsoleResponse> writer(&context);
    console_service_->RequestWatchConsole(&context, &request, &writer, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_watch_console());
    gate_outcome                                                                  outcome;
    std::shared_ptr<bounded_stream_bridge<::centurion::v1::WatchConsoleResponse>> bridge;
    if (!completed) {
      outcome = failure_outcome(cs::error(cs::error_code::resource_exhausted, "gRPC completion admission is saturated"));
    } else {
      bridge = std::make_shared<bounded_stream_bridge<::centurion::v1::WatchConsoleResponse>>(cfg_.subscriber_items_,
                                                                                              cfg_.subscriber_bytes_);
      if (!adapter_->spawn_rpc(observe_stream_completion(std::move(*completed), bridge))) {
        bridge->cancel();
        bridge->complete_call();
      }
      outcome = co_await relay_stream(
          writer,
          [this, request](bounded_stream_bridge<::centurion::v1::WatchConsoleResponse>& bridge) {
            auto result = local_watch_console(
                cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_,
                [&bridge](const auto& event) { return bridge.push(event); }, bridge.stop_token(), cfg_.console_engine_,
                cs::audit_transport::unix);
            if (!result)
              return failure_outcome(result.error());
            return success_outcome();
          },
          bridge);
    }
    auto finish = adapter_->begin_operation();
    if (!finish) {
      if (bridge)
        co_await bridge->call_completion();
      else if (completed)
        static_cast<void>(co_await completed->wait(std::stop_token{}));
      co_return;
    }
    writer.Finish(to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
    if (bridge)
      co_await bridge->call_completion();
    else if (completed)
      static_cast<void>(co_await completed->wait(std::stop_token{}));
  }

  /**
   * @brief Serve the bounded model-catalog replay-then-follow stream under the mapped principal.
   *
   * Ported from the TLS listener's `serve_watch_models` on exactly the terms
   * `serve_watch_console` above was ported (tech spec 565, "The streaming
   * acceptor is ported, not rewritten"): the structure is re-sited verbatim so
   * the two transports cannot drift in stream semantics. Same shared
   * `bounded_stream_bridge` (bounded item/byte delivery; the producer never
   * waits on a slow client), same `AsyncNotifyWhenDone` →
   * `observe_stream_completion` → `bridge->cancel()` cancellation-on-disconnect
   * path, same `relay_stream` producer/consumer loop, and the same tail that
   * keeps the `ServerContext` alive until gRPC reports the call complete. Only
   * the identity step differs, and only because this transport has no per-call
   * identity to authenticate: the TLS listener derives the principal from the
   * verified client leaf, while here the frozen listener policy's mapped
   * principal and scopes are used, and the audit transport is `unix`.
   */
  auto serve_watch_models() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext context;
    auto                  completed = adapter_->begin_operation();
    if (completed)
      context.AsyncNotifyWhenDone(completed->tag());
    ::centurion::v1::WatchModelsRequest                             request;
    ::grpc::ServerAsyncWriter<::centurion::v1::WatchModelsResponse> writer(&context);
    console_service_->RequestWatchModels(&context, &request, &writer, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_watch_models());
    gate_outcome                                                                 outcome;
    std::shared_ptr<bounded_stream_bridge<::centurion::v1::WatchModelsResponse>> bridge;
    if (!completed) {
      outcome = failure_outcome(cs::error(cs::error_code::resource_exhausted, "gRPC completion admission is saturated"));
    } else {
      bridge = std::make_shared<bounded_stream_bridge<::centurion::v1::WatchModelsResponse>>(cfg_.subscriber_items_,
                                                                                             cfg_.subscriber_bytes_);
      if (!adapter_->spawn_rpc(observe_stream_completion(std::move(*completed), bridge))) {
        bridge->cancel();
        bridge->complete_call();
      }
      outcome = co_await relay_stream(
          writer,
          [this, request](bounded_stream_bridge<::centurion::v1::WatchModelsResponse>& bridge) {
            auto result = local_watch_models(
                cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_,
                [&bridge](const auto& event) { return bridge.push(event); }, bridge.stop_token(), cfg_.console_engine_,
                cs::audit_transport::unix);
            if (!result)
              return failure_outcome(result.error());
            return success_outcome();
          },
          bridge);
    }
    auto finish = adapter_->begin_operation();
    if (!finish) {
      if (bridge)
        co_await bridge->call_completion();
      else if (completed)
        static_cast<void>(co_await completed->wait(std::stop_token{}));
      co_return;
    }
    writer.Finish(to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
    if (bridge)
      co_await bridge->call_completion();
    else if (completed)
      static_cast<void>(co_await completed->wait(std::stop_token{}));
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
        auto result =
            local_watch_run(cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_, cs::audit_transport::unix,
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
            auto cursor = request.after_sequence();
            auto result = local_follow_run(
                cfg_.database_path_, request, cfg_.principal_, cfg_.scopes_,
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
                bridge.stop_token(), cs::audit_transport::unix);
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

  /** @brief Perform the ADR-0032 shutdown ordering, then unlink the owned socket; idempotent. */
  auto do_shutdown() noexcept -> void {
    if (shutdown_started_.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    // 1. Stop admission and cancel in-flight calls at the gRPC boundary. Pending
    //    accept/write/finish tags are delivered (ok=false) via the drain thread,
    //    so every awaiting RPC coroutine resumes and unwinds without tearing down
    //    a ServerContext under an outstanding gRPC operation.
    if (server_) {
      server_->Shutdown(std::chrono::system_clock::now() + std::chrono::milliseconds(cfg_.drain_deadline_));
    }
    // 2. Reuse the 5290 ordering: stop adapter admission, request cancellation,
    //    drain active RPC coroutines within the deadline, fence late producers,
    //    join the structured scope, then run the poller-join hook
    //    (server_cq_->Shutdown() + join the drain thread).
    if (adapter_) {
      adapter_->shutdown(cfg_.drain_deadline_);
    }
    // 3. The listener owns the socket file for its lifetime; remove it so a clean
    //    shutdown leaves no path behind. An unclean exit is instead recovered at
    //    the next start's bind-time probe (decision 835).
    if (!cfg_.socket_.empty()) {
      ::unlink(cfg_.socket_.c_str());
    }
  }
};

unix_listener::unix_listener(std::unique_ptr<impl> implementation) noexcept : _impl(std::move(implementation)) {
}

auto unix_listener::create(config configuration) -> std::expected<std::unique_ptr<unix_listener>, std::string> {
  // Both probes or neither (decision 1096, task 6809). An empty probe pair is the legitimate
  // "no host lifecycle" composition every embedded, test and CLI caller relies on, so emptiness
  // cannot also be allowed to mean "half-wired": the two are indistinguishable at runtime, and the
  // difference between them is a drain that waits and one that does not. A listener holding only
  // the admission probe would drain against new submissions while leaving CancelRun and the four
  // console mutations ungated, and one holding only the quiescence probe would ship exactly the
  // asymmetry ADR-0050 never sanctioned -- admitting new submissions into a stopping host while
  // refusing writes against state it already owns.
  // @see centurion::runtime::runtime_configuration::admission_probe_ for the joint contract.
  if (static_cast<bool>(configuration.admission_) != static_cast<bool>(configuration.quiescence_)) {
    return std::unexpected(std::string("unix listener requires both host lifecycle probes or neither"));
  }
  if (configuration.io_executor_ == nullptr) {
    return std::unexpected(std::string("unix listener requires the daemon's I/O executor"));
  }
  if (configuration.blocking_executor_ == nullptr) {
    return std::unexpected(std::string("unix listener requires the daemon's blocking executor"));
  }
  if (configuration.writer_executor_ == nullptr) {
    return std::unexpected(std::string("unix listener requires the daemon's serialized writer executor"));
  }
  if (configuration.max_inflight_ == 0) {
    return std::unexpected(std::string("unix listener requires a non-zero in-flight record capacity"));
  }
  // The daemon-shared console engine is what makes a live follow a follow. A
  // null engine is not a benign fallback: every WatchConsole/WatchModels stream
  // silently degrades to call-local replay-only polling, which is a capability
  // regression no test of a *served* stream would notice. Fail startup instead,
  // exactly as the TCP and TLS listeners do (tcp_listener.cpp, tls_listener.cpp),
  // so a wiring regression in engine.cpp is loud at boot rather than quiet in
  // production.
  if (configuration.console_engine_ == nullptr) {
    return std::unexpected(std::string("unix listener requires the daemon's shared console engine"));
  }
  // Explicit local-principal mapping: the configured local identity maps to
  // exactly one non-empty principal with at least one declared scope. An empty
  // or absent mapping fails before readiness rather than serving an ambiguous
  // authority. Filesystem access to the socket is never identity; this fixed
  // mapping is.
  if (configuration.principal_.empty()) {
    return std::unexpected(std::string("unix listener requires an explicit non-empty local principal"));
  }
  if (configuration.scopes_.empty()) {
    return std::unexpected(std::string("unix listener requires at least one explicit local scope"));
  }

  // Owner-only validation + bind-time stale-socket recovery, before any server
  // is built, so an unsafe or contended path fails before readiness.
  if (auto prepared = prepare_socket_path(configuration.socket_); !prepared) {
    return std::unexpected(prepared.error());
  }

  auto self  = std::make_unique<impl>();
  self->cfg_ = std::move(configuration);

  auto adapter = completion_adapter::create({.io_executor_ = self->cfg_.io_executor_, .max_inflight_ = self->cfg_.max_inflight_});
  if (!adapter) {
    return std::unexpected(adapter.error());
  }
  self->adapter_         = std::move(*adapter);
  self->service_         = std::make_unique<::centurion::v1::RunService::AsyncService>();
  self->console_service_ = std::make_unique<::centurion::v1::ConsoleService::AsyncService>();

  const std::string     target = std::format("unix:{}", self->cfg_.socket_.string());
  int                   bound  = 0;
  ::grpc::ServerBuilder builder;
  builder.AddListeningPort(target, ::grpc::InsecureServerCredentials(), &bound);
  builder.RegisterService(self->service_.get());
  builder.RegisterService(self->console_service_.get());
  self->server_cq_ = builder.AddCompletionQueue();
  self->server_    = builder.BuildAndStart();
  if (!self->server_ || bound == 0) {
    // BuildAndStart may have partially created the completion queue; drain it so
    // its destruction is safe, and clear only a socket this failed bind left
    // behind. A competing daemon may have won the bind between prepare_socket_path
    // and here (the accepted decision-835 TOCTOU); its now-live socket must never
    // be unlinked by this losing binder (task 5504).
    if (self->server_cq_) {
      self->server_cq_->Shutdown();
      void* tag          = nullptr;
      bool  delivered_ok = false;
      while (self->server_cq_->Next(&tag, &delivered_ok)) {
      }
    }
    static_cast<void>(unlink_socket_after_failed_bind(self->cfg_.socket_));
    return std::unexpected(std::format("unix listener: failed to bind owner-only socket {}", self->cfg_.socket_.string()));
  }

  // Restrict the freshly bound socket to owner-only and verify it before the
  // listener is announced ready. The parent directory (validated above) is the
  // primary boundary; this is defense in depth.
  if (auto restricted = enforce_socket_owner_only(self->cfg_.socket_); !restricted) {
    self->server_->Shutdown(std::chrono::system_clock::now());
    self->server_cq_->Shutdown();
    void* tag          = nullptr;
    bool  delivered_ok = false;
    while (self->server_cq_->Next(&tag, &delivered_ok)) {
    }
    ::unlink(self->cfg_.socket_.c_str());
    return std::unexpected(restricted.error());
  }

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
  // The non-console host-installed bundle surface. Both methods must be armed:
  // RunService is registered, so an unarmed registered method hangs a caller
  // until its deadline rather than answering Unimplemented.
  raw->adapter_->spawn_rpc(raw->serve_start_bundle_run());
  raw->adapter_->spawn_rpc(raw->serve_list_workflow_bundles());
  // CancelRun keeps its existing selected-console-lineage semantics; arming it
  // here is transport exposure only (task 6471), matching the console-surface
  // methods armed below rather than any new authorization decision.
  raw->adapter_->spawn_rpc(raw->serve_cancel_run());

  // Arm the console surface: reads on the bounded blocking pool, every mutation
  // on the serialized writer executor (ADR-0032; tech spec 565 "Mutations route
  // to the writer executor, reads to the blocking pool"), and both follows
  // (WatchConsole, WatchModels) as bounded streams.
  //
  // GetConsoleSession and RefreshModels are the only two methods left unarmed
  // here: no consumer needs them on this transport and no `local_*` entry point
  // exists for them. That is a deliberate choice, but it is NOT a free one, and
  // the cost is easy to misread. Because `ConsoleService` IS registered, an
  // unarmed method does not return `Unimplemented` — gRPC's C-core synthesizes
  // that status only for a method belonging to no registered service at all. A
  // registered method with no outstanding `RequestXxx` instead queues at the
  // transport with no consumer and **hangs until the client's deadline
  // expires**. Any method the binding spec says is served must therefore be
  // armed below; leaving one out ships a hang, not a clean error. See question
  // 935 and the long note on the "never completes a deliberately unarmed
  // console method" test for the empirical write-up.
  raw->adapter_->spawn_rpc(raw->serve_list_consoles());
  raw->adapter_->spawn_rpc(raw->serve_command_catalog());
  raw->adapter_->spawn_rpc(raw->serve_list_models());
  raw->adapter_->spawn_rpc(raw->serve_explain_model());
  raw->adapter_->spawn_rpc(raw->serve_get_console_model_selection());
  raw->adapter_->spawn_rpc(raw->serve_create_console());
  raw->adapter_->spawn_rpc(raw->serve_submit_console());
  raw->adapter_->spawn_rpc(raw->serve_close_console());
  raw->adapter_->spawn_rpc(raw->serve_select_console_model());
  raw->adapter_->spawn_rpc(raw->serve_watch_console());
  raw->adapter_->spawn_rpc(raw->serve_watch_models());

  return std::unique_ptr<unix_listener>(new unix_listener(std::move(self)));
}

unix_listener::~unix_listener() {
  _impl->do_shutdown();
}

auto unix_listener::socket_path() const -> const std::filesystem::path& {
  return _impl->cfg_.socket_;
}

auto unix_listener::shutdown() noexcept -> void {
  _impl->do_shutdown();
}

} // namespace centurion::daemon
