/**
 * @file
 * @brief Implements the authenticated loopback TCP listener and framing loop.
 *
 * The listener owns socket acceptance, connection limits, bearer-token authentication, bounded frames, cancellation,
 * and streaming writes before delegating decoded requests to `local_reference`.
 * @see tcp_listener.hpp
 * @see local_reference.hpp
 */
#include "tcp_listener.hpp"

#include "agent_service.hpp"
#include "artifact_readiness.hpp"
#include "artifact_service.hpp"
#include "console_service.hpp"
#include "interaction_service.hpp"
#include "rpc_audit.hpp"
#include "rpc_dispatch.hpp"
#include "rpc_semantics.hpp"
#include "run_service.hpp"
#include "workspace_readiness.hpp"
#include "workspace_service.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <centurion/v1/agent.pb.h>
#include <centurion/v1/artifact.pb.h>
#include <centurion/v1/common.pb.h>
#include <centurion/v1/console.pb.h>
#include <centurion/v1/health.pb.h>
#include <centurion/v1/interaction.pb.h>
#include <centurion/v1/run.pb.h>
#include <centurion/v1/workspace.pb.h>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <future>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <uv.h>
#include <vector>

import centurion.async;
import centurion.crypto;
import centurion.daemon.bounded_stream;
import centurion.notify;
import centurion.store;

// A frame is a five-byte header followed by a payload. Stable request tags
// select one additive service method; response tags are 1=message, 2=end, and
// 3=error. Every request payload begins with the 64-byte bearer token. Socket
// readiness and handle lifetime stay on the daemon's existing libuv loop;
// synchronous service/store calls run only on its bounded blocking executor.

