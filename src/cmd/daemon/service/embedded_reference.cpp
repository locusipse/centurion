/**
 * @file
 * @brief Implements the embedded canonical RPC reference adapter.
 *
 * In-process callers traverse the same semantics, dispatch, audit, authorization, run, and artifact boundaries used by
 * network listeners, providing a reference path for parity tests and engine composition.
 * @see embedded_reference.hpp
 * @see rpc_dispatch.hpp
 */
#include "embedded_reference.hpp"

#include "rpc_dispatch.hpp"
#include "rpc_audit.hpp"
#include "run_service.hpp"

#include <array>
#include <string>
#include <utility>

import centurion.notify;
import centurion.store;

// Plain (non-module) translation unit: like `ingress.cpp` it freely
// `import centurion.store` and reaches the generated Protobuf types through
// run_service.hpp, which do not compile inside a named-module unit on the pinned
// toolchain (see CMakeLists.txt). It lives in `centurion::daemon_service` beside
// `ingress` so its `run_service` construction shares the same store-type module
// attachment as the rest of the service layer.
//
// The embedded RunService reference adapter: a trusted, in-process entrypoint
// over the one application authority. Each call opens its own SQLite handle,
// builds the minimal embedded `run_service` composition, and routes through the
// one shared `centurion::service::dispatch_*` boundary. The in-process gRPC
// listener (task 5291) invokes exactly these functions on its server side, so
// the embedded and in-process transports cannot diverge in semantics.

namespace centurion::daemon {

namespace {

namespace cs = centurion::service;

/** @brief Build the shared gate context the trusted embedded transport presents. */
auto embedded_gate(cs::rpc_operation operation, cs::rpc_audit_recorder& audit, cs::audit_transport transport) -> cs::rpc_gate_context {
  return cs::rpc_gate_context{
      .call_             = cs::rpc_call_context{.started_at_         = std::chrono::steady_clock::now(),
                                                .requested_deadline_ = cs::rpc_transport_deadline(operation),
                                                .stop_               = {}},
      .principal_        = cs::run_service::embedded_principal,
      .capability_probe_ = {},
      .audit_recorder_   = &audit,
      .audit_transport_  = transport,
  };
}

// The trusted embedded transport composes no probe, which disables the capability
// gate for anything dispatched through this context. That is correct for exactly
// the three baseline RunService operations it routes, all of which declare no
// capability key — and it stays correct only while that remains true (task 5881).
// Routing a keyed operation through this gate would silently ungate it; asserting
// the coverage here makes that a build failure rather than an invisible hole.
constexpr std::array embedded_operations{cs::rpc_operation::start_run, cs::rpc_operation::get_run, cs::rpc_operation::watch_run};
static_assert(cs::capability_probe_covers(embedded_operations, cs::capability_probe_source::none),
              "the probeless embedded gate may serve only operations that declare no capability key");

} // namespace

auto embedded_start_run(const std::filesystem::path& database_path, const cs::start_run_request& request, cs::audit_transport transport)
    -> std::expected<cs::start_run_response, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository repository(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder audit(audit_repository);
  cs::run_service           service(repository);
  return cs::dispatch_start_run(service, request, embedded_gate(cs::rpc_operation::start_run, audit, transport));
}

auto embedded_get_run(const std::filesystem::path& database_path, const cs::get_run_request& request, cs::audit_transport transport)
    -> std::expected<cs::get_run_response, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository repository(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder audit(audit_repository);
  cs::run_service           service(repository);
  return cs::dispatch_get_run(service, request, embedded_gate(cs::rpc_operation::get_run, audit, transport));
}

auto embedded_watch_run(const std::filesystem::path& database_path, const cs::watch_run_request& request, cs::audit_transport transport,
                        cs::watch_run_terminal_observer observer)
    -> std::expected<std::vector<cs::watch_run_response>, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository repository(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder audit(audit_repository);
  cs::run_service           service(repository);
  const auto gate   = embedded_gate(cs::rpc_operation::watch_run, audit, transport);
  auto       result = cs::dispatch_watch_run(service, request, gate);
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

} // namespace centurion::daemon
