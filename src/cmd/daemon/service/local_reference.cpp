#include "local_reference.hpp"

#include "console_service.hpp"
#include "rpc_audit.hpp"
#include "rpc_dispatch.hpp"
#include "run_service.hpp"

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
                cs::audit_transport transport) -> cs::rpc_gate_context {
  return cs::rpc_gate_context{
      .call_             = cs::rpc_call_context{.started_at_         = std::chrono::steady_clock::now(),
                                                .requested_deadline_ = cs::rpc_transport_deadline(operation),
                                                .stop_               = {}},
      .principal_        = principal,
      .capability_probe_ = {},
      .audit_recorder_   = &audit,
      .audit_transport_  = transport,
  };
}

} // namespace

auto local_start_run(const std::filesystem::path& database_path, const cs::start_run_request& request, std::string_view principal,
                     cs::audit_transport transport) -> std::expected<cs::start_run_response, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service             service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles);
  return cs::dispatch_start_run(service, request, local_gate(cs::rpc_operation::start_run, principal, audit, transport));
}

auto local_get_run(const std::filesystem::path& database_path, const cs::get_run_request& request, std::string_view principal,
                   cs::audit_transport transport) -> std::expected<cs::get_run_response, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service             service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles);
  return cs::dispatch_get_run(service, request, local_gate(cs::rpc_operation::get_run, principal, audit, transport));
}

auto local_watch_run(const std::filesystem::path& database_path, const cs::watch_run_request& request, std::string_view principal,
                     cs::audit_transport transport, cs::watch_run_terminal_observer observer)
    -> std::expected<std::vector<cs::watch_run_response>, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service             service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles);
  const auto                  gate   = local_gate(cs::rpc_operation::watch_run, principal, audit, transport);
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
                      std::string_view principal, const cs::event_sink& sink, std::stop_token stop, cs::audit_transport transport)
    -> std::expected<void, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service             service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles);
  const auto                  gate       = local_gate(cs::rpc_operation::watch_run, principal, audit, transport);
  auto                        dispatched = cs::dispatch_follow_run(service, request, sink, stop, gate);
  if (!dispatched.admitted_)
    return dispatched.outcome_;
  if (auto recorded = cs::record_watch_run_outcome(gate, dispatched.outcome_); !recorded)
    return std::unexpected(recorded.error());
  return dispatched.outcome_;
}

auto local_watch_console(const std::filesystem::path& database_path, const ::centurion::v1::WatchConsoleRequest& request,
                         std::string_view principal, const cs::console_service::watch_sink& sink, std::stop_token stop)
    -> std::expected<void, cs::error> {
  cs::console_engine  engine(database_path);
  cs::console_service service(engine);
  return service.watch(request, principal, sink, stop);
}

auto local_watch_models(const std::filesystem::path& database_path, const ::centurion::v1::WatchModelsRequest& request,
                        std::string_view principal, const cs::console_service::model_watch_sink& sink, std::stop_token stop)
    -> std::expected<void, cs::error> {
  cs::console_engine  engine(database_path);
  cs::console_service service(engine);
  return service.watch_models(request, principal, sink, stop);
}

} // namespace centurion::daemon