namespace centurion::service {
namespace {

constexpr std::size_t  frame_header_size                  = 5;
constexpr std::size_t  token_prefix_size                  = 64;
constexpr std::uint8_t method_start_run                   = 1;
constexpr std::uint8_t method_get_run                     = 2;
constexpr std::uint8_t method_watch_run                   = 3;
constexpr std::uint8_t method_create_console              = 4;
constexpr std::uint8_t method_get_console                 = 5;
constexpr std::uint8_t method_list_consoles               = 6;
constexpr std::uint8_t method_close_console               = 7;
constexpr std::uint8_t method_check_health                = 8;
constexpr std::uint8_t method_submit_console              = 9;
constexpr std::uint8_t method_watch_console               = 10;
constexpr std::uint8_t method_command_catalog             = 11;
constexpr std::uint8_t method_refresh_models              = 12;
constexpr std::uint8_t method_prepare_run_follow          = 13;
constexpr std::uint8_t method_pause_run                   = 14;
constexpr std::uint8_t method_resume_run                  = 15;
constexpr std::uint8_t method_cancel_run                  = 16;
constexpr std::uint8_t method_list_interactions           = 17;
constexpr std::uint8_t method_answer_interaction          = 18;
constexpr std::uint8_t method_register_workspace          = 19;
constexpr std::uint8_t method_unregister_workspace        = 20;
constexpr std::uint8_t method_list_workspaces             = 21;
constexpr std::uint8_t method_show_workspace              = 22;
constexpr std::uint8_t method_select_workspace            = 23;
constexpr std::uint8_t method_list_models                 = 24;
constexpr std::uint8_t method_explain_model               = 25;
constexpr std::uint8_t method_get_console_model_selection = 26;
constexpr std::uint8_t method_select_console_model        = 27;
constexpr std::uint8_t method_watch_models                = 28;
constexpr std::uint8_t method_get_agent_turn              = 29;
// ArtifactService (ADR-0032) is wired onto the loopback transport contiguously
// after the existing block, in canonical `rpc_operation` order. The `centurion.v1`
// wire contract carries no method-byte numbering (gRPC dispatches by method name),
// and no client-side table assigns these bytes yet — the CLI's `tcp_ingress`
// method constants cover only the run/follow surface it drives — so this daemon
// enum is the sole authority for the loopback bytes. UploadArtifact is a unary
// per-chunk frame (see the routing note in `dispatch`), not a client stream.
constexpr std::uint8_t method_get_artifact           = 30;
constexpr std::uint8_t method_list_artifacts         = 31;
constexpr std::uint8_t method_download_artifact      = 32;
constexpr std::uint8_t method_begin_artifact_upload  = 33;
constexpr std::uint8_t method_upload_artifact        = 34;
constexpr std::uint8_t method_get_artifact_upload    = 35;
constexpr std::uint8_t method_commit_artifact_upload = 36;
constexpr std::uint8_t method_abort_artifact_upload  = 37;
// Run inspection (decision 1157), appended after the artifact block.
constexpr std::uint8_t     method_list_run_executions = 38;
constexpr std::uint8_t     frame_message              = 1;
constexpr std::uint8_t     frame_end                  = 2;
constexpr std::uint8_t     frame_error                = 3;
thread_local rpc_operation active_operation           = rpc_operation::check_health;

constexpr auto operation_for_method(std::uint8_t method) -> std::optional<rpc_operation> {
  switch (method) {
  case method_start_run:
    return rpc_operation::start_run;
  case method_get_run:
    return rpc_operation::get_run;
  case method_watch_run:
    return rpc_operation::watch_run;
  case method_create_console:
    return rpc_operation::create_console;
  case method_get_console:
    return rpc_operation::get_console;
  case method_list_consoles:
    return rpc_operation::list_consoles;
  case method_close_console:
    return rpc_operation::close_console;
  case method_check_health:
    return rpc_operation::check_health;
  case method_submit_console:
    return rpc_operation::submit_console;
  case method_watch_console:
    return rpc_operation::watch_console;
  case method_command_catalog:
    return rpc_operation::command_catalog;
  case method_refresh_models:
    return rpc_operation::refresh_models;
  case method_prepare_run_follow:
    return rpc_operation::prepare_run_follow;
  case method_pause_run:
    return rpc_operation::pause_run;
  case method_resume_run:
    return rpc_operation::resume_run;
  case method_cancel_run:
    return rpc_operation::cancel_run;
  case method_list_interactions:
    return rpc_operation::list_interactions;
  case method_answer_interaction:
    return rpc_operation::answer_interaction;
  case method_register_workspace:
    return rpc_operation::register_workspace;
  case method_unregister_workspace:
    return rpc_operation::unregister_workspace;
  case method_list_workspaces:
    return rpc_operation::list_workspaces;
  case method_show_workspace:
    return rpc_operation::show_workspace;
  case method_select_workspace:
    return rpc_operation::select_workspace;
  case method_list_models:
    return rpc_operation::list_models;
  case method_explain_model:
    return rpc_operation::explain_model;
  case method_get_console_model_selection:
    return rpc_operation::get_console_model_selection;
  case method_select_console_model:
    return rpc_operation::select_console_model;
  case method_watch_models:
    return rpc_operation::watch_models;
  case method_get_agent_turn:
    return rpc_operation::get_agent_turn;
  case method_get_artifact:
    return rpc_operation::get_artifact;
  case method_list_artifacts:
    return rpc_operation::list_artifacts;
  case method_download_artifact:
    return rpc_operation::download_artifact;
  case method_begin_artifact_upload:
    return rpc_operation::begin_artifact_upload;
  case method_upload_artifact:
    return rpc_operation::upload_artifact;
  case method_get_artifact_upload:
    return rpc_operation::get_artifact_upload;
  case method_commit_artifact_upload:
    return rpc_operation::commit_artifact_upload;
  case method_abort_artifact_upload:
    return rpc_operation::abort_artifact_upload;
  case method_list_run_executions:
    return rpc_operation::list_run_executions;
  default:
    return std::nullopt;
  }
}

// Every canonical `rpc_operation` must resolve to exactly one transport method
// byte, checked at compile time so a future-added operation left unrouted (the
// `default: nullopt` the artifact methods themselves lived under until this
// change) fails the build instead of silently returning "unknown method". This
// is the transport-routing counterpart to the positional binding uniqueness
// assertion in run_service_tests.cpp (task 5307): that one proves every
// enumerator has a canonical semantics row; this one proves every enumerator has
// a wire method. Exactly-once also rejects two operations aliased onto one byte.
//
// The bundle surface is the one deliberate exclusion, and it is stated as an
// explicit list rather than left outside a bound that stops at the last
// enumerator anyone remembered. A bound is not a decision: it silently absorbs
// every operation appended after it, so the exclusion and the oversight become
// indistinguishable. Naming the excluded operations makes removing one from this
// list — or adding a new one to it — a deliberate edit, and every enumerator
// outside the list must still route.
constexpr std::array unrouted_on_loopback{rpc_operation::start_bundle_run, rpc_operation::list_workflow_bundles};

constexpr auto is_unrouted_on_loopback(rpc_operation operation) -> bool {
  for (const auto excluded : unrouted_on_loopback)
    if (excluded == operation)
      return true;
  return false;
}

consteval auto every_operation_routes_to_one_method() -> bool {
  for (auto value = 0U; value < rpc_operation_count; ++value) {
    const auto  operation   = static_cast<rpc_operation>(value);
    std::size_t occurrences = 0U;
    for (auto method = 1U; method <= 255U; ++method)
      if (operation_for_method(static_cast<std::uint8_t>(method)) == operation)
        ++occurrences;
    if (occurrences != (is_unrouted_on_loopback(operation) ? 0U : 1U))
      return false;
  }
  return true;
}

static_assert(every_operation_routes_to_one_method(),
              "every rpc_operation outside the declared loopback exclusion list must map to exactly one method byte, and "
              "every excluded one to none");

// The probe-coverage half of the same invariant (task 5881). Routing an operation
// is not enough: the gate this listener composes per dispatch must also be able to
// *resolve* that operation's declared capability key, or the operation is refused
// for a structural reason no runtime test can tell apart from a correct
// fail-closed refusal.
//
// This listener composes all three sources — `console_service` answers its own
// keys, and it is constructed with `workspace_capability_probe` fronting
// `artifact_capability_probe` in one chain (see the composition in `dispatch`) —
// and the assertion above proves it routes every operation outside
// `unrouted_on_loopback`, so the routed set here is derived from that one
// exclusion list rather than restated as a second hand-kept roster that could go
// stale against it. Note what this therefore does *not* claim: the bundle probe
// is deliberately absent from the composed sources because the bundle surface is
// unrouted. That is a statement about which methods dispatch here, not about
// which runs this listener may read — bundle *ownership* on GetRun/WatchRun/
// FollowRun is enforced by the `bundle_repository` the dispatch composition
// attaches, and the two must not be conflated (ADR-0047).
consteval auto loopback_probe_resolves_every_routed_key() -> bool {
  std::array<rpc_operation, rpc_operation_count - unrouted_on_loopback.size()> routed{};
  std::size_t                                                                  next = 0U;
  for (auto value = 0U; value < rpc_operation_count; ++value) {
    const auto operation = static_cast<rpc_operation>(value);
    if (!is_unrouted_on_loopback(operation))
      routed[next++] = operation;
  }
  if (next != routed.size())
    return false;
  return capability_probe_covers(routed, capability_probe_source::console | capability_probe_source::workspace |
                                             capability_probe_source::artifact);
}

static_assert(loopback_probe_resolves_every_routed_key(),
              "the loopback listener must compose a probe that resolves every key its routed operations declare");

auto decode_length(const unsigned char* header) -> std::uint32_t {
  return (static_cast<std::uint32_t>(header[1]) << 24U) | (static_cast<std::uint32_t>(header[2]) << 16U) |
         (static_cast<std::uint32_t>(header[3]) << 8U) | static_cast<std::uint32_t>(header[4]);
}

auto encode_frame(std::uint8_t kind, std::string_view payload) -> std::string {
  std::string result(frame_header_size + payload.size(), '\0');
  result[0]       = static_cast<char>(kind);
  const auto size = static_cast<std::uint32_t>(payload.size());
  result[1]       = static_cast<char>((size >> 24U) & 0xFFU);
  result[2]       = static_cast<char>((size >> 16U) & 0xFFU);
  result[3]       = static_cast<char>((size >> 8U) & 0xFFU);
  result[4]       = static_cast<char>(size & 0xFFU);
  std::ranges::copy(payload, result.begin() + static_cast<std::ptrdiff_t>(frame_header_size));
  return result;
}

auto encode_error(const error& failure) -> std::string {
  std::string payload;
  if (!failure.detail().SerializeToString(&payload)) {
    return {};
  }
  return encode_frame(frame_error, payload);
}

auto encode_error(error_code code, std::string message) -> std::string {
  return encode_error(error(code, std::move(message)));
}

template <typename Message>
auto encode_message(const Message& message) -> std::string {
  if (auto valid = validate_rpc_response(active_operation, message); !valid) {
    return encode_error(valid.error());
  }
  std::string payload;
  if (!message.SerializeToString(&payload)) {
    return {};
  }
  return encode_frame(frame_message, payload);
}

template <typename Message>
auto encode_stream_message(const Message& message) -> std::optional<std::string> {
  if (!validate_rpc_response(active_operation, message)) {
    return std::nullopt;
  }
  std::string payload;
  if (!message.SerializeToString(&payload)) {
    return std::nullopt;
  }
  return encode_frame(frame_message, payload);
}

/** @brief Termination classification produced by the daemon's bounded stream adapter. */
using stream_error_code = ::centurion::daemon::stream_error_code;

// ADR-0032 and ADR-0034: when a server stream terminates on an exceeded bound it
// carries a *typed* last-safe durable cursor and discards no committed event. All
// three server streams share this one construction so the message-string form
// never becomes the de facto contract.
//
// The canonical status is selected from the `stream_error_code` discriminator,
// never from the message text or from the mere presence of overflow evidence:
//
//   - `resource_exhausted` (ADR-0032) is the *resumable* queue-ceiling case. The
//     rejected item did not fit alongside what was already queued, so a client
//     that reconnects from the last-safe cursor with an empty queue makes forward
//     progress. This is the guarantee clients retry on.
//   - `internal` (ADR-0034) is the *non-resumable* oversized-item case. The item
//     exceeds the serialization bound on its own, so every reconnect re-reads it
//     and terminates identically. Reporting it as `resource_exhausted` would send
//     a conforming client into an unbounded reconnect loop with zero forward
//     progress; `out_of_range` is equally wrong because it reads as a cursor or
//     pagination fault here and invites the same retry. `internal` states what is
//     true: a durable record cannot be serialized within the configured ceiling,
//     which is a deployment or item-authoring concern no client action resolves.
//
// The `StreamCursorDetail` payload is packed for both. Under `internal` it is
// inspection evidence for operators only and carries no reconnect semantics.
auto canonical_stream_status(stream_error_code code) -> error_code {
  return code == stream_error_code::item_too_large ? error_code::internal : error_code::resource_exhausted;
}

auto stream_overflow_error(rpc_operation operation, std::uint64_t last_safe_sequence, stream_error_code code) -> error {
  const auto status  = canonical_stream_status(code);
  const auto message = status == error_code::internal ? "stream item exceeds the serialization bound on its own"
                                                      : "stream item exceeds the serialization bound";
  ::centurion::v1::StreamCursorDetail cursor;
  cursor.set_stream(std::string(rpc_semantics(operation).name_));
  cursor.set_last_safe_sequence(last_safe_sequence);
  ::google::protobuf::Any detail;
  if (!detail.PackFrom(cursor))
    return error(status, message);
  return error(status, message, std::move(detail));
}

auto stream_offset_overflow_error(rpc_operation operation, std::uint64_t last_safe_offset, stream_error_code code) -> error {
  const auto status  = canonical_stream_status(code);
  const auto message = status == error_code::internal ? "stream item exceeds the serialization bound on its own"
                                                      : "stream item exceeds the serialization bound";
  ::centurion::v1::StreamCursorDetail cursor;
  cursor.set_stream(std::string(rpc_semantics(operation).name_));
  cursor.set_last_safe_offset(last_safe_offset);
  ::google::protobuf::Any detail;
  if (!detail.PackFrom(cursor))
    return error(status, message);
  return error(status, message, std::move(detail));
}

auto is_valid_token_format(std::string_view token) -> bool {
  if (token.size() != token_prefix_size) {
    return false;
  }
  return std::ranges::all_of(
      token, [](char character) { return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f'); });
}

auto authenticate_frame(std::string_view expected_token, std::string_view payload) -> std::expected<std::string_view, error> {
  if (payload.size() < token_prefix_size) {
    return std::unexpected(error(error_code::unauthenticated, "missing or truncated bearer token"));
  }
  if (!crypto::constant_time_equal(payload.substr(0, token_prefix_size), expected_token)) {
    return std::unexpected(error(error_code::unauthenticated, "invalid bearer token"));
  }
  return payload.substr(token_prefix_size);
}

template <typename Message>
auto parse_request(Message& request, std::string_view bytes, const rpc_call_context& context, bool validate_semantics = true)
    -> std::expected<void, error> {
  if (bytes.size() > rpc_semantics(active_operation).maximum_request_bytes_)
    return std::unexpected(error(error_code::resource_exhausted, "serialized request exceeds the operation limit"));
  if (!request.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())))
    return std::unexpected(error(error_code::invalid_argument, "malformed request payload"));
  if (!validate_semantics)
    return {};
  if (auto valid = validate_rpc_request(active_operation, request, context); !valid)
    return valid;
  // The table's declared idempotency class is enforced here, once, for every
  // method rather than re-derived per service.
  return validate_rpc_idempotency(active_operation, request);
}

} // namespace

struct tcp_listener::impl {
  struct connection;

