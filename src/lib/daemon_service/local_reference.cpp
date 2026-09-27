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

#include "bundle_readiness.hpp"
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

/**
 * @brief Build the shared gate context presenting an explicit authenticated principal.
 *
 * `local_gate`'s probe parameter defaults to empty, and an empty probe disables
 * the capability gate outright, so a routed operation that acquired a capability
 * key would stop being gated here without any visible change at the call site
 * (task 5881).
 *
 * Both the operation and the probe sources the caller composed are template
 * parameters, so the coverage assertion sits on the gate *construction* rather
 * than on a list beside it (task 5909). The predecessor form asserted two
 * hand-kept arrays — `local_ungated_operations` and
 * `local_console_stream_operations` — that nothing tied to the entry points
 * below; `local_follow_run` was already outside both by name and only
 * accidentally covered, because it happens to reuse `watch_run`. The routed set
 * is now exactly the set of instantiations of this template, so a new entry
 * point cannot acquire a gate without stating what its probe resolves, and
 * understating it fails the build.
 *
 * What remains hand-maintained is the `composed` claim itself: this template
 * checks that the mask covers the operation's declared key, but it cannot verify
 * that the probe actually passed resolves those sources. Overstating `composed`
 * is still possible; understating it, and routing a keyed operation through a
 * probeless gate, are not.
 */
template <cs::rpc_operation operation, cs::capability_probe_source composed>
auto local_gate(std::string_view principal, cs::rpc_audit_recorder& audit, std::span<const std::string> authorization_scopes,
                cs::audit_transport transport, cs::rpc_capability_probe capability_probe = {}) -> cs::rpc_gate_context {
  static_assert(cs::capability_probe_covers(std::array{operation}, composed),
                "this local gate must compose a probe that resolves every key the operation it gates declares");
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

} // namespace

auto local_start_run(const std::filesystem::path& database_path, const cs::start_run_request& request, std::string_view principal,
                     std::span<const std::string> authorization_scopes, cs::audit_transport transport,
                     std::string policy_snapshot, std::string budget_snapshot, cs::admission_probe admission)
    -> std::expected<cs::start_run_response, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::bundle_repository    bundles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service             service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles, nullptr, {},
                                      std::move(policy_snapshot), std::move(budget_snapshot), &bundles, std::move(admission));
  return cs::dispatch_start_run(service, request,
                                local_gate<cs::rpc_operation::start_run, cs::capability_probe_source::none>(
                                    principal, audit, authorization_scopes, transport));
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
  store::bundle_repository    bundles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles, nullptr, {}, {}, {}, &bundles);
  return cs::dispatch_get_run(service, request,
                              local_gate<cs::rpc_operation::get_run, cs::capability_probe_source::none>(
                                  principal, audit, authorization_scopes, transport));
}

auto local_list_run_executions(const std::filesystem::path& database_path, const cs::list_run_executions_request& request,
                               std::string_view principal, std::span<const std::string> authorization_scopes,
                               cs::audit_transport transport) -> std::expected<cs::list_run_executions_response, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::bundle_repository    bundles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles, nullptr, {}, {}, {}, &bundles);
  return cs::dispatch_list_run_executions(service, request,
                                          local_gate<cs::rpc_operation::list_run_executions, cs::capability_probe_source::none>(
                                              principal, audit, authorization_scopes, transport));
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
  store::bundle_repository    bundles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles, nullptr, {}, {}, {}, &bundles);
  const auto gate = local_gate<cs::rpc_operation::watch_run, cs::capability_probe_source::none>(principal, audit,
                                                                                                authorization_scopes, transport);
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

auto local_follow_run(const std::filesystem::path& database_path, const cs::watch_run_request& request,
                      std::string_view principal, std::span<const std::string> authorization_scopes, const cs::event_sink& sink,
                      std::stop_token stop, cs::audit_transport transport) -> std::expected<void, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::bundle_repository    bundles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles, nullptr, {}, {}, {}, &bundles);
  const auto gate = local_gate<cs::rpc_operation::watch_run, cs::capability_probe_source::none>(principal, audit,
                                                                                                authorization_scopes, transport);
  auto       dispatched = cs::dispatch_follow_run(service, request, sink, stop, gate);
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

