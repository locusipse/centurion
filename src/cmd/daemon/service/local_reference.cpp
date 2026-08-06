/**
 * @file
 * @brief Implements the authenticated loopback reference protocol dispatcher.
 *
 * Framed local requests are decoded, authenticated, audited, and routed to canonical run, console, workspace, agent,
 * interaction, and artifact services with bounded streaming callbacks.
 * @see local_reference.hpp
 * @see tcp_listener.hpp
 */
#include "local_reference.hpp"

#include "console_service.hpp"
#include "rpc_audit.hpp"
#include "rpc_dispatch.hpp"
#include "run_service.hpp"

#include <array>
#include <memory>
#include <span>
#include <string>
#include <utility>

import centurion.notify;
import centurion.store;

// Plain (non-module) translation unit: like `embedded_reference.cpp` and
// `ingress.cpp` it freely `import centurion.store` and reaches the generated
// Protobuf types through run_service.hpp, which do not compile inside a
// named-module unit on the pinned toolchain (see CMakeLists.txt). It lives in
// `centurion::daemon_service` beside `embedded_reference` so its `run_service`
// construction shares the same store-type module attachment as the rest of the
// service layer.
//
// The *local* RunService reference adapter differs from the embedded one in
// exactly one respect: it presents an EXPLICIT authenticated principal (mapped
// by the Unix listener from its frozen `unix_service_listener` policy) rather
// than the trusted embedded principal. Everything else — the DB open, the
// minimal `run_service` composition, and the routing through the one shared
// `centurion::service::dispatch_*` boundary — is identical, so the local
// transport cannot diverge in semantics, applied limits, or canonical errors
// from any other transport. The principal is the only authentication input;
// per-method/per-target authorization stays inside `run_service`.

namespace centurion::daemon {

namespace {

namespace cs = centurion::service;

/** @brief Build the shared gate context presenting an explicit authenticated principal. */
auto local_gate(cs::rpc_operation operation, std::string_view principal, cs::rpc_audit_recorder& audit,
                std::span<const std::string> authorization_scopes, cs::audit_transport transport,
                cs::rpc_capability_probe capability_probe = {}) -> cs::rpc_gate_context {
  return cs::rpc_gate_context{
      .call_                 = cs::rpc_call_context{.started_at_         = std::chrono::steady_clock::now(),
                                                    .requested_deadline_ = cs::rpc_transport_deadline(operation),
                                                    .stop_               = {}},
      .principal_            = principal,
      .authorization_scopes_ = authorization_scopes,
      .capability_probe_     = std::move(capability_probe),
      .audit_recorder_       = &audit,
      .audit_transport_      = transport,
  };
}

// The two probe compositions this file builds, and what each one resolves (task
// 5881). `local_gate`'s probe parameter defaults to empty, and an empty probe
// disables the capability gate outright, so a routed operation that acquired a
// capability key would stop being gated here without any visible change at the
// call site — the assertion turns that into a build failure.
//
//   - The RunService entry points below pass no probe at all. That is correct for
//     exactly the baseline surface, whose rows declare no key.
//   - The two console streams pass a `console_service` built with no capability
//     extension, so it resolves the console-owned keys and nothing else. Both
//     `WatchConsole` and `WatchModels` declare console-owned keys.
constexpr std::array local_ungated_operations{cs::rpc_operation::start_run, cs::rpc_operation::get_run,
                                              cs::rpc_operation::watch_run};
static_assert(cs::capability_probe_covers(local_ungated_operations, cs::capability_probe_source::none),
              "the probeless local gate may serve only operations that declare no capability key");

constexpr std::array local_console_stream_operations{cs::rpc_operation::watch_console, cs::rpc_operation::watch_models};
static_assert(cs::capability_probe_covers(local_console_stream_operations, cs::capability_probe_source::console),
              "the local console-stream gate must compose a probe that resolves every key its routed operations declare");

} // namespace

auto local_start_run(const std::filesystem::path& database_path, const cs::start_run_request& request, std::string_view principal,
                     std::span<const std::string> authorization_scopes, cs::audit_transport transport)
    -> std::expected<cs::start_run_response, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service             service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles);
  return cs::dispatch_start_run(service, request,
                                local_gate(cs::rpc_operation::start_run, principal, audit, authorization_scopes, transport));
}

auto local_get_run(const std::filesystem::path& database_path, const cs::get_run_request& request, std::string_view principal,
                   std::span<const std::string> authorization_scopes, cs::audit_transport transport)
    -> std::expected<cs::get_run_response, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service             service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles);
  return cs::dispatch_get_run(service, request,
                              local_gate(cs::rpc_operation::get_run, principal, audit, authorization_scopes, transport));
}