  struct write_request {
    uv_write_t  request_{};
    std::string bytes_;
    connection* connection_{};
    bool        counted_stream_frame_{};
  };

  struct connection {
    uv_tcp_t                handle_{};
    impl*                   owner_{};
    std::vector<char>       input_;
    std::deque<std::string> pending_output_;
    std::deque<bool>        pending_output_counted_;
    std::stop_source        stop_;
    std::atomic_size_t      pending_stream_frames_{};
    std::size_t             stream_frames_seen_{}; // Test-only: counts stream frames offered to post_output on this connection.
    bool                    busy_{};
    bool                    writing_{};
    bool                    closing_{};
    bool                    handle_closed_{};

    explicit connection(impl* owner) : owner_(owner) {
      handle_.data = this;
    }
  };

  config                  configuration_;
  console_engine*         console_engine_{};
  uv_tcp_t                listener_{};
  std::uint16_t           port_{};
  bool                    loopback_only_{true};
  std::atomic_bool        stopping_{false};
  std::mutex              drain_mutex_;
  std::condition_variable drained_;
  // Loop-owned drain state. Per this class's documented threading contract,
  // `active_jobs_`, `connections_`, and `listener_closed_` are touched only on
  // the ADR-0002 I/O loop thread and are never read by a shutting-down thread.
  std::size_t                            active_jobs_{};
  std::list<std::unique_ptr<connection>> connections_;
  bool                                   listener_initialized_{};
  bool                                   listener_closed_{};
  // Published drain edges guarded by `drain_mutex_`: the loop thread evaluates
  // the loop-owned state above and latches the result here, and a waiting
  // thread's condition predicate reads only these. This is the sole
  // cross-thread channel for shutdown progress.
  bool listener_closed_published_{};
  bool drained_published_{};

  explicit impl(config configuration)
      : configuration_(std::move(configuration)), console_engine_(configuration_.console_engine_) {
    listener_.data = this;
  }

  static auto allocate(uv_handle_t* handle, std::size_t suggested, uv_buf_t* buffer) -> void {
    auto*      entry      = static_cast<connection*>(handle->data);
    const auto maximum    = frame_header_size + entry->owner_->configuration_.max_frame_bytes_;
    const auto remaining  = entry->input_.size() < maximum ? maximum - entry->input_.size() : 1U;
    const auto requested  = std::max<std::size_t>(suggested, 4096U);
    const auto allocation = std::min({requested, remaining, static_cast<std::size_t>(std::numeric_limits<unsigned int>::max())});
    auto*      bytes      = new char[allocation];
    *buffer               = uv_buf_init(bytes, static_cast<unsigned int>(allocation));
  }

  static auto on_read(uv_stream_t* stream, ssize_t count, const uv_buf_t* buffer) -> void {
    auto* entry = static_cast<connection*>(stream->data);
    if (count > 0) {
      const auto incoming = static_cast<std::size_t>(count);
      const auto maximum  = frame_header_size + entry->owner_->configuration_.max_frame_bytes_;
      if (entry->input_.size() > maximum || incoming > maximum - entry->input_.size()) {
        delete[] buffer->base;
        entry->owner_->queue_output(
            *entry, encode_error(error_code::resource_exhausted, "connection input buffer exceeds the maximum size"), true);
        return;
      }
      entry->input_.insert(entry->input_.end(), buffer->base, buffer->base + count);
    }
    delete[] buffer->base;
    if (count < 0) {
      entry->owner_->close_connection(*entry);
      return;
    }
    if (count > 0) {
      entry->owner_->consume(*entry);
    }
  }

  static auto on_connection_closed(uv_handle_t* handle) -> void {
    auto* entry           = static_cast<connection*>(handle->data);
    auto* owner           = entry->owner_;
    entry->handle_closed_ = true;
    if (!entry->busy_) {
      std::erase_if(owner->connections_, [entry](const auto& candidate) { return candidate.get() == entry; });
    }
    owner->notify_if_drained();
  }

  static auto on_listener_closed(uv_handle_t* handle) -> void {
    auto* owner             = static_cast<impl*>(handle->data);
    owner->listener_closed_ = true;
    owner->notify_if_drained();
  }

  static auto on_written(uv_write_t* request, int status) -> void {
    auto* write = reinterpret_cast<write_request*>(request);
    auto* entry = write->connection_;
    if (write->counted_stream_frame_) {
      entry->pending_stream_frames_.fetch_sub(1U, std::memory_order_acq_rel);
    }
    delete write;
    if (entry->closing_) {
      return;
    }
    entry->writing_ = false;
    if (status < 0) {
      entry->owner_->close_connection(*entry);
      return;
    }
    entry->owner_->start_write(*entry);
  }

  static auto on_accept(uv_stream_t* listener, int status) -> void {
    auto* owner = static_cast<impl*>(listener->data);
    if (status < 0 || owner->stopping_.load(std::memory_order_acquire)) {
      return;
    }
    auto entry = std::make_unique<connection>(owner);
    if (uv_tcp_init(listener->loop, std::addressof(entry->handle_)) != 0) {
      return;
    }
    entry->handle_.data = entry.get();
    if (uv_accept(listener, reinterpret_cast<uv_stream_t*>(std::addressof(entry->handle_))) != 0) {
      uv_close(reinterpret_cast<uv_handle_t*>(std::addressof(entry->handle_)),
               [](uv_handle_t* handle) { delete static_cast<connection*>(handle->data); });
      static_cast<void>(entry.release());
      return;
    }
    auto* raw = entry.get();
    owner->connections_.push_back(std::move(entry));
    if (uv_read_start(reinterpret_cast<uv_stream_t*>(std::addressof(raw->handle_)), allocate, on_read) != 0) {
      owner->close_connection(*raw);
    }
  }