auto local_start_bundle_run(const std::filesystem::path& database_path, const cs::start_bundle_run_request& request,
                            std::string_view principal, std::span<const std::string> authorization_scopes,
                            cs::audit_transport transport, std::string policy_snapshot, std::string budget_snapshot,
                            cs::admission_probe admission) -> std::expected<cs::start_bundle_run_response, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::bundle_repository    bundles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service             service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles, nullptr, {},
                                      std::move(policy_snapshot), std::move(budget_snapshot), &bundles, std::move(admission));
  return cs::dispatch_start_bundle_run(
      service, request,
      local_gate<cs::rpc_operation::start_bundle_run, cs::capability_probe_source::bundle>(
          principal, audit, authorization_scopes, transport, cs::bundle_capability_probe(bundles)));
}

auto local_list_workflow_bundles(const std::filesystem::path& database_path, const cs::list_workflow_bundles_request& request,
                                 std::string_view principal, std::span<const std::string> authorization_scopes,
                                 cs::audit_transport transport) -> std::expected<cs::list_workflow_bundles_response, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository  repository(*database);
  store::console_repository   consoles(*database);
  store::bundle_repository    bundles(*database);
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::run_service service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles, nullptr, {}, {}, {}, &bundles);
  return cs::dispatch_list_workflow_bundles(
      service, request,
      local_gate<cs::rpc_operation::list_workflow_bundles, cs::capability_probe_source::bundle>(
          principal, audit, authorization_scopes, transport, cs::bundle_capability_probe(bundles)));
}

auto local_cancel_run(const std::filesystem::path& database_path, const cs::cancel_run_request& request,
                      std::string_view principal, std::span<const std::string> authorization_scopes,
                      cs::audit_transport transport) -> std::expected<cs::cancel_run_response, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  }
  store::workflow_repository    repository(*database);
  store::console_repository     consoles(*database);
  store::run_control_repository control_repository(*database);
  store::bundle_repository      bundles(*database);
  store::rpc_audit_repository   audit_repository(*database);
  cs::rpc_audit_recorder        audit(audit_repository);
  // CancelRun's declared capability key (`centurion.console.run_control`) is
  // resolved by `console_service::advertised_capability`, exactly as the
  // console surface already armed on this listener resolves its own keys.
  // This is transport exposure of an unmodified operation, not a new
  // authorization decision: the service still requires selected-console
  // lineage, so a bundle-admitted (non-console) run cannot be cancelled
  // through this adapter any more than through any other one. `bundles` is
  // passed for the same reason every sibling composition here passes it --
  // matching the composition shape, not arming a new bundle-cancel path --
  // this task records the open question of whether cancel should ever gain
  // one; today `admit_control`'s `authorized_control_target` join is the sole
  // authorization check reached and does not consult it.
  cs::console_engine  engine(database_path);
  cs::console_service capability_source(engine);
  cs::run_service     service(repository, {}, nullptr, std::chrono::milliseconds{250}, &consoles, &control_repository, {}, {}, {},
                              &bundles);
  return cs::dispatch_cancel_run(
      service, request,
      local_gate<cs::rpc_operation::cancel_run, cs::capability_probe_source::console>(
          principal, audit, authorization_scopes, transport,
          [&capability_source](std::string_view key) { return capability_source.advertised_capability(key); }));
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
  const auto          gate = local_gate<cs::rpc_operation::watch_console, cs::capability_probe_source::console>(
      principal, audit, authorization_scopes, transport,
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
  const auto          gate = local_gate<cs::rpc_operation::watch_models, cs::capability_probe_source::console>(
      principal, audit, authorization_scopes, transport,
      [&service](std::string_view key) { return service.advertised_capability(key); });
  return cs::dispatch_rpc_operation(cs::rpc_operation::watch_models, request, gate, [&] {
    if (follow_without_shared_notifier)
      return std::expected<void, cs::error>(
          std::unexpected(cs::error(cs::error_code::unavailable, "live model watch requires the daemon-shared notifier")));
    return service.watch_models(request, principal, sink, stop);
  });
}

auto local_list_consoles(const std::filesystem::path& database_path, const ::centurion::v1::ListConsoleSessionsRequest& request,
                         std::string_view principal, std::span<const std::string> authorization_scopes,
                         cs::audit_transport transport)
    -> std::expected<::centurion::v1::ListConsoleSessionsResponse, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database)
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::console_engine          engine(database_path);
  cs::console_service         service(engine);
  const auto                  gate = local_gate<cs::rpc_operation::list_consoles, cs::capability_probe_source::console>(
      principal, audit, authorization_scopes, transport,
      [&service](std::string_view key) { return service.advertised_capability(key); });
  ::centurion::v1::ListConsoleSessionsResponse response;
  auto                                         dispatched =
      cs::dispatch_rpc_operation(cs::rpc_operation::list_consoles, request, gate, [&]() -> std::expected<void, cs::error> {
        auto result = service.list(request, principal);
        if (!result)
          return std::unexpected(result.error());
        response = std::move(*result);
        return {};
      });
  if (!dispatched)
    return std::unexpected(dispatched.error());
  return response;
}