auto local_watch_run(const std::filesystem::path& database_path, const cs::watch_run_request& request, std::string_view principal,
                     std::span<const std::string> authorization_scopes, cs::audit_transport transport,
                     cs::watch_run_terminal_observer observer) -> std::expected<std::vector<cs::watch_run_response>, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service             service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles);
  const auto                  gate = local_gate(cs::rpc_operation::watch_run, principal, audit, authorization_scopes, transport);
  auto                        result = cs::dispatch_watch_run(service, request, gate);
  if (!result)
    return result;
  const auto outcome =
      observer ? observer(*result) : cs::make_direct_watch_run_terminal_observer(request.after_sequence())(*result);
  if (auto recorded = cs::record_watch_run_outcome(gate, outcome); !recorded)
    return std::unexpected(recorded.error());
  if (!outcome)
    return std::unexpected(outcome.error());
  return result;
}

auto local_follow_run(const std::filesystem::path& database_path, const cs::watch_run_request& request,
                      std::string_view principal, std::span<const std::string> authorization_scopes, const cs::event_sink& sink,
                      std::stop_token stop, cs::audit_transport transport) -> std::expected<void, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service             service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles);
  const auto                  gate = local_gate(cs::rpc_operation::watch_run, principal, audit, authorization_scopes, transport);
  auto                        dispatched = cs::dispatch_follow_run(service, request, sink, stop, gate);
  if (!dispatched.admitted_)
    return dispatched.outcome_;
  auto outcome = std::move(dispatched.outcome_);
  // run_service deliberately treats its stop token as a clean producer exit.
  // At this transport-facing seam, however, the same requested stop means the
  // admitted RPC was cancelled. Classify it before the sole durable audit write
  // so transport status and audit terminal truth cannot diverge.
  if (outcome && stop.stop_requested())
    outcome = std::unexpected(cs::error(cs::error_code::cancelled, "run watch was cancelled"));
  if (auto recorded = cs::record_watch_run_outcome(gate, outcome); !recorded)
    return std::unexpected(recorded.error());
  return outcome;
}

auto local_watch_console(const std::filesystem::path& database_path, const ::centurion::v1::WatchConsoleRequest& request,
                         std::string_view principal, std::span<const std::string> authorization_scopes,
                         const cs::console_service::watch_sink& sink, std::stop_token stop, cs::console_engine* shared_engine,
                         cs::audit_transport transport) -> std::expected<void, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database)
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  store::rpc_audit_repository         audit_repository(*database);
  cs::rpc_audit_recorder              audit(audit_repository);
  std::unique_ptr<cs::console_engine> owned_engine;
  if (shared_engine == nullptr) {
    owned_engine  = std::make_unique<cs::console_engine>(database_path);
    shared_engine = owned_engine.get();
  }
  cs::console_service service(*shared_engine);
  const auto          gate = local_gate(cs::rpc_operation::watch_console, principal, audit, authorization_scopes, transport,
                                        [&service](std::string_view key) { return service.advertised_capability(key); });
  return cs::dispatch_rpc_operation(cs::rpc_operation::watch_console, request, gate,
                                    [&] { return service.watch(request, principal, sink, stop); });
}

auto local_watch_models(const std::filesystem::path& database_path, const ::centurion::v1::WatchModelsRequest& request,
                        std::string_view principal, std::span<const std::string> authorization_scopes,
                        const cs::console_service::model_watch_sink& sink, std::stop_token stop,
                        cs::console_engine* shared_engine, cs::audit_transport transport) -> std::expected<void, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database)
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  store::rpc_audit_repository         audit_repository(*database);
  cs::rpc_audit_recorder              audit(audit_repository);
  const bool                          follow_without_shared_notifier = shared_engine == nullptr && !request.replay_only();
  std::unique_ptr<cs::console_engine> owned_engine;
  if (shared_engine == nullptr) {
    owned_engine  = std::make_unique<cs::console_engine>(database_path);
    shared_engine = owned_engine.get();
  }
  cs::console_service service(*shared_engine);
  const auto          gate = local_gate(cs::rpc_operation::watch_models, principal, audit, authorization_scopes, transport,
                                        [&service](std::string_view key) { return service.advertised_capability(key); });
  return cs::dispatch_rpc_operation(cs::rpc_operation::watch_models, request, gate, [&] {
    if (follow_without_shared_notifier)
      return std::expected<void, cs::error>(
          std::unexpected(cs::error(cs::error_code::unavailable, "live model watch requires the daemon-shared notifier")));
    return service.watch_models(request, principal, sink, stop);
  });
}

} // namespace centurion::daemon