  auto initialize_on_loop() -> std::expected<void, std::string> {
    auto* loop   = static_cast<uv_loop_t*>(configuration_.io_executor_->native_loop_handle());
    auto  status = uv_tcp_init(loop, std::addressof(listener_));
    if (status != 0) {
      return std::unexpected(std::string("loopback listener uv_tcp_init() failed: ") + uv_strerror(status));
    }
    listener_initialized_ = true;
    listener_.data        = this;
    sockaddr_in address{};
    uv_ip4_addr(configuration_.bind_all_interfaces_ ? "0.0.0.0" : "127.0.0.1", configuration_.port_, &address);
    status = uv_tcp_bind(std::addressof(listener_), reinterpret_cast<const sockaddr*>(std::addressof(address)), 0);
    if (status == 0) {
      status = uv_listen(reinterpret_cast<uv_stream_t*>(std::addressof(listener_)), SOMAXCONN, on_accept);
    }
    if (status != 0) {
      uv_close(reinterpret_cast<uv_handle_t*>(std::addressof(listener_)), on_listener_closed);
      return std::unexpected(std::string("loopback listener bind/listen failed: ") + uv_strerror(status));
    }
    sockaddr_storage bound{};
    int              length = sizeof(bound);
    status = uv_tcp_getsockname(std::addressof(listener_), reinterpret_cast<sockaddr*>(std::addressof(bound)), &length);
    if (status != 0) {
      uv_close(reinterpret_cast<uv_handle_t*>(std::addressof(listener_)), on_listener_closed);
      return std::unexpected(std::string("loopback listener getsockname() failed: ") + uv_strerror(status));
    }
    const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(std::addressof(bound));
    port_            = ntohs(ipv4->sin_port);
    loopback_only_   = ipv4->sin_addr.s_addr == htonl(INADDR_LOOPBACK);
    return {};
  }

  auto consume(connection& entry) -> void {
    if (entry.busy_ || entry.closing_) {
      return;
    }
    if (entry.input_.size() < frame_header_size) {
      return;
    }
    const auto length = decode_length(reinterpret_cast<const unsigned char*>(entry.input_.data()));
    if (length > configuration_.max_frame_bytes_) {
      queue_output(entry, encode_error(error_code::resource_exhausted, "frame exceeds the maximum accepted size"), true);
      return;
    }
    const auto total = frame_header_size + static_cast<std::size_t>(length);
    if (entry.input_.size() < total) {
      return;
    }
    const auto  method = static_cast<std::uint8_t>(entry.input_[0]);
    std::string payload(entry.input_.begin() + static_cast<std::ptrdiff_t>(frame_header_size),
                        entry.input_.begin() + static_cast<std::ptrdiff_t>(total));
    entry.input_.erase(entry.input_.begin(), entry.input_.begin() + static_cast<std::ptrdiff_t>(total));
    auto authenticated = authenticate_frame(configuration_.expected_token_, payload);
    if (!authenticated) {
      queue_output(entry, encode_error(authenticated.error()), true);
      return;
    }
    std::string request(*authenticated);
    const auto  operation = operation_for_method(method);
    if (!operation) {
      queue_output(entry, encode_error(error_code::invalid_argument, "unknown loopback method"), true);
      return;
    }
    if (request.size() > rpc_semantics(*operation).maximum_request_bytes_) {
      queue_output(entry, encode_error(error_code::resource_exhausted, "serialized request exceeds the operation limit"), true);
      return;
    }
    // Executor routing is derived from the canonical table rather than a parallel
    // hand-maintained method list: `mutating_` is the single authority for whether
    // a call may reach the serialized writer queue.
    const auto mutating = rpc_semantics(*operation).mutating_;
    // The ADR-0051 quiescence lease, on exactly the arms the same `mutating_` bit
    // already routes to the writer queue. Deriving the gated set from the canonical
    // table rather than listing method bytes is what makes it unmissable: the
    // consteval `every_operation_routes_to_one_method` above proves every
    // `rpc_operation` outside the declared loopback exclusion maps to exactly one
    // byte, so any operation whose semantics row says `mutating_` is gated here by
    // construction — including a mutation added after this line was written, and
    // including `PauseRun` (14), `ResumeRun` (15) and `AnswerInteraction` (18),
    // which no other transport serves.
    //
    // Taken here, on the loop thread, *before* the work is posted, and moved into
    // the posted job so it is released only when that job is destroyed. A
    // quiescence lease is a wait rather than a decision, so it need only strictly
    // enclose the durable write; enclosing the queue wait as well is conservative
    // in the safe direction — the host's bounded drain waits slightly longer than
    // it must and never less. (The admission lease is the decision, and is taken
    // instead at the durable boundary inside `run_service`, which this transport
    // reaches by forwarding `configuration_.admission_` into the service it builds
    // per dispatch.)
    //
    // The refusal is positioned before `entry.busy_`, before the read watcher is
    // stopped and before any job is admitted, so a refused call touches no
    // repository, opens no store connection and writes no ledger, audit or event
    // row: ADR-0048 forbids a *durable* refusal under an identity that may already
    // have committed, and a retryable `unavailable` written nowhere is what a
    // caller resolves against the next host by replaying the same identity.
    quiescence_lease quiescence;
    if (mutating && configuration_.quiescence_) {
      quiescence = configuration_.quiescence_();
      if (!quiescence) {
        queue_output(entry, encode_error(error_code::unavailable, "host is draining and is not accepting new durable writes"),
                     false);
        return;
      }
    }
    entry.busy_ = true;
    // A live WatchRun must keep its loop-owned read watcher active while the
    // blocking follower waits, so EOF/reset cancels it without a helper
    // thread. Unary calls pause reads until their completion returns.
    if (method != method_watch_run && method != method_watch_console && method != method_watch_models) {
      uv_read_stop(reinterpret_cast<uv_stream_t*>(std::addressof(entry.handle_)));
    }
    ++active_jobs_;
    auto*      executor    = mutating ? static_cast<async::executor*>(configuration_.writer_executor_)
                                      : static_cast<async::executor*>(configuration_.blocking_executor_);
    const auto admitted_at = std::chrono::steady_clock::now();
    const auto admitted    = executor->try_post(
        [this, entry_ptr = std::addressof(entry), method, request = std::move(request), admitted_at,
         quiescence = std::move(quiescence)]() mutable { dispatch(*entry_ptr, method, std::move(request), admitted_at); });
    if (admitted != async::schedule_status::accepted) {
      --active_jobs_;
      entry.busy_ = false;
      queue_output(entry, encode_error(error_code::internal, "loopback service admission saturated"), true);
    }
  }