auto local_create_console(const std::filesystem::path& database_path, const ::centurion::v1::CreateConsoleSessionRequest& request,
                          std::string_view principal, std::span<const std::string> authorization_scopes,
                          cs::audit_transport transport)
    -> std::expected<::centurion::v1::CreateConsoleSessionResponse, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database)
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::console_engine          engine(database_path);
  cs::console_service         service(engine);
  const auto                  gate = local_gate<cs::rpc_operation::create_console, cs::capability_probe_source::console>(
      principal, audit, authorization_scopes, transport,
      [&service](std::string_view key) { return service.advertised_capability(key); });
  ::centurion::v1::CreateConsoleSessionResponse response;
  auto                                          dispatched =
      cs::dispatch_rpc_operation(cs::rpc_operation::create_console, request, gate, [&]() -> std::expected<void, cs::error> {
        auto result = service.create(request, principal);
        if (!result)
          return std::unexpected(result.error());
        response = std::move(*result);
        return {};
      });
  if (!dispatched)
    return std::unexpected(dispatched.error());
  return response;
}

auto local_submit_console(const std::filesystem::path& database_path, const ::centurion::v1::SubmitConsoleInputRequest& request,
                          std::string_view principal, std::span<const std::string> authorization_scopes,
                          cs::audit_transport transport)
    -> std::expected<::centurion::v1::SubmitConsoleInputResponse, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database)
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::console_engine          engine(database_path);
  cs::console_service         service(engine);
  const auto                  gate = local_gate<cs::rpc_operation::submit_console, cs::capability_probe_source::console>(
      principal, audit, authorization_scopes, transport,
      [&service](std::string_view key) { return service.advertised_capability(key); });
  ::centurion::v1::SubmitConsoleInputResponse response;
  auto                                        dispatched =
      cs::dispatch_rpc_operation(cs::rpc_operation::submit_console, request, gate, [&]() -> std::expected<void, cs::error> {
        auto result = service.submit(request, principal);
        if (!result)
          return std::unexpected(result.error());
        response = std::move(*result);
        return {};
      });
  if (!dispatched)
    return std::unexpected(dispatched.error());
  return response;
}

auto local_close_console(const std::filesystem::path& database_path, const ::centurion::v1::CloseConsoleSessionRequest& request,
                         std::string_view principal, std::span<const std::string> authorization_scopes,
                         cs::audit_transport transport)
    -> std::expected<::centurion::v1::CloseConsoleSessionResponse, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database)
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::console_engine          engine(database_path);
  cs::console_service         service(engine);
  const auto                  gate = local_gate<cs::rpc_operation::close_console, cs::capability_probe_source::console>(
      principal, audit, authorization_scopes, transport,
      [&service](std::string_view key) { return service.advertised_capability(key); });
  ::centurion::v1::CloseConsoleSessionResponse response;
  auto                                         dispatched =
      cs::dispatch_rpc_operation(cs::rpc_operation::close_console, request, gate, [&]() -> std::expected<void, cs::error> {
        auto result = service.close(request, principal);
        if (!result)
          return std::unexpected(result.error());
        response = std::move(*result);
        return {};
      });
  if (!dispatched)
    return std::unexpected(dispatched.error());
  return response;
}

auto local_command_catalog(const std::filesystem::path&                            database_path,
                           const ::centurion::v1::GetConsoleCommandCatalogRequest& request, std::string_view principal,
                           std::span<const std::string> authorization_scopes, cs::audit_transport transport)
    -> std::expected<::centurion::v1::GetConsoleCommandCatalogResponse, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database)
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::console_engine          engine(database_path);
  cs::console_service         service(engine);
  const auto                  gate = local_gate<cs::rpc_operation::command_catalog, cs::capability_probe_source::console>(
      principal, audit, authorization_scopes, transport,
      [&service](std::string_view key) { return service.advertised_capability(key); });
  ::centurion::v1::GetConsoleCommandCatalogResponse response;
  auto                                              dispatched =
      cs::dispatch_rpc_operation(cs::rpc_operation::command_catalog, request, gate, [&]() -> std::expected<void, cs::error> {
        auto result = service.command_catalog(request);
        if (!result)
          return std::unexpected(result.error());
        response = std::move(*result);
        return {};
      });
  if (!dispatched)
    return std::unexpected(dispatched.error());
  return response;
}

