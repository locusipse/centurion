#include "tls_listener.hpp"

#include "centurion/v1/run.grpc.pb.h"
#include "local_reference.hpp"
#include "rpc_dispatch.hpp"
#include "run_service.hpp"
#include "tls_identity.hpp"

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <format>
#include <fstream>
#include <functional>
#include <grpc/grpc_security_constants.h>
#include <grpcpp/grpcpp.h>
#include <grpcpp/security/server_credentials.h>
#include <grpcpp/security/tls_certificate_provider.h>
#include <grpcpp/security/tls_credentials_options.h>
#include <grpcpp/server_builder.h>
#include <ios>
#include <iterator>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

import centurion.async;
import centurion.config;
import centurion.daemon.grpc_runtime;

// Plain (non-module) translation unit. It owns the gRPC and Protobuf include
// boundary (which cannot compile inside a C++ module unit on the pinned
// toolchain — see ../../CMakeLists.txt), bridges gRPC completion-queue events
// into the task-5290 `completion_adapter`, and routes every *admitted* RPC
// through the shared `centurion::service::dispatch_*` boundary onto the one
// owning `run_service`, presenting the principal mapped from the presented
// leaf certificate's exact SHA-256 DER fingerprint. It never owns a workflow
// transition or persistence projection.
//
// The gRPC completion/shutdown handling is intentionally identical to the Unix
// and in-process adapters (tasks 5291/5292) — the transports share the ADR-0032
// completion-ownership discipline. What is unique here is the default-off TLS
// 1.3 mutual-authentication TCP bind and the fail-closed fingerprint→principal
// admission (ADR-0032 "Transport parity, identity, and secure configuration").

namespace centurion::daemon {

namespace casync = centurion::async;
namespace ccfg   = centurion::config;
namespace cs     = centurion::service;
namespace gtls   = grpc::experimental;

// ---------------------------------------------------------------------------
// gRPC-facing normalization helpers (transport mapping only; no application
// state). Identical to the Unix and in-process adapters: the canonical
// `ErrorDetail` is carried verbatim in the gRPC status' error-details field so
// any transport reproduces the identical normalized error.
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
 * @brief The fail-closed rejection returned when no principal maps the presented leaf.
 *
 * The message is deliberately generic: it never echoes certificate or key bytes,
 * a subject, an issuer, or a fingerprint, so a rejection leaks neither credentials
 * nor foreign resource existence.
 */
auto unauthenticated_outcome() -> gate_outcome {
  return gate_outcome{
      .ok_            = false,
      .code_          = ::grpc::StatusCode::UNAUTHENTICATED,
      .message_       = "client certificate is not mapped to an authorized principal",
      .error_details_ = {},
  };
}

/** @brief Read a reference file's bytes, or `std::nullopt` when absent/unreadable. Bytes are never logged. */
auto read_reference(const std::filesystem::path& path) -> std::optional<std::string> {
  if (path.empty()) {
    return std::nullopt;
  }
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return std::nullopt;
  }
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

/**
 * @brief Await a synchronous job on a daemon executor, resuming on the I/O executor.
 *
 * Identical to the Unix and in-process adapters: the coroutine is suspended while
 * the job runs, the referenced request/response frame is touched by one thread at
 * a time, and the continuation always resumes through the coroutine's own executor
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

} // namespace

// ---------------------------------------------------------------------------
// Listener implementation. Every admitted RPC first authenticates the presented
// leaf certificate by exact SHA-256 DER fingerprint (tls_identity.hpp). On a
// nullptr principal the handler answers UNAUTHENTICATED and never invokes the
// local reference adapter — the domain mutation is not reached. On success it
// invokes the same `local_start_run / local_get_run / local_watch_run` adapter
// the Unix listener uses, so this transport routes through the one shared
// dispatch boundary and cannot diverge from the embedded, in-process, or Unix
// transports.
// ---------------------------------------------------------------------------
struct tls_listener::impl {
  config                                                     cfg_;
  std::string                                                bind_;
  std::uint16_t                                              bound_port_{};
  std::unique_ptr<::centurion::v1::RunService::AsyncService> service_;
  std::unique_ptr<::grpc::ServerCompletionQueue>             server_cq_;
  std::unique_ptr<::grpc::Server>                            server_;
  std::unique_ptr<completion_adapter>                        adapter_;
  std::jthread                                               drain_;
  std::atomic_bool                                           shutdown_started_{};

  /**
   * @brief Resolve the presented leaf certificate to a configured principal, or `nullptr`.
   *
   * An absent peer certificate (no `x509_pem_cert` property) or an unmapped
   * fingerprint yields `nullptr`, the fail-closed rejection performed before any
   * domain mutation. Untrusted and expired certificates never reach here: the TLS
   * layer refuses them at handshake.
   */
  auto authenticate(const ::grpc::ServerContext& context) const -> const ccfg::certificate_principal* {
    const auto auth = context.auth_context();
    if (!auth) {
      return nullptr;
    }
    const auto values = auth->FindPropertyValues(GRPC_X509_PEM_CERT_PROPERTY_NAME);
    if (values.empty()) {
      return nullptr; // no client certificate presented: fail closed
    }
    const std::string_view leaf(values.front().data(), values.front().size());
    return authenticate_leaf(*cfg_.snapshot_, leaf);
  }