  auto dispatch(connection& entry, std::uint8_t method, std::string request_bytes,
                std::chrono::steady_clock::time_point admitted_at) -> void {
    std::vector<std::string> output;
    bool                     close_after = false;
    active_operation                     = *operation_for_method(method);
    // The loopback frame header carries no caller deadline, so the transport
    // requests the deadline its operation class declares. Without this a
    // `stream_cursor` operation would silently inherit the 30s unary default
    // instead of its declared 24h maximum.
    const rpc_call_context call_context{.started_at_         = admitted_at,
                                        .requested_deadline_ = rpc_transport_deadline(active_operation),
                                        .stop_               = entry.stop_.get_token()};
    const bool shared_run_dispatch = method == method_start_run || method == method_get_run || method == method_watch_run ||
                                     method == method_list_run_executions;
    if (auto valid = validate_rpc_call(active_operation, call_context); !valid && !shared_run_dispatch) {
      output.push_back(encode_error(valid.error()));
      close_after = true;
    }
    // Production dispatch mints its connection from the edge-injected factory; the
    // path fallback serves only direct service tests that construct no factory.
    const auto factory  = configuration_.database_factory_.get<store::database_connection_factory>();
    auto       database = [&]() -> std::expected<store::database, store::error> {
      if (configuration_.database_factory_) {
        if (!factory)
          return std::unexpected(store::error(store::error_code::invalid_configuration, "loopback store factory is unavailable"));
        return factory->open();
      }
      return store::database::open(store::options{.path_ = configuration_.database_path_, .create_ = false});
    }();
    if (!output.empty()) {
      // A queued call cancelled or expired before dispatch never reaches a repository mutation.
    } else if (!database) {
      output.push_back(encode_error(error_code::internal, std::string(database.error().message())));
      close_after = true;
    } else {
      auto*             notifier = configuration_.notifier_;
      store::event_hook hook;
      if (notifier != nullptr) {
        hook = [notifier](std::string_view run_id, std::uint64_t sequence) { notifier->publish(run_id, sequence); };
      }
      store::workflow_repository    repository(*database, std::move(hook));
      store::console_repository     console_repository(*database);
      store::run_control_repository control_repository(
          *database, notifier == nullptr ? store::event_hook{}
                                         : store::event_hook{[notifier](std::string_view run_id, std::uint64_t sequence) {
                                             notifier->publish(run_id, sequence);
                                           }});
      store::interaction_repository interaction_repository(
          *database, notifier == nullptr ? store::event_hook{}
                                         : store::event_hook{[notifier](std::string_view run_id, std::uint64_t sequence) {
                                             notifier->publish(run_id, sequence);
                                           }});
      store::workspace_repository   workspace_repository(*database);
      store::agent_turn_repository  turn_repository(*database);
      store::tool_call_repository   tool_repository(*database);
      store::rpc_request_repository request_repository(*database);
      store::rpc_audit_repository   audit_repository(*database);
      // The bundle surface itself (StartBundleRun / ListWorkflowBundles) is not
      // routed on this transport, but that is a routing fact and not an
      // authorization one: a run this listener never could have admitted is
      // still readable through the GetRun / WatchRun / FollowRun trio it does
      // serve, against the same database the owner-only Unix listener admits
      // into. authorize_run_lineage fails open when `_bundle_repository` is
      // null — a bundle-admitted run carries no console link by schema fence,
      // so console lineage cannot gate it — so the ownership check is armed
      // here for exactly the read surface this listener exposes.
      store::bundle_repository bundle_repository(*database);
      run_service              service(
          repository, {}, notifier, configuration_.poll_interval_, &console_repository, &control_repository,
          [signal = configuration_.control_signal_](std::string_view run_id, run_control_action action) {
            if (signal)
              signal(run_id, action != run_control_action::resume, action == run_control_action::cancel);
          },
          configuration_.run_policy_snapshot_, configuration_.run_budget_snapshot_, &bundle_repository,
          // The ADR-0050 admission lease, taken by `run_service` itself rather than
          // at the frame edge. Admission is a *decision* — refusing one is how a
          // submission is kept out — so it must be taken at the durable boundary,
          // under the transaction that moves the run's lifecycle state, not at a
          // position that merely encloses it. Forwarding the probe is therefore the
          // whole of this transport's admission wiring, exactly as the owner-only
          // Unix listener forwards it into `local_start_run` (ADR-0051, "safety is
          // positional, not purity").
          configuration_.admission_);
      interaction_service interactions(interaction_repository, console_repository);
      workspace_service   workspaces(workspace_repository, request_repository);
      agent_service       agents(turn_repository, tool_repository, repository);
      // Advertise the artifact-transfer capabilities' readiness through the same
      // capability probe the dispatch gate consults; the confined roots mirror the
      // startup layout (parent of the database / "artifacts").
      const auto artifact_root = std::filesystem::path(configuration_.database_path_).parent_path() / "artifacts";
      // The authenticated caller identity for this dispatch. It is derived here,
      // ahead of the capability probe, because the probe's authorization axis
      // consumes it (task 5854 corrected the earlier ordering, where a comment
      // claimed the principal was already in scope while the binding sat ~12
      // lines below the probe it was supposed to feed).
      //
      // Every frame reaching this point already passed `authenticate_frame`, so
      // the principal is the one-way SHA-256 mapping of the *validated* shared
      // token. That means it is identical for every authenticated caller of this
      // listener — see the authorization-axis note in workspace_readiness.hpp.
      const auto principal = loopback_token_principal(configuration_.expected_token_);
      // The workspace probe fronts the artifact probe in one fail-closed chain.
      // Its operational axis is evaluated against *this* dispatch's connection —
      // the repositories above — and only if a workspace key is actually asked
      // for, so a gated call that names another capability pays nothing and a
      // health call pays exactly one evaluation.
      //
      // The authorization axis is the caller below: this listener's transport is
      // fixed (`capability_transport::loopback`, a same-host owner surface per
      // ADR-0003/ADR-0004) and its principal is the one just derived. The probe
      // owns a copy of both, so it is scoped to this dispatch exactly as the
      // memoized readiness is.
      store::tool_registry_repository tool_registry(*database);
      auto                            capabilities = workspace_capability_probe(
          {.tools_enabled_ = configuration_.workspace_tools_enabled_},
          {.principal_ = principal, .transport_ = capability_transport::loopback},
          [&workspace_repository, &tool_registry] {
            return evaluate_workspace_runtime_readiness(workspace_repository, tool_registry);
          },
          artifact_capability_probe(artifact_root / "staging", artifact_root / "published"));
      console_service consoles(*console_engine_, std::move(capabilities));
      // The artifact service is obtained per connection over the same fresh SQLite
      // handle as the other services, with the confined roots that back both the
      // capability probe above and the daemon's startup layout. Its handlers keep
      // their own ADR-0032 console-lineage authorization, confinement, and atomic
      // publication — the transport only frames requests and streams responses.
      store::artifact_repository artifact_repository(*database);
      artifact_service artifacts(artifact_repository, console_repository, artifact_root / "staging", artifact_root / "published",
                                 configuration_.artifact_chunk_bytes_, configuration_.artifact_total_bytes_);
      rpc_audit_recorder     audit(audit_repository);
      const rpc_gate_context gate{
          .call_             = call_context,
          .principal_        = principal,
          .capability_probe_ = [&consoles](std::string_view key) { return consoles.advertised_capability(key); },
          .audit_recorder_   = &audit,
          .audit_transport_  = audit_transport::loopback};
      // The table's declared capability key is bound to the advertised health
      // surface before any operation reaches a repository. Operations declaring an
      // empty capability are the baseline run/health surface and stay ungated.
      // WatchRun and GetRun declare no capability key but are not ungated:
      // run_service authorizes each per run against console lineage, including
      // when the request names no console (WatchRun task 5301, GetRun task 5319
      // closing the same asymmetry per decision 820 / ADR-0032).
      const auto capability = authorize_rpc_capability(
          active_operation, [&consoles](std::string_view key) { return consoles.advertised_capability(key); });
      if (!capability) {
        output.push_back(encode_error(capability.error()));
      } else if (method == method_start_run) {
        start_run_request request;
        if (auto parsed = parse_request(request, request_bytes, call_context, false); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = dispatch_start_run(service, request, gate); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_get_run) {
        get_run_request request;
        if (auto parsed = parse_request(request, request_bytes, call_context, false); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = dispatch_get_run(service, request, gate); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_list_run_executions) {
        list_run_executions_request request;
        if (auto parsed = parse_request(request, request_bytes, call_context, false); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = dispatch_list_run_executions(service, request, gate); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_watch_run) {
        watch_run_request request;
        if (auto parsed = parse_request(request, request_bytes, call_context, false); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (request.replay_only()) {
          if (auto result = dispatch_watch_run(service, request, gate); !result) {
            output.push_back(encode_error(result.error()));
          } else {
            auto cursor               = request.after_sequence();
            bool serialization_failed = false;
            for (const auto& response : *result) {
              auto encoded = encode_stream_message(response);
              if (!encoded) {
                // Already-buffered events are retained; only the trailing end frame
                // is replaced by the canonical typed-cursor termination.
                output.push_back(
                    encode_error(stream_overflow_error(rpc_operation::watch_run, cursor, stream_error_code::item_too_large)));
                serialization_failed = true;
                break;
              }
              output.push_back(std::move(*encoded));
              cursor = response.event().sequence();
            }
            if (!serialization_failed) {
              output.push_back(encode_frame(frame_end, {}));
            }
            const auto terminal = serialization_failed
                                      ? std::expected<void, error>(std::unexpected(stream_overflow_error(
                                            rpc_operation::watch_run, cursor, stream_error_code::item_too_large)))
                                      : std::expected<void, error>{};
            if (auto recorded = record_watch_run_outcome(gate, terminal); !recorded) {
              output.push_back(encode_error(recorded.error()));
              close_after = true;
            }
            // Align the replay-only overflow disposition with WatchConsole (:860)
            // and WatchModels (:979), whose `close_after = !replay_only ||
            // serialization_failed` reduces to exactly this on the replay-only
            // branch: a clean replay leaves the connection open for reuse, while an
            // overflow termination closes it. Previously this branch never touched
            // `close_after`, so an overflowed replay-only WatchRun left the
            // connection open — the lone asymmetry among the three streams.
            close_after = serialization_failed;
          }
        } else {
          auto       accepted_cursor      = request.after_sequence();
          bool       serialization_failed = false;
          const auto sink                 = [this, entry_ptr = std::addressof(entry), &accepted_cursor,
                                             &serialization_failed](const watch_run_response& response) {
            auto encoded = encode_stream_message(response);
            if (!encoded) {
              serialization_failed = true;
              return false;
            }
            if (!post_output(*entry_ptr, std::move(*encoded), false)) {
              return false;
            }
            accepted_cursor = response.event().sequence();
            return true;
          };
          auto       result   = dispatch_follow_run(service, request, sink, entry.stop_.get_token(), gate);
          const auto terminal = !result.outcome_
                                    ? std::expected<void, error>(std::unexpected(
                                          serialization_failed ? stream_overflow_error(rpc_operation::watch_run, accepted_cursor,
                                                                                       stream_error_code::item_too_large)
                                                               : result.outcome_.error()))
                                    : std::expected<void, error>{};
          const auto recorded = result.admitted_ ? record_watch_run_outcome(gate, terminal) : std::expected<void, error>{};
          if (!recorded) {
            output.push_back(encode_error(recorded.error()));
          } else if (!result.outcome_) {
            if (!entry.stop_.stop_requested() || result.outcome_.error().code() == error_code::resource_exhausted) {
              output.push_back(serialization_failed
                                   ? encode_error(stream_overflow_error(rpc_operation::watch_run, accepted_cursor,
                                                                        stream_error_code::item_too_large))
                                   : encode_error(result.outcome_.error()));
            }
          } else if (result.admitted_ && !entry.stop_.stop_requested()) {
            output.push_back(encode_frame(frame_end, {}));
          }
          close_after = true;
        }
      } else if (method == method_prepare_run_follow) {
        prepare_run_follow_request request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = service.prepare_run_follow(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_pause_run) {
        pause_run_request request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = service.pause_run(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_resume_run) {
        resume_run_request request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = service.resume_run(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_cancel_run) {
        cancel_run_request request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = service.cancel_run(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_list_interactions) {
        list_interactions_request request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = interactions.list(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_answer_interaction) {
        answer_interaction_request request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = interactions.answer(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_register_workspace) {
        ::centurion::v1::RegisterWorkspaceRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = workspaces.register_workspace(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_unregister_workspace) {
        ::centurion::v1::UnregisterWorkspaceRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = workspaces.unregister_workspace(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_list_workspaces) {
        ::centurion::v1::ListWorkspacesRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = workspaces.list_workspaces(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_show_workspace) {
        ::centurion::v1::ShowWorkspaceRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = workspaces.show_workspace(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_select_workspace) {
        ::centurion::v1::SelectWorkspaceRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = workspaces.select_workspace(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_create_console) {
        ::centurion::v1::CreateConsoleSessionRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = consoles.create(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_get_console) {
        ::centurion::v1::GetConsoleSessionRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = consoles.get(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_list_consoles) {
        ::centurion::v1::ListConsoleSessionsRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = consoles.list(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_close_console) {
        ::centurion::v1::CloseConsoleSessionRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = consoles.close(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_submit_console) {
        ::centurion::v1::SubmitConsoleInputRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = consoles.submit(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_watch_console) {
        ::centurion::v1::WatchConsoleRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else {
          auto       accepted_cursor      = request.after_sequence();
          bool       serialization_failed = false;
          const auto sink                 = [this, entry_ptr = std::addressof(entry), &accepted_cursor,
                                             &serialization_failed](const ::centurion::v1::WatchConsoleResponse& response) {
            // `encode_stream_message` returns nullopt on overflow. The previous
            // `encode_message` form emitted a mid-stream error frame and reported
            // success, leaving the stream running past its own termination.
            auto encoded = encode_stream_message(response);
            if (!encoded) {
              serialization_failed = true;
              return false;
            }
            if (!post_output(*entry_ptr, std::move(*encoded), false)) {
              return false;
            }
            accepted_cursor = response.entry().sequence();
            return true;
          };
          if (auto result = consoles.watch(request, principal, sink, entry.stop_.get_token()); !result) {
            if (!entry.stop_.stop_requested() || result.error().code() == error_code::resource_exhausted) {
              output.push_back(serialization_failed
                                   ? encode_error(stream_overflow_error(rpc_operation::watch_console, accepted_cursor,
                                                                        stream_error_code::item_too_large))
                                   : encode_error(result.error()));
            }
          } else if (serialization_failed) {
            output.push_back(encode_error(
                stream_overflow_error(rpc_operation::watch_console, accepted_cursor, stream_error_code::item_too_large)));
          } else if (!entry.stop_.stop_requested()) {
            output.push_back(encode_frame(frame_end, {}));
          }
          close_after = !request.replay_only() || serialization_failed;
        }
      } else if (method == method_check_health) {
        ::centurion::v1::CheckRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (!request.service().empty() && request.service() != "centurion.v1.ConsoleService" &&
                   request.service() != "centurion.v1.AgentService" && request.service() != "centurion.v1.InteractionService" &&
                   request.service() != "centurion.v1.WorkspaceService") {
          output.push_back(encode_error(error_code::not_found, "service does not exist"));
        } else {
          output.push_back(encode_message(consoles.health()));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_get_agent_turn) {
        ::centurion::v1::GetAgentTurnRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = agents.get(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_command_catalog) {
        ::centurion::v1::GetConsoleCommandCatalogRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = consoles.command_catalog(request); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_refresh_models) {
        ::centurion::v1::RefreshModelsRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = consoles.refresh_models(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_list_models) {
        ::centurion::v1::ListModelsRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = consoles.list_models(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_explain_model) {
        ::centurion::v1::ExplainModelRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = consoles.explain_model(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_get_console_model_selection) {
        ::centurion::v1::GetConsoleModelSelectionRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = consoles.current_model_selection(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_select_console_model) {
        ::centurion::v1::SelectConsoleModelRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = consoles.select_model(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_watch_models) {
        ::centurion::v1::WatchModelsRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else {
          auto       accepted_cursor      = request.after_revision();
          bool       serialization_failed = false;
          const auto sink                 = [this, entry_ptr = std::addressof(entry), &accepted_cursor,
                                             &serialization_failed](const ::centurion::v1::WatchModelsResponse& response) {
            // Previously an overflow stopped the stream silently: no error frame and
            // no resume cursor. It now terminates canonically like the other streams.
            auto encoded = encode_stream_message(response);
            if (!encoded) {
              serialization_failed = true;
              return false;
            }
            if (!post_output(*entry_ptr, std::move(*encoded), false)) {
              return false;
            }
            accepted_cursor = response.revision().sequence();
            return true;
          };
          if (auto result = consoles.watch_models(request, principal, sink, entry.stop_.get_token()); !result) {
            if (!entry.stop_.stop_requested() || result.error().code() == error_code::resource_exhausted) {
              output.push_back(serialization_failed
                                   ? encode_error(stream_overflow_error(rpc_operation::watch_models, accepted_cursor,
                                                                        stream_error_code::item_too_large))
                                   : encode_error(result.error()));
            }
          } else if (serialization_failed) {
            output.push_back(encode_error(
                stream_overflow_error(rpc_operation::watch_models, accepted_cursor, stream_error_code::item_too_large)));
          } else if (!entry.stop_.stop_requested()) {
            output.push_back(encode_frame(frame_end, {}));
          }
          close_after = !request.replay_only() || serialization_failed;
        }
      } else if (method == method_get_artifact) {
        ::centurion::v1::GetArtifactRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = artifacts.get_artifact(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_list_artifacts) {
        ::centurion::v1::ListArtifactsRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = artifacts.list_artifacts(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_download_artifact) {
        // Server-streaming, modeled on the live WatchRun/WatchConsole path: each
        // bounded frame is posted straight to the socket through `post_output`, and
        // the terminal boundary is the canonical typed-cursor overflow error or a
        // clean `frame_end`. The last-safe cursor for a download is the byte offset
        // just past the last frame the client accepted, which is exactly the aligned
        // offset a reconnecting client resumes from.
        ::centurion::v1::DownloadArtifactRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else {
          auto       accepted_offset      = request.offset();
          bool       serialization_failed = false;
          const auto sink                 = [this, entry_ptr = std::addressof(entry), &accepted_offset,
                                             &serialization_failed](const ::centurion::v1::DownloadArtifactResponse& response) {
            auto encoded = encode_stream_message(response);
            if (!encoded) {
              serialization_failed = true;
              return false;
            }
            if (!post_output(*entry_ptr, std::move(*encoded), false)) {
              return false;
            }
            if (response.has_chunk())
              accepted_offset = response.chunk().offset() + response.chunk().data().size();
            return true;
          };
          if (auto result = artifacts.download_artifact(request, sink, entry.stop_.get_token(), principal); !result) {
            if (!entry.stop_.stop_requested() || result.error().code() == error_code::resource_exhausted) {
              output.push_back(encode_error(serialization_failed
                                                ? stream_offset_overflow_error(rpc_operation::download_artifact, accepted_offset,
                                                                               stream_error_code::item_too_large)
                                            : result.error().code() == error_code::resource_exhausted
                                                ? stream_offset_overflow_error(rpc_operation::download_artifact, accepted_offset,
                                                                               stream_error_code::resource_exhausted)
                                                : result.error()));
            }
          } else if (serialization_failed) {
            output.push_back(encode_error(stream_offset_overflow_error(rpc_operation::download_artifact, accepted_offset,
                                                                       stream_error_code::item_too_large)));
          } else if (!entry.stop_.stop_requested()) {
            output.push_back(encode_frame(frame_end, {}));
          }
          close_after = true;
        }
      } else if (method == method_begin_artifact_upload) {
        ::centurion::v1::BeginArtifactUploadRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = artifacts.begin_artifact_upload(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_upload_artifact) {
        // UploadArtifact is a *unary per-chunk* frame over loopback, not a client
        // stream. The service API accepts one generation-fenced exact-offset chunk
        // per call and returns the flushed durable offset, so a client streams a
        // body by sending sequential UploadArtifact frames on one connection — the
        // existing consume/dispatch loop already re-reads the next frame after a
        // non-close unary completion (ADR-0032 realizes exactly-once by the durable
        // committed offset, not by a per-chunk transport frame). No new
        // client-streaming framing layer is introduced.
        ::centurion::v1::UploadArtifactRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = artifacts.upload_artifact(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_get_artifact_upload) {
        ::centurion::v1::GetArtifactUploadRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = artifacts.get_artifact_upload(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_commit_artifact_upload) {
        ::centurion::v1::CommitArtifactUploadRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = artifacts.commit_artifact_upload(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else if (method == method_abort_artifact_upload) {
        ::centurion::v1::AbortArtifactUploadRequest request;
        if (auto parsed = parse_request(request, request_bytes, call_context); !parsed) {
          output.push_back(encode_error(parsed.error()));
        } else if (auto result = artifacts.abort_artifact_upload(request, principal); !result) {
          output.push_back(encode_error(result.error()));
        } else {
          output.push_back(encode_message(*result));
          output.push_back(encode_frame(frame_end, {}));
        }
      } else {
        output.push_back(encode_error(error_code::invalid_argument, "unknown method tag"));
        close_after = true;
      }
    }
    // The post-dispatch boundary is a *unary* contract: a unary response may be
    // replaced wholesale by a deadline/cancellation error because nothing has been
    // written yet. A `stream_cursor` operation is exempt — its frames were either
    // already posted to the socket (live) or accumulated in `output` (replay-only),
    // and discarding them would destroy committed domain events, which ADR-0032
    // forbids.
    //
    // The declared `maximum_deadline_` a stream requests via `rpc_transport_deadline`
    // is an *admission* bound: it is checked once, above, by the initial
    // `validate_rpc_call`, so a stream that is already past its horizon at dispatch
    // is refused. It is deliberately NOT re-validated against `call_context` during
    // production — the per-connection sinks capture only a cursor and the
    // serialization flag, and the producers receive a stop token, not the context.
    // A live stream's production lifetime is therefore bounded by caller
    // cancellation (the stop token) and, for the streams migrated onto the bounded
    // replay adapter (WatchConsole, and WatchRun when a notifier is attached), by
    // that adapter's own effectively-unbounded horizon (`console_watch_horizon` /
    // `run_watch_horizon`), which terminates with `deadline_exceeded` if ever
    // reached. The un-migrated poll paths (WatchModels, and WatchRun without a
    // notifier) impose no server-side production deadline beyond cancellation. In
    // no case is the 24h transport maximum the enforced production cap; treating it
    // as an admission bound is the honest description.
    if (!rpc_semantics(active_operation).mutating_ && !rpc_streams(active_operation) && !entry.stop_.stop_requested()) {
      if (auto final_boundary = validate_rpc_call(active_operation, call_context); !final_boundary) {
        output      = {encode_error(final_boundary.error())};
        close_after = true;
      }
    }
    auto completion = [this, entry_ptr = std::addressof(entry), output = std::move(output), close_after]() mutable {
      --active_jobs_;
      entry_ptr->busy_ = false;
      if (!entry_ptr->closing_) {
        for (auto& frame : output) {
          queue_output(*entry_ptr, std::move(frame), false);
        }
        if (close_after) {
          entry_ptr->stop_.request_stop();
        } else {
          uv_read_start(reinterpret_cast<uv_stream_t*>(std::addressof(entry_ptr->handle_)), allocate, on_read);
          consume(*entry_ptr);
        }
      } else if (entry_ptr->handle_closed_) {
        std::erase_if(connections_, [entry_ptr](const auto& candidate) { return candidate.get() == entry_ptr; });
      }
      notify_if_drained();
    };
    configuration_.io_executor_->post(std::move(completion));
  }

  auto post_output(connection& entry, std::string bytes, bool close_after) -> bool {
    // Test-only deterministic backpressure. A stream's committed-event-loss
    // regression (ADR-0032) only reproduces when a specific stream frame is
    // refused; forcing that refusal by frame ordinal replaces the socket-buffer
    // timing coincidence the loss test previously relied on with an observable
    // gate, so the refuse-then-resume path is exercised on every run rather than
    // probabilistically. Unset in production, this branch never fires.
    ++entry.stream_frames_seen_;
    if (configuration_.stream_output_refuse_nth_frame_ != 0U &&
        entry.stream_frames_seen_ == configuration_.stream_output_refuse_nth_frame_) {
      return false;
    }
    auto pending = entry.pending_stream_frames_.load(std::memory_order_acquire);
    while (true) {
      if (pending >= configuration_.max_stream_output_frames_) {
        return false;
      }
      if (entry.pending_stream_frames_.compare_exchange_weak(pending, pending + 1U, std::memory_order_acq_rel)) {
        break;
      }
    }
    auto work = [this, entry_ptr = std::addressof(entry), bytes = std::move(bytes), close_after]() mutable {
      if (!entry_ptr->closing_) {
        queue_output(*entry_ptr, std::move(bytes), close_after, true);
      } else {
        entry_ptr->pending_stream_frames_.fetch_sub(1U, std::memory_order_acq_rel);
      }
    };
    if (configuration_.io_executor_->try_post(std::move(work)) != async::schedule_status::accepted) {
      entry.pending_stream_frames_.fetch_sub(1U, std::memory_order_acq_rel);
      entry.stop_.request_stop();
      return false;
    }
    return true;
  }

  auto queue_output(connection& entry, std::string bytes, bool close_after, bool counted_stream_frame = false) -> void {
    if (!bytes.empty()) {
      entry.pending_output_.push_back(std::move(bytes));
      entry.pending_output_counted_.push_back(counted_stream_frame);
    } else if (counted_stream_frame) {
      entry.pending_stream_frames_.fetch_sub(1U, std::memory_order_acq_rel);
    }
    if (close_after) {
      entry.stop_.request_stop();
    }
    start_write(entry);
  }

  auto start_write(connection& entry) -> void {
    if (entry.writing_ || entry.closing_) {
      return;
    }
    if (entry.pending_output_.empty()) {
      if (entry.stop_.stop_requested()) {
        close_connection(entry);
      }
      return;
    }
    auto* write                  = new write_request;
    write->bytes_                = std::move(entry.pending_output_.front());
    write->connection_           = std::addressof(entry);
    write->counted_stream_frame_ = entry.pending_output_counted_.front();
    entry.pending_output_.pop_front();
    entry.pending_output_counted_.pop_front();
    uv_buf_t buffer   = uv_buf_init(write->bytes_.data(), static_cast<unsigned int>(write->bytes_.size()));
    entry.writing_    = true;
    const auto status = uv_write(std::addressof(write->request_), reinterpret_cast<uv_stream_t*>(std::addressof(entry.handle_)),
                                 &buffer, 1, on_written);
    if (status != 0) {
      entry.writing_ = false;
      if (write->counted_stream_frame_) {
        entry.pending_stream_frames_.fetch_sub(1U, std::memory_order_acq_rel);
      }
      delete write;
      close_connection(entry);
    }
  }

  auto close_connection(connection& entry) -> void {
    if (entry.closing_) {
      return;
    }
    entry.closing_ = true;
    entry.stop_.request_stop();
    uv_read_stop(reinterpret_cast<uv_stream_t*>(std::addressof(entry.handle_)));
    uv_close(reinterpret_cast<uv_handle_t*>(std::addressof(entry.handle_)), on_connection_closed);
  }

  auto stop_on_loop() -> void {
    if (listener_initialized_ && !uv_is_closing(reinterpret_cast<uv_handle_t*>(std::addressof(listener_)))) {
      uv_close(reinterpret_cast<uv_handle_t*>(std::addressof(listener_)), on_listener_closed);
    }
    for (const auto& entry : connections_) {
      close_connection(*entry);
    }
    notify_if_drained();
  }

  /**
   * @brief Publish the loop thread's drain progress to any waiting shutdown.
   *
   * Called only on the I/O loop thread, which is the sole reader of
   * `listener_closed_`, `connections_`, and `active_jobs_`. The evaluated
   * edges are latched (never cleared) under `drain_mutex_` so a waiter that
   * wakes spuriously cannot observe a retracted drain.
   *
   * `notify_all` runs inside the critical section deliberately: the waiter
   * must reacquire `drain_mutex_` before it can return from `shutdown()` and
   * let `impl` be destroyed, so the notify cannot outlive the condition
   * variable it signals.
   */
  auto notify_if_drained() -> void {
    const auto       closed  = listener_closed_;
    const auto       drained = stopping_.load(std::memory_order_acquire) && closed && connections_.empty() && active_jobs_ == 0U;
    std::scoped_lock lock(drain_mutex_);
    listener_closed_published_ = listener_closed_published_ || closed;
    drained_published_         = drained_published_ || drained;
    drained_.notify_all();
  }

  auto shutdown() noexcept -> void {
    if (stopping_.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    configuration_.io_executor_->post([this] { stop_on_loop(); });
    std::unique_lock lock(drain_mutex_);
    drained_.wait(lock, [this] { return drained_published_; });
  }

  auto drain_initialization_failure() noexcept -> void {
    if (!listener_initialized_) {
      return;
    }
    // initialize_on_loop already scheduled uv_close. Do not enqueue the
    // normal stop callback here: the close callback could satisfy the wait
    // before that queued callback ran, leaving the queued callback dangling.
    stopping_.store(true, std::memory_order_release);
    std::unique_lock lock(drain_mutex_);
    drained_.wait(lock, [this] { return listener_closed_published_; });
  }
};

auto tcp_listener::create(config configuration) -> std::expected<std::unique_ptr<tcp_listener>, std::string> {
  if (configuration.database_path_.empty() && !configuration.database_factory_) {
    return std::unexpected(std::string("loopback listener requires a database path"));
  }
  if (configuration.max_stream_output_frames_ == 0U) {
    return std::unexpected(std::string("loopback listener requires a positive stream output frame bound"));
  }
  if (configuration.notifier_ == nullptr && configuration.poll_interval_ <= std::chrono::milliseconds::zero()) {
    return std::unexpected(std::string("loopback listener requires a notifier or a positive poll interval"));
  }
  if (!is_valid_token_format(configuration.expected_token_)) {
    return std::unexpected(std::string("loopback listener requires a 64-character lowercase hex bearer token"));
  }
  if (configuration.io_executor_ == nullptr || configuration.blocking_executor_ == nullptr ||
      configuration.writer_executor_ == nullptr) {
    return std::unexpected(std::string("loopback listener requires daemon-owned I/O, writer, and blocking executors"));
  }
  if (configuration.console_engine_ == nullptr) {
    return std::unexpected(std::string("loopback listener requires an injected console engine"));
  }
  // Both probes or neither (decision 1096). An empty probe pair is the legitimate
  // "no host lifecycle" composition every embedded, test and CLI caller relies on,
  // so emptiness cannot also be allowed to mean "half-wired": a listener holding
  // only the admission probe would drain against submissions while leaving
  // PauseRun, ResumeRun and AnswerInteraction ungated, and one holding only the
  // quiescence probe would ship exactly the asymmetry ADR-0050 never sanctioned.
  // Neither is distinguishable from the intended composition at runtime, so the
  // half-wired pair is refused before readiness rather than diagnosed later from a
  // drain that did not wait.
  if (static_cast<bool>(configuration.admission_) != static_cast<bool>(configuration.quiescence_)) {
    return std::unexpected(std::string("loopback listener requires both host lifecycle probes or neither"));
  }
  auto       state              = std::make_unique<impl>(std::move(configuration));
  auto       reconciled         = std::make_shared<std::promise<std::expected<void, console_error>>>();
  auto       reconcile_future   = reconciled->get_future();
  auto*      raw                = state.get();
  const auto reconcile_admitted = raw->configuration_.writer_executor_->try_post(
      [raw, reconciled] { reconciled->set_value(raw->console_engine_->reconcile()); });
  if (reconcile_admitted != async::schedule_status::accepted) {
    return std::unexpected(std::string("loopback listener console reconciliation admission failed"));
  }
  auto reconciliation = reconcile_future.get();
  if (!reconciliation) {
    return std::unexpected(std::format("loopback listener console reconciliation failed: {}", reconciliation.error().message()));
  }
  auto       ready    = std::make_shared<std::promise<std::expected<void, std::string>>>();
  auto       future   = ready->get_future();
  const auto admitted = raw->configuration_.io_executor_->try_post([raw, ready] { ready->set_value(raw->initialize_on_loop()); });
  if (admitted != async::schedule_status::accepted) {
    return std::unexpected(std::string("loopback listener I/O admission failed"));
  }
  auto initialized = future.get();
  if (!initialized) {
    // uv_close is asynchronous: bind/listen/getsockname failures leave the
    // listener handle referring to this impl until on_listener_closed runs.
    // Drain that callback before `state` is destroyed on the error return.
    state->drain_initialization_failure();
    return std::unexpected(std::move(initialized.error()));
  }
  return std::unique_ptr<tcp_listener>(new tcp_listener(std::move(state)));
}

tcp_listener::tcp_listener(std::unique_ptr<impl> implementation) noexcept : _impl(std::move(implementation)) {
}

tcp_listener::~tcp_listener() {
  if (_impl) {
    _impl->shutdown();
  }
}

auto tcp_listener::port() const noexcept -> std::uint16_t {
  return _impl->port_;
}

auto tcp_listener::loopback_only() const noexcept -> bool {
  return _impl->loopback_only_;
}

auto tcp_listener::shutdown() noexcept -> void {
  _impl->shutdown();
}

} // namespace centurion::service
