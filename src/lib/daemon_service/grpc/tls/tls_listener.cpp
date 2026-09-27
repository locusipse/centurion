/**
 * @file
 * @brief Implements the bounded mutual-TLS gRPC listener.
 *
 * The listener validates configured material, authenticates peer fingerprints, registers the supported unary and
 * streaming services, and routes them through shared audit and dispatch boundaries.
 * @see tls_listener.hpp
 * @see tls_identity.hpp
 */
#include "tls_listener.hpp"

#include "artifact_readiness.hpp"
#include "artifact_service.hpp"
#include "centurion/v1/artifact.grpc.pb.h"
#include "centurion/v1/console.grpc.pb.h"
#include "centurion/v1/run.grpc.pb.h"
#include "console_engine.hpp"
#include "console_service.hpp"
#include "local_reference.hpp"
#include "rpc_audit.hpp"
#include "rpc_dispatch.hpp"
#include "run_service.hpp"
#include "tls_identity.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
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
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

import centurion.async;
import centurion.config;
import centurion.daemon.grpc_runtime;
import centurion.store;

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

/** @brief Typed resumable overflow for a TLS artifact-download queue ceiling. */
auto download_overflow_error(std::uint64_t last_safe_offset) -> cs::error {
  ::centurion::v1::StreamCursorDetail cursor;
  cursor.set_stream(std::string(cs::rpc_semantics(cs::rpc_operation::download_artifact).name_));
  cursor.set_last_safe_offset(last_safe_offset);
  ::google::protobuf::Any detail;
  if (!detail.PackFrom(cursor))
    return cs::error(cs::error_code::internal, "failed to encode artifact download resume cursor");
  return cs::error(cs::error_code::resource_exhausted, "artifact download subscriber queue capacity exceeded", std::move(detail));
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

/**
 * @brief The retryable refusal returned once the owning host stopped accepting durable writes (ADR-0051).
 *
 * `unavailable` and nothing else: the caller retries the identical request against the next host and
 * resolves it from the same durable state. The refusal is taken before the shared dispatch boundary,
 * so it commits nothing at all -- not even the redacted audit record that boundary writes -- which is
 * what keeps it clear of ADR-0048's ban on a durable refusal ahead of a replay.
 */
auto draining_outcome() -> gate_outcome {
  return gate_outcome{
      .ok_            = false,
      .code_          = ::grpc::StatusCode::UNAVAILABLE,
      .message_       = "host is draining and is not accepting new durable writes",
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
    if constexpr (std::same_as<std::invoke_result_t<Fn&>, gate_outcome>) {
      // Never run a saturated synchronous read inline on the I/O executor. A
      // waiting stream read used to park the libuv loop here, making unrelated
      // unary calls and shutdown unresponsive under follow saturation.
      _result = failure_outcome(cs::error(cs::error_code::resource_exhausted, "blocking service admission is saturated"));
      io->post([continuation] { continuation.resume(); });
    } else {
      job();
    }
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
 * @brief Bounded non-blocking handoff between an admitted application producer and gRPC I/O.
 *
 * Producers never wait for a slow client. The configured item and serialized-byte
 * ceilings refuse the first unsafe item; the owning service then returns its typed
 * durable cursor/offset so the client can resume without a delivery-state row.
 */
template <typename Item>
class bounded_stream_bridge {
  struct queued_item {
    Item        item_;
    std::size_t bytes_{};
  };

  std::mutex              _mutex;
  std::deque<queued_item> _items;
  std::size_t             _queued_bytes{};
  std::size_t             _maximum_items;
  std::size_t             _maximum_bytes;
  gate_outcome            _outcome{success_outcome()};
  std::stop_source        _stopped;
  std::coroutine_handle<> _waiter{};
  casync::executor*       _waiter_executor{};
  std::coroutine_handle<> _producer_waiter{};
  casync::executor*       _producer_waiter_executor{};
  std::coroutine_handle<> _call_waiter{};
  casync::executor*       _call_waiter_executor{};
  bool                    _closed{};
  bool                    _producer_completed{};
  bool                    _call_completed{};

  auto wake(std::coroutine_handle<> waiter, casync::executor* executor) -> void {
    if (waiter && executor != nullptr)
      executor->post([waiter] { waiter.resume(); });
  }

public:
  bounded_stream_bridge(std::size_t maximum_items, std::size_t maximum_bytes)
      : _maximum_items(maximum_items), _maximum_bytes(maximum_bytes) {
  }

  [[nodiscard]] auto push(Item item) -> bool {
    const auto              bytes = static_cast<std::size_t>(item.ByteSizeLong());
    std::coroutine_handle<> waiter;
    casync::executor*       executor = nullptr;
    {
      std::scoped_lock lock(_mutex);
      if (_stopped.stop_requested() || _closed || _items.size() >= _maximum_items || bytes > _maximum_bytes ||
          _queued_bytes > _maximum_bytes - bytes)
        return false;
      _items.push_back(queued_item{.item_ = std::move(item), .bytes_ = bytes});
      _queued_bytes += bytes;
      waiter   = std::exchange(_waiter, {});
      executor = std::exchange(_waiter_executor, nullptr);
    }
    wake(waiter, executor);
    return true;
  }

  auto close(gate_outcome outcome) -> void {
    std::coroutine_handle<> waiter;
    casync::executor*       executor = nullptr;
    {
      std::scoped_lock lock(_mutex);
      if (_closed)
        return;
      _outcome = std::move(outcome);
      _closed  = true;
      waiter   = std::exchange(_waiter, {});
      executor = std::exchange(_waiter_executor, nullptr);
    }
    wake(waiter, executor);
  }

  auto complete_producer(gate_outcome outcome) -> void {
    std::coroutine_handle<> item_waiter;
    casync::executor*       item_executor = nullptr;
    std::coroutine_handle<> producer_waiter;
    casync::executor*       producer_executor = nullptr;
    {
      std::scoped_lock lock(_mutex);
      if (!_closed) {
        _outcome      = std::move(outcome);
        _closed       = true;
        item_waiter   = std::exchange(_waiter, {});
        item_executor = std::exchange(_waiter_executor, nullptr);
      }
      _producer_completed = true;
      producer_waiter     = std::exchange(_producer_waiter, {});
      producer_executor   = std::exchange(_producer_waiter_executor, nullptr);
    }
    wake(item_waiter, item_executor);
    wake(producer_waiter, producer_executor);
  }

  auto complete_call() -> void {
    std::coroutine_handle<> waiter;
    casync::executor*       executor = nullptr;
    {
      std::scoped_lock lock(_mutex);
      _call_completed = true;
      waiter          = std::exchange(_call_waiter, {});
      executor        = std::exchange(_call_waiter_executor, nullptr);
    }
    wake(waiter, executor);
  }

  auto cancel() -> void {
    _stopped.request_stop();
    close(failure_outcome(cs::error(cs::error_code::cancelled, "gRPC stream consumer cancelled")));
  }

  [[nodiscard]] auto stop_token() const noexcept -> std::stop_token {
    return _stopped.get_token();
  }

  class next_awaitable {
    bounded_stream_bridge* _owner;

  public:
    explicit next_awaitable(bounded_stream_bridge& owner) : _owner(std::addressof(owner)) {
    }

    [[nodiscard]] auto await_ready() const noexcept -> bool {
      return false;
    }

    template <typename Promise>
    auto await_suspend(std::coroutine_handle<Promise> continuation) -> void {
      auto* executor = std::addressof(continuation.promise().current_executor());
      bool  ready    = false;
      {
        std::scoped_lock lock(_owner->_mutex);
        ready = !_owner->_items.empty() || _owner->_closed;
        if (!ready) {
          _owner->_waiter          = continuation;
          _owner->_waiter_executor = executor;
        }
      }
      if (ready)
        executor->post([continuation] { continuation.resume(); });
    }

    auto await_resume() -> std::expected<std::optional<Item>, gate_outcome> {
      std::scoped_lock lock(_owner->_mutex);
      if (!_owner->_items.empty()) {
        auto item = std::move(_owner->_items.front());
        _owner->_items.pop_front();
        _owner->_queued_bytes -= item.bytes_;
        return std::optional<Item>{std::move(item.item_)};
      }
      if (!_owner->_outcome.ok_)
        return std::unexpected(_owner->_outcome);
      return std::optional<Item>{};
    }
  };

  [[nodiscard]] auto next() -> next_awaitable {
    return next_awaitable(*this);
  }

  class producer_completion_awaitable {
    bounded_stream_bridge* _owner;

  public:
    explicit producer_completion_awaitable(bounded_stream_bridge& owner) : _owner(std::addressof(owner)) {
    }

    [[nodiscard]] auto await_ready() const noexcept -> bool {
      return false;
    }

    template <typename Promise>
    auto await_suspend(std::coroutine_handle<Promise> continuation) -> void {
      auto* executor = std::addressof(continuation.promise().current_executor());
      bool  ready    = false;
      {
        std::scoped_lock lock(_owner->_mutex);
        ready = _owner->_producer_completed;
        if (!ready) {
          _owner->_producer_waiter          = continuation;
          _owner->_producer_waiter_executor = executor;
        }
      }
      if (ready)
        executor->post([continuation] { continuation.resume(); });
    }

    auto await_resume() const noexcept -> void {
    }
  };

  [[nodiscard]] auto producer_completion() -> producer_completion_awaitable {
    return producer_completion_awaitable(*this);
  }

  class call_completion_awaitable {
    bounded_stream_bridge* _owner;

  public:
    explicit call_completion_awaitable(bounded_stream_bridge& owner) : _owner(std::addressof(owner)) {
    }

    [[nodiscard]] auto await_ready() const noexcept -> bool {
      return false;
    }

    template <typename Promise>
    auto await_suspend(std::coroutine_handle<Promise> continuation) -> void {
      auto* executor = std::addressof(continuation.promise().current_executor());
      bool  ready    = false;
      {
        std::scoped_lock lock(_owner->_mutex);
        ready = _owner->_call_completed;
        if (!ready) {
          _owner->_call_waiter          = continuation;
          _owner->_call_waiter_executor = executor;
        }
      }
      if (ready)
        executor->post([continuation] { continuation.resume(); });
    }

    auto await_resume() const noexcept -> void {
    }
  };

  [[nodiscard]] auto call_completion() -> call_completion_awaitable {
    return call_completion_awaitable(*this);
  }
};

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
  config                                                          cfg_;
  std::string                                                     bind_;
  std::uint16_t                                                   bound_port_{};
  std::unique_ptr<::centurion::v1::RunService::AsyncService>      service_;
  std::unique_ptr<::centurion::v1::ConsoleService::AsyncService>  console_service_;
  std::unique_ptr<::centurion::v1::ArtifactService::AsyncService> artifact_service_;
  std::unique_ptr<::grpc::ServerCompletionQueue>                  server_cq_;
  std::unique_ptr<::grpc::Server>                                 server_;
  std::unique_ptr<completion_adapter>                             adapter_;
  std::jthread                                                    drain_;
  std::atomic_bool                                                shutdown_started_{};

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

  /** @brief Turn gRPC call completion into cooperative producer cancellation. */
  template <typename Response>
  auto observe_stream_completion(completion_operation completed, std::shared_ptr<bounded_stream_bridge<Response>> bridge)
      -> casync::task<void> {
    static_cast<void>(co_await completed.wait(std::stop_token{}));
    bridge->cancel();
    bridge->complete_call();
  }

  /** @brief Relay one live producer through the bounded item/byte TLS stream bridge. */
  template <typename Response, typename Producer>
  auto relay_stream(::grpc::ServerAsyncWriter<Response>& writer, Producer producer,
                    std::shared_ptr<bounded_stream_bridge<Response>> bridge = {}) -> casync::task<gate_outcome> {
    if (!bridge) {
      bridge = std::make_shared<bounded_stream_bridge<Response>>(cfg_.snapshot_->limits_.subscriber_items_,
                                                                 cfg_.snapshot_->limits_.subscriber_bytes_);
    }
    auto admitted = cfg_.blocking_executor_->try_post(
        [bridge, producer = std::move(producer)]() mutable { bridge->complete_producer(producer(*bridge)); });
    if (admitted != casync::schedule_status::accepted)
      co_return failure_outcome(cs::error(cs::error_code::resource_exhausted, "blocking stream admission is saturated"));
    for (;;) {
      auto next = co_await bridge->next();
      if (!next) {
        // The producer returns only after the canonical dispatch has made its
        // terminal audit durable. Keep transport completion behind that seam.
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

  /**
   * @brief Construct the authenticated service-plane artifact authority for one dispatch.
   *
   * The `console_service` built below answers its own keys and is given
   * `artifact_capability_probe` as its extension; it is given no workspace probe,
   * which is deliberate — this listener routes no workspace method, so any
   * workspace key it advertised would name an affordance this plane cannot serve.
   * That, not ADR-0040, is what withholds all four keys: the ADR's non-owner
   * treatment of `mutual_tls` covers only the two model-facing tool keys, and
   * `authorize_workspace_capability` admits `centurion.workspace.registry` and
   * `.selection` on every transport. See the service-plane guard in
   * console_service_tests.cpp (task 5849) for the full boundary.
   *
   * The operation is a template parameter rather than a runtime argument so the
   * coverage assertion sits on the dispatch itself (task 5909). The predecessor
   * form asserted a hand-kept `tls_artifact_operations` array beside this
   * function, which nothing tied to what the listener actually spawns: adding
   * `serve_show_workspace()` to the spawn list without touching the array
   * compiled clean and shipped a method that refuses every call for a reason no
   * client can see — the exact failure class task 5881's guard exists to prevent,
   * displaced one level out. The routed set is now exactly the set of
   * instantiations of this template, so a workspace method dispatched here fails
   * the build instead.
   *
   * The three RunService operations and the two console streams this listener
   * also serves are not dispatched here: they delegate to the gates
   * `local_reference.cpp` composes, which carry the same assertion on their own
   * construction.
   */
  template <cs::rpc_operation operation, typename Request, typename Fn>
  auto dispatch_artifact(const Request& request, std::string_view principal, std::span<const std::string> authorization_scopes,
                         Fn&& fn, bool record_audit = true) const -> decltype(fn(std::declval<cs::artifact_service&>())) {
    static_assert(cs::capability_probe_covers(std::array{operation},
                                              cs::capability_probe_source::console | cs::capability_probe_source::artifact),
                  "the TLS artifact gate must compose a probe that resolves every key its routed operations declare");
    using result_type = decltype(fn(std::declval<cs::artifact_service&>()));
    // A remote caller's method scope is transport policy, so reject it before
    // opening the per-call store or constructing artifact_service (whose
    // constructor creates the staging and published roots). The canonical
    // dispatcher repeats this gate for admitted calls; this preflight exists to
    // keep denied requests from constructing any database/filesystem authority.
    if (auto authorized = cs::authorize_rpc_scope(operation, authorization_scopes); !authorized)
      return result_type(std::unexpected(authorized.error()));
    auto database = store::database::open(store::options{.path_ = cfg_.database_path_, .create_ = false});
    if (!database) {
      return result_type(std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message()))));
    }
    store::artifact_repository  artifacts(*database);
    store::console_repository   artifact_consoles(*database);
    store::rpc_audit_repository audit_repository(*database);
    cs::rpc_audit_recorder      audit(audit_repository);
    const auto                  root = cfg_.database_path_.parent_path() / "artifacts";
    cs::console_engine          engine(cfg_.database_path_);
    cs::console_service         consoles(engine, cs::artifact_capability_probe(root / "staging", root / "published"));
    cs::artifact_service service(artifacts, artifact_consoles, root / "staging", root / "published",
                                 cfg_.snapshot_->limits_.artifact_chunk_bytes_, cfg_.snapshot_->limits_.artifact_total_bytes_);
    result_type          result;
    const cs::rpc_gate_context gate{
        .call_                 = cs::rpc_call_context{.started_at_         = std::chrono::steady_clock::now(),
                                                      .requested_deadline_ = cs::rpc_transport_deadline(operation),
                                                      .stop_               = {}},
        .principal_            = principal,
        .authorization_scopes_ = authorization_scopes,
        .capability_probe_     = [&consoles](std::string_view key) { return consoles.advertised_capability(key); },
        .audit_recorder_       = record_audit ? &audit : nullptr,
        .audit_transport_      = cs::audit_transport::tls};
    const auto dispatched = cs::dispatch_rpc_operation(operation, request, gate, [&] {
      result = fn(service);
      if (!result)
        return std::expected<void, cs::error>(std::unexpected(result.error()));
      return std::expected<void, cs::error>{};
    });
    if (!dispatched)
      return result_type(std::unexpected(dispatched.error()));
    return result;
  }

  /** @brief Persist the one terminal audit outcome for an admitted UploadArtifact call. */
  auto record_upload_artifact_outcome(std::string_view principal, std::optional<std::string_view> upload_id,
                                      const std::expected<void, cs::error>& outcome) const -> std::expected<void, cs::error> {
    auto database = store::database::open(store::options{.path_ = cfg_.database_path_, .create_ = false});
    if (!database)
      return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
    store::rpc_audit_repository        audit_repository(*database);
    cs::rpc_audit_recorder             audit(audit_repository);
    const cs::rpc_audit_recorder::call call{
        .operation_   = cs::rpc_operation::upload_artifact,
        .principal_   = principal,
        .transport_   = cs::audit_transport::tls,
        .target_kind_ = upload_id ? std::optional<std::string_view>{"artifact_upload"} : std::nullopt,
        .target_id_   = upload_id,
    };
    return audit.record_completed(call, outcome);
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
      const auto        scopes = principal->scopes_;
      // StartRun is a mutation: its durable commit runs on the daemon's
      // serialized writer queue (ADR-0032), never on the blocking pool.
      //
      // Both lease classes, in their two different positions. The admission lease is the
      // *decision* and is taken inside `run_service`, at the durable boundary under the
      // transaction that moves lifecycle state; `cfg_.admission_` is forwarded there rather
      // than called here. The quiescence lease below is only a *wait*, and this transport
      // takes one on every mutating arm including this one -- see the rule recorded on
      // `cs::quiescence_probe`.
      auto quiescence = enter_write();
      if (!quiescence) {
        outcome = draining_outcome();
      } else {
        outcome = co_await blocking_invoke(
            cfg_.writer_executor_,
            [this, &request, &response, mapped, scopes] {
              auto result = local_start_run(cfg_.database_path_, request, mapped, scopes, cs::audit_transport::tls,
                                            cfg_.policy_snapshot_, cfg_.budget_snapshot_, cfg_.admission_);
              if (!result) {
                return failure_outcome(result.error());
              }
              response = std::move(*result);
              return success_outcome();
            },
            writer_saturated_outcome());
      }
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
      const auto        scopes = principal->scopes_;
      outcome                  = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response, mapped, scopes] {
        auto result = local_get_run(cfg_.database_path_, request, mapped, scopes, cs::audit_transport::tls);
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
    gate_outcome                     outcome;
    const auto*                      principal = authenticate(context);
    if (principal == nullptr) {
      outcome = unauthenticated_outcome();
    } else {
      const std::string mapped = principal->principal_;
      const auto        scopes = principal->scopes_;
      outcome                  = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response, mapped, scopes] {
        auto result = local_list_run_executions(cfg_.database_path_, request, mapped, scopes, cs::audit_transport::tls);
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

    std::vector<cs::watch_run_response>                            events;
    gate_outcome                                                   outcome;
    std::shared_ptr<bounded_stream_bridge<cs::watch_run_response>> bridge;
    const auto*                                                    principal = authenticate(context);
    if (!completed) {
      outcome = failure_outcome(cs::error(cs::error_code::resource_exhausted, "gRPC completion admission is saturated"));
    } else if (principal == nullptr) {
      outcome = unauthenticated_outcome(); // reject before any domain read/mutation
    } else {
      const std::string mapped = principal->principal_;
      const auto        scopes = principal->scopes_;
      if (request.replay_only()) {
        outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &events, mapped, scopes] {
          auto result =
              local_watch_run(cfg_.database_path_, request, mapped, scopes, cs::audit_transport::tls,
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
      } else {
        bridge = std::make_shared<bounded_stream_bridge<cs::watch_run_response>>(cfg_.snapshot_->limits_.subscriber_items_,
                                                                                 cfg_.snapshot_->limits_.subscriber_bytes_);
        if (!adapter_->spawn_rpc(observe_stream_completion(std::move(*completed), bridge))) {
          bridge->cancel();
          bridge->complete_call();
        }
        outcome = co_await relay_stream(
            writer,
            [this, request, mapped, scopes](bounded_stream_bridge<cs::watch_run_response>& bridge) {
              auto cursor = request.after_sequence();
              auto result = local_follow_run(
                  cfg_.database_path_, request, mapped, scopes,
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
                  bridge.stop_token(), cs::audit_transport::tls);
              if (!result)
                return failure_outcome(result.error());
              return success_outcome();
            },
            bridge);
      }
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

  /** @brief Accept authenticated durable upload admission over the TLS service. */
  auto serve_get_artifact() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept)
      co_return;
    ::grpc::ServerContext                                                   context;
    ::centurion::v1::GetArtifactRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::GetArtifactResponse> responder(&context);
    artifact_service_->RequestGetArtifact(&context, &request, &responder, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded)
      co_return;
    adapter_->spawn_rpc(serve_get_artifact());
    ::centurion::v1::GetArtifactResponse response;
    gate_outcome                         outcome;
    if (const auto* identity = authenticate(context); identity == nullptr)
      outcome = unauthenticated_outcome();
    else {
      const std::string principal = identity->principal_;
      const auto        scopes    = identity->scopes_;
      outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response, principal, scopes] {
        auto result = dispatch_artifact<cs::rpc_operation::get_artifact>(
            request, principal, scopes,
            [&request, principal](cs::artifact_service& service) { return service.get_artifact(request, principal); });
        if (!result)
          return failure_outcome(result.error());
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

  auto serve_list_artifacts() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept)
      co_return;
    ::grpc::ServerContext                                                     context;
    ::centurion::v1::ListArtifactsRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::ListArtifactsResponse> responder(&context);
    artifact_service_->RequestListArtifacts(&context, &request, &responder, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded)
      co_return;
    adapter_->spawn_rpc(serve_list_artifacts());
    ::centurion::v1::ListArtifactsResponse response;
    gate_outcome                           outcome;
    if (const auto* identity = authenticate(context); identity == nullptr)
      outcome = unauthenticated_outcome();
    else {
      const std::string principal = identity->principal_;
      const auto        scopes    = identity->scopes_;
      outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response, principal, scopes] {
        auto result = dispatch_artifact<cs::rpc_operation::list_artifacts>(
            request, principal, scopes,
            [&request, principal](cs::artifact_service& service) { return service.list_artifacts(request, principal); });
        if (!result)
          return failure_outcome(result.error());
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

  /** @brief Accept authenticated durable upload admission over the TLS service. */
  auto serve_begin_artifact_upload() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept)
      co_return;
    ::grpc::ServerContext                                                           context;
    ::centurion::v1::BeginArtifactUploadRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::BeginArtifactUploadResponse> responder(&context);
    artifact_service_->RequestBeginArtifactUpload(&context, &request, &responder, server_cq_.get(), server_cq_.get(),
                                                  accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded)
      co_return;
    adapter_->spawn_rpc(serve_begin_artifact_upload());
    ::centurion::v1::BeginArtifactUploadResponse response;
    gate_outcome                                 outcome;
    if (const auto* identity = authenticate(context); identity == nullptr) {
      outcome = unauthenticated_outcome();
    } else {
      const std::string principal = identity->principal_;
      const auto        scopes    = identity->scopes_;
      // The ADR-0051 quiescence lease for this durable write, taken before the job is posted
      // and held in this coroutine frame across the dispatch, so the owning host's bounded
      // drain does not return while the commit is still running. Refused only once the host
      // has stopped accepting, and the refusal is taken before the shared dispatch boundary,
      // so it writes nothing at all -- not even the boundary's redacted audit record.
      auto quiescence = enter_write();
      if (!quiescence) {
        outcome = draining_outcome();
      } else {
        outcome = co_await blocking_invoke(
            cfg_.writer_executor_,
            [this, &request, &response, principal, scopes] {
              auto result = dispatch_artifact<cs::rpc_operation::begin_artifact_upload>(
                  request, principal, scopes, [&request, principal](cs::artifact_service& service) {
                    return service.begin_artifact_upload(request, principal);
                  });
              if (!result)
                return failure_outcome(result.error());
              response = std::move(*result);
              return success_outcome();
            },
            writer_saturated_outcome());
      }
    }
    auto finish = adapter_->begin_operation();
    if (!finish)
      co_return;
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Accept an authenticated client stream and durably advance each exact-offset chunk. */
  auto serve_upload_artifact() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept)
      co_return;
    ::grpc::ServerContext context;
    auto                  completed = adapter_->begin_operation();
    if (completed)
      context.AsyncNotifyWhenDone(completed->tag());
    ::grpc::ServerAsyncReader<::centurion::v1::UploadArtifactResponse, ::centurion::v1::UploadArtifactRequest> reader(&context);
    artifact_service_->RequestUploadArtifact(&context, &reader, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded)
      co_return;
    adapter_->spawn_rpc(serve_upload_artifact());
    ::centurion::v1::UploadArtifactResponse response;
    gate_outcome                            outcome = success_outcome();
    std::expected<void, cs::error>          terminal_outcome;
    std::optional<std::string>              audit_upload_id;
    bool                                    audit_admitted = false;
    struct stream_identity {
      std::string   request_id_;
      std::string   console_session_id_;
      std::string   upload_id_;
      std::uint64_t generation_{};
    };
    std::optional<stream_identity> stable_identity;
    const auto*                    identity = authenticate(context);
    if (!completed) {
      const auto failure = cs::error(cs::error_code::resource_exhausted, "gRPC completion admission is saturated");
      outcome            = failure_outcome(failure);
      terminal_outcome   = std::unexpected(failure);
    } else if (identity == nullptr) {
      outcome = unauthenticated_outcome();
    } else {
      const std::string principal = identity->principal_;
      const auto        scopes    = identity->scopes_;
      // One ADR-0051 quiescence lease for the whole client stream rather than one per chunk:
      // every chunk of an upload is a durable write, and a lease released between chunks would
      // let a drain return mid-upload. Taken before `audit_admitted` is set, so a refusal does
      // not even record the terminal audit outcome an admitted stream writes.
      auto quiescence = enter_write();
      if (auto authorized = cs::authorize_rpc_scope(cs::rpc_operation::upload_artifact, scopes); !authorized) {
        outcome = failure_outcome(authorized.error());
      } else if (!quiescence) {
        outcome = draining_outcome();
      } else {
        audit_admitted = true;
        for (;;) {
          ::centurion::v1::UploadArtifactRequest request;
          auto                                   read = adapter_->begin_operation();
          if (!read) {
            const auto failure = cs::error(cs::error_code::cancelled, "gRPC stream admission closed");
            outcome            = failure_outcome(failure);
            terminal_outcome   = std::unexpected(failure);
            break;
          }
          reader.Read(&request, read->tag());
          if (co_await read->wait(std::stop_token{}) != completion_outcome::succeeded)
            break;

          const stream_identity next_identity{
              .request_id_         = request.request_id(),
              .console_session_id_ = request.console_session_id(),
              .upload_id_          = request.upload_id(),
              .generation_         = request.generation(),
          };
          if (stable_identity && (stable_identity->request_id_ != next_identity.request_id_ ||
                                  stable_identity->console_session_id_ != next_identity.console_session_id_ ||
                                  stable_identity->upload_id_ != next_identity.upload_id_ ||
                                  stable_identity->generation_ != next_identity.generation_)) {
            const auto failure =
                cs::error(cs::error_code::invalid_argument, "artifact upload stream identity changed between chunks");
            outcome          = failure_outcome(failure);
            terminal_outcome = std::unexpected(failure);
            break;
          }
          if (!stable_identity)
            stable_identity = next_identity;

          using upload_result = std::expected<::centurion::v1::UploadArtifactResponse, cs::error>;
          auto result         = co_await blocking_invoke(
              cfg_.writer_executor_,
              [this, &request, principal, scopes] {
                return dispatch_artifact<cs::rpc_operation::upload_artifact>(
                    request, principal, scopes,
                    [&request, principal](cs::artifact_service& service) { return service.upload_artifact(request, principal); },
                    false);
              },
              upload_result(
                  std::unexpected(cs::error(cs::error_code::resource_exhausted, "serialized writer queue is saturated"))));
          if (!result) {
            outcome          = failure_outcome(result.error());
            terminal_outcome = std::unexpected(result.error());
            break;
          }
          response        = std::move(*result);
          audit_upload_id = stable_identity->upload_id_;
        }
        if (outcome.ok_ && !stable_identity) {
          const auto failure = cs::error(cs::error_code::invalid_argument, "artifact upload stream requires a chunk");
          outcome            = failure_outcome(failure);
          terminal_outcome   = std::unexpected(failure);
        }
      }

      auto finish = adapter_->begin_operation();
      if (finish) {
        reader.Finish(response, to_grpc_status(outcome), finish->tag());
        static_cast<void>(co_await finish->wait(std::stop_token{}));
      }
      const auto call_completion = co_await completed->wait(std::stop_token{});
      if (call_completion != completion_outcome::succeeded || context.IsCancelled()) {
        const auto failure = cs::error(cs::error_code::cancelled, "artifact upload stream was cancelled");
        terminal_outcome   = std::unexpected(failure);
      }
      if (audit_admitted) {
        const auto recorded = co_await blocking_invoke(
            cfg_.writer_executor_,
            [this, principal, audit_upload_id, terminal_outcome] {
              return record_upload_artifact_outcome(
                  principal, audit_upload_id ? std::optional<std::string_view>{*audit_upload_id} : std::nullopt,
                  terminal_outcome);
            },
            std::expected<void, cs::error>(
                std::unexpected(cs::error(cs::error_code::resource_exhausted, "serialized writer queue is saturated"))));
        static_cast<void>(recorded);
      }
      co_return;
    }

    auto finish = adapter_->begin_operation();
    if (!finish)
      co_return;
    reader.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
    if (completed)
      static_cast<void>(co_await completed->wait(std::stop_token{}));
  }

  /** @brief Commit an authenticated artifact upload through the durable service authority. */
  auto serve_get_artifact_upload() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept)
      co_return;
    ::grpc::ServerContext                                                         context;
    ::centurion::v1::GetArtifactUploadRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::GetArtifactUploadResponse> responder(&context);
    artifact_service_->RequestGetArtifactUpload(&context, &request, &responder, server_cq_.get(), server_cq_.get(),
                                                accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded)
      co_return;
    adapter_->spawn_rpc(serve_get_artifact_upload());
    ::centurion::v1::GetArtifactUploadResponse response;
    gate_outcome                               outcome;
    if (const auto* identity = authenticate(context); identity == nullptr)
      outcome = unauthenticated_outcome();
    else {
      const std::string principal = identity->principal_;
      const auto        scopes    = identity->scopes_;
      outcome = co_await blocking_invoke(cfg_.blocking_executor_, [this, &request, &response, principal, scopes] {
        auto result = dispatch_artifact<cs::rpc_operation::get_artifact_upload>(
            request, principal, scopes,
            [&request, principal](cs::artifact_service& service) { return service.get_artifact_upload(request, principal); });
        if (!result)
          return failure_outcome(result.error());
        response = std::move(*result);
        return success_outcome();
      });
    }
    auto finish = adapter_->begin_operation();
    if (!finish)
      co_return;
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Commit an authenticated artifact upload through the durable service authority. */
  auto serve_commit_artifact_upload() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept)
      co_return;
    ::grpc::ServerContext                                                            context;
    ::centurion::v1::CommitArtifactUploadRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::CommitArtifactUploadResponse> responder(&context);
    artifact_service_->RequestCommitArtifactUpload(&context, &request, &responder, server_cq_.get(), server_cq_.get(),
                                                   accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded)
      co_return;
    adapter_->spawn_rpc(serve_commit_artifact_upload());
    ::centurion::v1::CommitArtifactUploadResponse response;
    gate_outcome                                  outcome;
    if (const auto* identity = authenticate(context); identity == nullptr)
      outcome = unauthenticated_outcome();
    else {
      const std::string principal = identity->principal_;
      const auto        scopes    = identity->scopes_;
      // The ADR-0051 quiescence lease for this durable write, taken before the job is posted
      // and held in this coroutine frame across the dispatch, so the owning host's bounded
      // drain does not return while the commit is still running. Refused only once the host
      // has stopped accepting, and the refusal is taken before the shared dispatch boundary,
      // so it writes nothing at all -- not even the boundary's redacted audit record.
      auto quiescence = enter_write();
      if (!quiescence) {
        outcome = draining_outcome();
      } else {
        outcome = co_await blocking_invoke(
            cfg_.writer_executor_,
            [this, &request, &response, principal, scopes] {
              auto result = dispatch_artifact<cs::rpc_operation::commit_artifact_upload>(
                  request, principal, scopes, [&request, principal](cs::artifact_service& service) {
                    return service.commit_artifact_upload(request, principal);
                  });
              if (!result)
                return failure_outcome(result.error());
              response = std::move(*result);
              return success_outcome();
            },
            writer_saturated_outcome());
      }
    }
    auto finish = adapter_->begin_operation();
    if (!finish)
      co_return;
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  auto serve_abort_artifact_upload() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept)
      co_return;
    ::grpc::ServerContext                                                           context;
    ::centurion::v1::AbortArtifactUploadRequest                                     request;
    ::grpc::ServerAsyncResponseWriter<::centurion::v1::AbortArtifactUploadResponse> responder(&context);
    artifact_service_->RequestAbortArtifactUpload(&context, &request, &responder, server_cq_.get(), server_cq_.get(),
                                                  accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded)
      co_return;
    adapter_->spawn_rpc(serve_abort_artifact_upload());
    ::centurion::v1::AbortArtifactUploadResponse response;
    gate_outcome                                 outcome;
    if (const auto* identity = authenticate(context); identity == nullptr)
      outcome = unauthenticated_outcome();
    else {
      const std::string principal = identity->principal_;
      const auto        scopes    = identity->scopes_;
      // The ADR-0051 quiescence lease for this durable write, taken before the job is posted
      // and held in this coroutine frame across the dispatch, so the owning host's bounded
      // drain does not return while the commit is still running. Refused only once the host
      // has stopped accepting, and the refusal is taken before the shared dispatch boundary,
      // so it writes nothing at all -- not even the boundary's redacted audit record.
      auto quiescence = enter_write();
      if (!quiescence) {
        outcome = draining_outcome();
      } else {
        outcome = co_await blocking_invoke(
            cfg_.writer_executor_,
            [this, &request, &response, principal, scopes] {
              auto result = dispatch_artifact<cs::rpc_operation::abort_artifact_upload>(
                  request, principal, scopes, [&request, principal](cs::artifact_service& service) {
                    return service.abort_artifact_upload(request, principal);
                  });
              if (!result)
                return failure_outcome(result.error());
              response = std::move(*result);
              return success_outcome();
            },
            writer_saturated_outcome());
      }
    }
    auto finish = adapter_->begin_operation();
    if (!finish)
      co_return;
    responder.Finish(response, to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Download authenticated artifact bytes as a bounded TLS server stream. */
  auto serve_download_artifact() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept)
      co_return;
    ::grpc::ServerContext                                                context;
    ::centurion::v1::DownloadArtifactRequest                             request;
    ::grpc::ServerAsyncWriter<::centurion::v1::DownloadArtifactResponse> writer(&context);
    artifact_service_->RequestDownloadArtifact(&context, &request, &writer, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded)
      co_return;
    adapter_->spawn_rpc(serve_download_artifact());
    gate_outcome outcome;
    if (const auto* identity = authenticate(context); identity == nullptr)
      outcome = unauthenticated_outcome();
    else {
      const std::string principal = identity->principal_;
      const auto        scopes    = identity->scopes_;
      outcome                     = co_await relay_stream(
          writer, [this, request, principal, scopes](bounded_stream_bridge<::centurion::v1::DownloadArtifactResponse>& bridge) {
            auto result = dispatch_artifact<cs::rpc_operation::download_artifact>(
                request, principal, scopes, [&request, &bridge, principal](cs::artifact_service& service) {
                  auto last_safe_offset = request.offset();
                  return service.download_artifact(
                      request,
                      [&bridge, &last_safe_offset](const auto& frame) {
                        if (!bridge.push(frame)) {
                          bridge.close(failure_outcome(download_overflow_error(last_safe_offset)));
                          return false;
                        }
                        if (frame.has_chunk())
                          last_safe_offset = frame.chunk().offset() + frame.chunk().data().size();
                        return true;
                      },
                      bridge.stop_token(), principal);
                });
            if (!result)
              return failure_outcome(result.error());
            return success_outcome();
          });
    }
    auto finish = adapter_->begin_operation();
    if (!finish)
      co_return;
    writer.Finish(to_grpc_status(outcome), finish->tag());
    co_await finish->wait(std::stop_token{});
  }

  /** @brief Serve the authenticated bounded console-entry replay stream. */
  auto serve_watch_console() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept)
      co_return;
    ::grpc::ServerContext context;
    auto                  completed = adapter_->begin_operation();
    if (completed)
      context.AsyncNotifyWhenDone(completed->tag());
    ::centurion::v1::WatchConsoleRequest                             request;
    ::grpc::ServerAsyncWriter<::centurion::v1::WatchConsoleResponse> writer(&context);
    console_service_->RequestWatchConsole(&context, &request, &writer, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded)
      co_return;
    adapter_->spawn_rpc(serve_watch_console());
    gate_outcome                                                                  outcome;
    std::shared_ptr<bounded_stream_bridge<::centurion::v1::WatchConsoleResponse>> bridge;
    if (!completed)
      outcome = failure_outcome(cs::error(cs::error_code::resource_exhausted, "gRPC completion admission is saturated"));
    else if (const auto* identity = authenticate(context); identity == nullptr)
      outcome = unauthenticated_outcome();
    else {
      const std::string principal = identity->principal_;
      const auto        scopes    = identity->scopes_;
      bridge                      = std::make_shared<bounded_stream_bridge<::centurion::v1::WatchConsoleResponse>>(
          cfg_.snapshot_->limits_.subscriber_items_, cfg_.snapshot_->limits_.subscriber_bytes_);
      if (!adapter_->spawn_rpc(observe_stream_completion(std::move(*completed), bridge))) {
        bridge->cancel();
        bridge->complete_call();
      }
      outcome = co_await relay_stream(
          writer,
          [this, request, principal, scopes](bounded_stream_bridge<::centurion::v1::WatchConsoleResponse>& bridge) {
            auto result = local_watch_console(
                cfg_.database_path_, request, principal, scopes, [&bridge](const auto& event) { return bridge.push(event); },
                bridge.stop_token(), cfg_.console_engine_, cs::audit_transport::tls);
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

  /** @brief Serve the authenticated bounded model-catalog replay stream. */
  auto serve_watch_models() -> casync::task<void> {
    auto accept = adapter_->begin_operation();
    if (!accept)
      co_return;
    ::grpc::ServerContext context;
    auto                  completed = adapter_->begin_operation();
    if (completed)
      context.AsyncNotifyWhenDone(completed->tag());
    ::centurion::v1::WatchModelsRequest                             request;
    ::grpc::ServerAsyncWriter<::centurion::v1::WatchModelsResponse> writer(&context);
    console_service_->RequestWatchModels(&context, &request, &writer, server_cq_.get(), server_cq_.get(), accept->tag());
    if (co_await accept->wait(std::stop_token{}) != completion_outcome::succeeded)
      co_return;
    adapter_->spawn_rpc(serve_watch_models());
    gate_outcome                                                                 outcome;
    std::shared_ptr<bounded_stream_bridge<::centurion::v1::WatchModelsResponse>> bridge;
    if (!completed)
      outcome = failure_outcome(cs::error(cs::error_code::resource_exhausted, "gRPC completion admission is saturated"));
    else if (const auto* identity = authenticate(context); identity == nullptr)
      outcome = unauthenticated_outcome();
    else {
      const std::string principal = identity->principal_;
      const auto        scopes    = identity->scopes_;
      bridge                      = std::make_shared<bounded_stream_bridge<::centurion::v1::WatchModelsResponse>>(
          cfg_.snapshot_->limits_.subscriber_items_, cfg_.snapshot_->limits_.subscriber_bytes_);
      if (!adapter_->spawn_rpc(observe_stream_completion(std::move(*completed), bridge))) {
        bridge->cancel();
        bridge->complete_call();
      }
      outcome = co_await relay_stream(
          writer,
          [this, request, principal, scopes](bounded_stream_bridge<::centurion::v1::WatchModelsResponse>& bridge) {
            auto result = local_watch_models(
                cfg_.database_path_, request, principal, scopes, [&bridge](const auto& event) { return bridge.push(event); },
                bridge.stop_token(), cfg_.console_engine_, cs::audit_transport::tls);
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
      // gRPC treats a future deadline as a grace period and does not cancel an
      // idle call until that deadline expires. Cancel at this edge immediately;
      // the completion adapter below owns the configured cooperative drain
      // window for producers, terminal audit, and coroutine completion.
      server_->Shutdown(std::chrono::system_clock::now());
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
  // Both probes or neither (decision 1096), checked ahead of the default-off gate below so a
  // half-wired composition is diagnosed as the composition error it is rather than masked by a
  // disabled remote policy. An empty probe pair is the legitimate "no host lifecycle" composition
  // every embedded, test and CLI caller relies on, so emptiness cannot also be allowed to mean
  // "half-wired": the two are indistinguishable at runtime, and the difference between them is a
  // drain that waits and one that does not.
  // @see centurion::runtime::runtime_configuration::admission_probe_ for the joint contract.
  if (static_cast<bool>(configuration.admission_) != static_cast<bool>(configuration.quiescence_)) {
    return std::unexpected(std::string("tls listener requires both host lifecycle probes or neither"));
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
  if (configuration.console_engine_ == nullptr) {
    return std::unexpected(std::string("tls listener requires the daemon's shared console engine"));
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
  self->adapter_          = std::move(*adapter);
  self->service_          = std::make_unique<::centurion::v1::RunService::AsyncService>();
  self->console_service_  = std::make_unique<::centurion::v1::ConsoleService::AsyncService>();
  self->artifact_service_ = std::make_unique<::centurion::v1::ArtifactService::AsyncService>();

  int                   bound = 0;
  ::grpc::ServerBuilder builder;
  builder.AddListeningPort(self->bind_, credentials, &bound);
  builder.RegisterService(self->service_.get());
  builder.RegisterService(self->console_service_.get());
  builder.RegisterService(self->artifact_service_.get());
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

  // Arm every shipped TLS service operation on the I/O executor.
  raw->adapter_->spawn_rpc(raw->serve_start_run());
  raw->adapter_->spawn_rpc(raw->serve_get_run());
  raw->adapter_->spawn_rpc(raw->serve_list_run_executions());
  raw->adapter_->spawn_rpc(raw->serve_watch_run());
  raw->adapter_->spawn_rpc(raw->serve_get_artifact());
  raw->adapter_->spawn_rpc(raw->serve_list_artifacts());
  raw->adapter_->spawn_rpc(raw->serve_begin_artifact_upload());
  raw->adapter_->spawn_rpc(raw->serve_upload_artifact());
  raw->adapter_->spawn_rpc(raw->serve_get_artifact_upload());
  raw->adapter_->spawn_rpc(raw->serve_commit_artifact_upload());
  raw->adapter_->spawn_rpc(raw->serve_abort_artifact_upload());
  raw->adapter_->spawn_rpc(raw->serve_download_artifact());
  raw->adapter_->spawn_rpc(raw->serve_watch_console());
  raw->adapter_->spawn_rpc(raw->serve_watch_models());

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