auto local_list_models(const std::filesystem::path& database_path, const ::centurion::v1::ListModelsRequest& request,
                       std::string_view principal, std::span<const std::string> authorization_scopes,
                       cs::audit_transport transport) -> std::expected<::centurion::v1::ListModelsResponse, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database)
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::console_engine          engine(database_path);
  cs::console_service         service(engine);
  const auto                  gate = local_gate<cs::rpc_operation::list_models, cs::capability_probe_source::console>(
      principal, audit, authorization_scopes, transport,
      [&service](std::string_view key) { return service.advertised_capability(key); });
  ::centurion::v1::ListModelsResponse response;
  auto                                dispatched =
      cs::dispatch_rpc_operation(cs::rpc_operation::list_models, request, gate, [&]() -> std::expected<void, cs::error> {
        auto result = service.list_models(request, principal);
        if (!result)
          return std::unexpected(result.error());
        response = std::move(*result);
        return {};
      });
  if (!dispatched)
    return std::unexpected(dispatched.error());
  return response;
}

auto local_explain_model(const std::filesystem::path& database_path, const ::centurion::v1::ExplainModelRequest& request,
                         std::string_view principal, std::span<const std::string> authorization_scopes,
                         cs::audit_transport transport) -> std::expected<::centurion::v1::ExplainModelResponse, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database)
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::console_engine          engine(database_path);
  cs::console_service         service(engine);
  const auto                  gate = local_gate<cs::rpc_operation::explain_model, cs::capability_probe_source::console>(
      principal, audit, authorization_scopes, transport,
      [&service](std::string_view key) { return service.advertised_capability(key); });
  ::centurion::v1::ExplainModelResponse response;
  auto                                  dispatched =
      cs::dispatch_rpc_operation(cs::rpc_operation::explain_model, request, gate, [&]() -> std::expected<void, cs::error> {
        auto result = service.explain_model(request, principal);
        if (!result)
          return std::unexpected(result.error());
        response = std::move(*result);
        return {};
      });
  if (!dispatched)
    return std::unexpected(dispatched.error());
  return response;
}

auto local_get_console_model_selection(const std::filesystem::path&                            database_path,
                                       const ::centurion::v1::GetConsoleModelSelectionRequest& request,
                                       std::string_view principal, std::span<const std::string> authorization_scopes,
                                       cs::audit_transport transport)
    -> std::expected<::centurion::v1::GetConsoleModelSelectionResponse, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database)
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::console_engine          engine(database_path);
  cs::console_service         service(engine);
  const auto gate = local_gate<cs::rpc_operation::get_console_model_selection, cs::capability_probe_source::console>(
      principal, audit, authorization_scopes, transport,
      [&service](std::string_view key) { return service.advertised_capability(key); });
  ::centurion::v1::GetConsoleModelSelectionResponse response;
  auto dispatched = cs::dispatch_rpc_operation(cs::rpc_operation::get_console_model_selection, request, gate,
                                               [&]() -> std::expected<void, cs::error> {
                                                 auto result = service.current_model_selection(request, principal);
                                                 if (!result)
                                                   return std::unexpected(result.error());
                                                 response = std::move(*result);
                                                 return {};
                                               });
  if (!dispatched)
    return std::unexpected(dispatched.error());
  return response;
}

auto local_select_console_model(const std::filesystem::path&                      database_path,
                                const ::centurion::v1::SelectConsoleModelRequest& request, std::string_view principal,
                                std::span<const std::string> authorization_scopes, cs::audit_transport transport)
    -> std::expected<::centurion::v1::SelectConsoleModelResponse, cs::error> {
  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database)
    return std::unexpected(cs::error(cs::error_code::internal, std::string(database.error().message())));
  store::rpc_audit_repository audit_repository(*database);
  cs::rpc_audit_recorder      audit(audit_repository);
  cs::console_engine          engine(database_path);
  cs::console_service         service(engine);
  const auto                  gate = local_gate<cs::rpc_operation::select_console_model, cs::capability_probe_source::console>(
      principal, audit, authorization_scopes, transport,
      [&service](std::string_view key) { return service.advertised_capability(key); });
  ::centurion::v1::SelectConsoleModelResponse response;
  auto                                        dispatched =
      cs::dispatch_rpc_operation(cs::rpc_operation::select_console_model, request, gate, [&]() -> std::expected<void, cs::error> {
        auto result = service.select_model(request, principal);
        if (!result)
          return std::unexpected(result.error());
        response = std::move(*result);
        return {};
      });
  if (!dispatched)
    return std::unexpected(dispatched.error());
  return response;
}

} // namespace centurion::daemon
