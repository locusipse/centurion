/**
 * @file
 * @brief Implements embedded run admission through the daemon application boundary.
 *
 * Inputs are translated into canonical StartRun semantics backed by a supplied database factory, keeping embedded
 * callers aligned with authenticated listener behavior.
 * @see ingress.hpp
 * @see run_service.hpp
 */
#include "ingress.hpp"

#include <format>
#include <google/protobuf/util/json_util.h>
#include <rpc_semantics.hpp>
#include <run_service.hpp>
#include <utility>

import centurion.notify;
import centurion.store;

// Plain (non-module) translation unit: it may freely `import centurion.store`
// and `#include` generated Protobuf headers, which do not compile inside a
// named-module interface with the pinned toolchain. It bridges the daemon's
// std-only ingress contract to the embedded `centurion::service::run_service`.

namespace centurion::daemon {

auto start_run_embedded(const start_run_input& input) -> std::expected<start_run_outcome, std::string> {
  const auto factory = input.database_factory.get<store::database_connection_factory>();
  if (!factory) {
    return std::unexpected("embedded start store factory is unavailable");
  }
  auto database = factory->open();
  if (!database) {
    return std::unexpected(std::string(database.error().message()));
  }
  store::workflow_repository repository(*database);
  service::run_service       service(repository, {}, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {},
                                     input.policy_snapshot, input.budget_snapshot);

  service::start_run_request request;
  request.set_request_id(input.request_id);
  request.set_workflow_definition_id(input.definition_id);
  request.set_auto_resume(input.auto_resume);
  if (const auto parsed = ::google::protobuf::util::JsonStringToMessage(input.input_json, request.mutable_input());
      !parsed.ok()) {
    return std::unexpected(std::format("invalid workflow input JSON: {}", parsed.message()));
  }

  if (auto valid = service::validate_rpc_request(service::rpc_operation::start_run, request); !valid) {
    return std::unexpected(std::string(valid.error().message()));
  }
  auto started = service.start_run(request);
  if (!started) {
    return std::unexpected(std::string(started.error().message()));
  }
  if (auto valid = service::validate_rpc_response(service::rpc_operation::start_run, *started); !valid) {
    return std::unexpected(std::string(valid.error().message()));
  }

  return start_run_outcome{
      .run_id              = started->run().id(),
      .status              = ::centurion::v1::RunStatus_Name(started->run().status()),
      .last_event_sequence = started->run().last_event_sequence(),
  };
}

} // namespace centurion::daemon