  /** @brief Accept one StartRun call, re-arm, authenticate the leaf, then dispatch or reject. */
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
    gate_outcome           outcome;
    const auto*            principal = authenticate(context);
    if (principal == nullptr) {
      outcome = unauthenticated_outcome(); // reject before any domain mutation
    } else {
      const std::string mapped = principal->principal_;
      // StartRun is a mutation: its durable commit runs on the daemon's
      // serialized writer queue (ADR-0032), never on the blocking pool.
      outcome = co_await blocking_invoke(
          cfg_.writer_executor_,
          [this, &request, &response, mapped] {
            auto result = local_start_run(cfg_.database_path_, request, mapped, cs::audit_transport::tls);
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

  /** @brief Accept one GetRun call, re-arm, authenticate the leaf, then dispatch or reject. */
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
    gate_outcome         outcome;
    const auto*          principal = authenticate(context);
    if (principal == nullptr) {
      outcome = unauthenticated_outcome();
    } else {
      const std::string mapped = principal->principal_;
      outcome                  = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response, mapped] {
        auto result = local_get_run(cfg_.database_path_, request, mapped, cs::audit_transport::tls);
        if (!result) {
          return failure_outcome(result.error());
        }
        response = std::move(*result);
        return success_outcome();
      });
    }
    auto finish = adapter_->begin_operation();
    if (!finish) {
      co_return;
    }
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Accept one WatchRun call, re-arm, authenticate, then replay in order or reject. */
  auto serve_watch_run() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept) {
      co_return;
    }
    ::grpc::ServerContext                             context;
    cs::watch_run_request                             request;
    ::grpc::ServerAsyncWriter<cs::watch_run_response> writer(&context);
    service_->RequestWatchRun(&context, &request, &writer, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded) {
      co_return;
    }
    adapter_->spawn_rpc(serve_watch_run());

    std::vector<cs::watch_run_response> events;
    gate_outcome                        outcome;
    const auto*                         principal = authenticate(context);
    if (principal == nullptr) {
      outcome = unauthenticated_outcome(); // reject before any domain read/mutation
    } else {
      const std::string mapped = principal->principal_;
      outcome                  = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &events, mapped] {
        auto result = local_watch_run(
            cfg_.database_path_, request, mapped, cs::audit_transport::tls,
            [&request](const std::vector<cs::watch_run_response>& responses) -> std::expected<void, cs::error> {
              auto cursor = request.after_sequence();
              for (const auto& response : responses) {
                if (auto valid = cs::validate_rpc_response(cs::rpc_operation::watch_run, response); !valid)
                  return std::unexpected(cs::watch_run_item_too_large_error(cursor));
                cursor = response.event().sequence();
              }
              return {};
            });
        if (!result) {
          return failure_outcome(result.error());
        }
        events = std::move(*result);
        return success_outcome();
      });
    }
    if (outcome.ok_) {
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
    // A TCP listener owns no filesystem artifact to unlink at shutdown.
  }
};

tls_listener::tls_listener(std::unique_ptr<impl> implementation) noexcept : _impl(std::move(implementation)) {
}

auto tls_listener::remote_admission_enabled(const ccfg::service_plane_snapshot& snapshot) noexcept -> bool {
  const auto& remote = snapshot.remote_;
  return remote.enabled_ && !remote.bind_.empty() && !remote.trust_roots_.empty() && !remote.certificate_.empty() &&
         !remote.private_key_.empty() && !remote.principals_.empty();
}

auto tls_listener::create(config configuration) -> std::expected<std::unique_ptr<tls_listener>, std::string> {
  if (configuration.snapshot_ == nullptr) {
    return std::unexpected(std::string("tls listener requires a frozen service-plane snapshot"));
  }
  if (configuration.io_executor_ == nullptr) {
    return std::unexpected(std::string("tls listener requires the daemon's I/O executor"));
  }
  if (configuration.blocking_executor_ == nullptr) {
    return std::unexpected(std::string("tls listener requires the daemon's blocking executor"));
  }
  if (configuration.max_inflight_ == 0) {
    return std::unexpected(std::string("tls listener requires a non-zero in-flight record capacity"));
  }

  // Default-off gate (ADR-0032). Remote admission is off unless the complete
  // remote policy validates; when it does not, NO TCP bind is performed at all.
  if (!remote_admission_enabled(*configuration.snapshot_)) {
    return std::unexpected(std::string("tls listener: remote admission is disabled; no TCP bind performed"));
  }

  // A live listener admits mutations, which must reach the daemon's one
  // serialized writer queue (ADR-0032); refuse to bind without it.
  if (configuration.writer_executor_ == nullptr) {
    return std::unexpected(std::string("tls listener requires the daemon's serialized writer executor"));
  }

  const auto& remote = configuration.snapshot_->remote_;

  // Read the TLS material. Config load already validated these are real,
  // readable, safely-permissioned files; re-read fails closed if that changed.
  // The bytes stay in process memory for gRPC and are never logged or persisted.
  const auto trust_roots = read_reference(remote.trust_roots_);
  const auto certificate = read_reference(remote.certificate_);
  const auto private_key = read_reference(remote.private_key_);
  if (!trust_roots || !certificate || !private_key) {
    return std::unexpected(std::string("tls listener: a configured TLS reference is unreadable"));
  }

  // TLS 1.3 mutual authentication: require and verify a client certificate that
  // chains to the configured trust roots, present the server identity, and pin
  // both the minimum and maximum negotiated version to TLS 1.3. The provider
  // holds the material in memory only — nothing is written back to disk or logs.
  auto provider = std::make_shared<gtls::InMemoryCertificateProvider>();
  if (!provider->UpdateRoot(*trust_roots).ok()) {
    return std::unexpected(std::string("tls listener: configured trust roots are not valid PEM"));
  }
  std::vector<gtls::IdentityKeyOrSignerCertPair> identity{{.private_key = *private_key, .certificate_chain = *certificate}};
  if (!provider->UpdateIdentityKeyCertPair(std::move(identity)).ok()) {
    return std::unexpected(std::string("tls listener: server certificate and key are not a valid PEM pair"));
  }
  auto options = gtls::TlsServerCredentialsOptions::Create(provider);
  if (!options.ok()) {
    return std::unexpected(std::string("tls listener: TLS credential options rejected the server identity"));
  }
  options->set_root_certificate_provider(provider);
  options->set_cert_request_type(GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
  options->set_min_tls_version(TLS1_3);
  options->set_max_tls_version(TLS1_3);
  auto credentials = gtls::TlsServerCredentials(*options);
  if (!credentials) {
    return std::unexpected(std::string("tls listener: failed to build TLS 1.3 mutual-authentication credentials"));
  }

  auto self   = std::make_unique<impl>();
  self->cfg_  = std::move(configuration);
  self->bind_ = remote.bind_;

  auto adapter = completion_adapter::create({.io_executor_ = self->cfg_.io_executor_, .max_inflight_ = self->cfg_.max_inflight_});
  if (!adapter) {
    return std::unexpected(adapter.error());
  }
  self->adapter_ = std::move(*adapter);
  self->service_ = std::make_unique<::centurion::v1::RunService::AsyncService>();

  int                   bound = 0;
  ::grpc::ServerBuilder builder;
  builder.AddListeningPort(self->bind_, credentials, &bound);
  builder.RegisterService(self->service_.get());
  self->server_cq_ = builder.AddCompletionQueue();
  self->server_    = builder.BuildAndStart();
  if (!self->server_ || bound == 0) {
    if (self->server_cq_) {
      self->server_cq_->Shutdown();
      void* tag          = nullptr;
      bool  delivered_ok = false;
      while (self->server_cq_->Next(&tag, &delivered_ok)) {
      }
    }
    return std::unexpected(std::format("tls listener: failed to bind TLS endpoint {}", self->bind_));
  }
  self->bound_port_ = static_cast<std::uint16_t>(bound);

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
  raw->adapter_->spawn_rpc(raw->serve_watch_run());

  return std::unique_ptr<tls_listener>(new tls_listener(std::move(self)));
}

tls_listener::~tls_listener() {
  _impl->do_shutdown();
}

auto tls_listener::bind_endpoint() const -> const std::string& {
  return _impl->bind_;
}

auto tls_listener::bound_port() const noexcept -> std::uint16_t {
  return _impl->bound_port_;
}

auto tls_listener::shutdown() noexcept -> void {
  _impl->do_shutdown();
}

} // namespace centurion::daemon
