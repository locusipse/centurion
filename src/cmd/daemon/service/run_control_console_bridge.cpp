/**
 * @file
 * @brief Implements console run-control commands through canonical run policy.
 *
 * Pause, resume, and cancel requests are translated from console invocations into fenced durable transitions and
 * worker signals, then reflected back into the console event stream.
 * @see run_control_console_bridge.hpp
 * @see run_service.hpp
 */
#include "run_control_console_bridge.hpp"

#include "run_service.hpp"

import centurion.notify;
import centurion.store;

namespace centurion::service {
namespace {

auto bridge_error(error failure) -> console_error {
  const auto code = failure.code() == error_code::invalid_argument      ? console_error_code::invalid_argument
                    : failure.code() == error_code::not_found           ? console_error_code::not_found
                    : failure.code() == error_code::conflict            ? console_error_code::conflict
                    : failure.code() == error_code::failed_precondition ? console_error_code::failed_precondition
                    : failure.code() == error_code::resource_exhausted  ? console_error_code::resource_exhausted
                    : failure.code() == error_code::unavailable         ? console_error_code::unavailable
                    : failure.code() == error_code::cancelled           ? console_error_code::cancelled
                                                                        : console_error_code::internal;
  return console_error(code, std::string(failure.message()));
}

auto status_name(::centurion::v1::RunStatus status) -> std::string_view {
  switch (status) {
  case ::centurion::v1::RUN_STATUS_PENDING:
    return "pending";
  case ::centurion::v1::RUN_STATUS_RUNNABLE:
    return "runnable";
  case ::centurion::v1::RUN_STATUS_RUNNING:
    return "running";
  case ::centurion::v1::RUN_STATUS_WAITING_ACTIVITY:
    return "waiting_activity";
  case ::centurion::v1::RUN_STATUS_WAITING_RETRY:
    return "waiting_retry";
  case ::centurion::v1::RUN_STATUS_WAITING_USER:
    return "waiting_user";
  case ::centurion::v1::RUN_STATUS_SUSPENDED:
    return "suspended";
  case ::centurion::v1::RUN_STATUS_PAUSED:
    return "paused";
  case ::centurion::v1::RUN_STATUS_COMPLETED:
    return "completed";
  case ::centurion::v1::RUN_STATUS_FAILED:
    return "failed";
  case ::centurion::v1::RUN_STATUS_CANCELLED:
    return "cancelled";
  case ::centurion::v1::RUN_STATUS_NONDETERMINISTIC:
    return "nondeterministic";
  case ::centurion::v1::RUN_STATUS_UNSPECIFIED:
  default:
    return "unspecified";
  }
}

auto control_value(const ::centurion::v1::RunControlResult& result) -> console_run_control_value {
  const auto intent = result.intent() == ::centurion::v1::RUN_CONTROL_INTENT_PAUSE    ? "pause"
                      : result.intent() == ::centurion::v1::RUN_CONTROL_INTENT_CANCEL ? "cancel"
                                                                                      : "none";
  return {.run_id_                  = result.run().id(),
          .run_status_              = std::string(status_name(result.run().status())),
          .event_sequence_          = result.run().last_event_sequence(),
          .intent_                  = intent,
          .control_generation_      = result.control_generation(),
          .cancellation_generation_ = result.cancellation_generation(),
          .replayed_                = result.replayed(),
          .achieved_state_          = result.achieved_state(),
          .quiesced_                = result.quiesced()};
}

} // namespace

auto make_console_run_control_operation(std::filesystem::path database_path, std::chrono::milliseconds poll_interval,
                                        console_event_signal publish, console_control_signal signal)
    -> console_run_control_operation {
  const auto options = store::options{.path_ = std::move(database_path), .create_ = false};
  return make_console_run_control_operation(
      std::make_shared<store::database_connection_factory>(options.path_, [options] { return store::database::open(options); }),
      poll_interval, std::move(publish), std::move(signal));
}

auto make_console_run_control_operation(database_factory_handle database_factory, std::chrono::milliseconds poll_interval,
                                        console_event_signal publish, console_control_signal signal)
    -> console_run_control_operation {
  return
      [database_factory = std::move(database_factory), poll_interval, publish = std::move(publish), signal = std::move(signal)](
          const console_run_control_call& call) -> std::expected<console_run_control_value, console_error> {
        const auto typed_factory = database_factory.get<store::database_connection_factory>();
        if (!typed_factory)
          return std::unexpected(console_error(console_error_code::internal, "run control store factory is unavailable"));
        auto database = typed_factory->open();
        if (!database)
          return std::unexpected(console_error(console_error_code::internal, "run control store is unavailable"));
        const auto hook = [publish](std::string_view run_id, std::uint64_t sequence) {
          if (publish)
            publish(run_id, sequence);
        };
        store::workflow_repository    workflows(*database, hook);
        store::console_repository     consoles(*database);
        store::run_control_repository controls(*database, hook);
        run_service                   runs(workflows, {}, nullptr, poll_interval, &consoles, &controls,
                                           [signal](std::string_view run_id, run_control_action action) {
                           if (signal && action != run_control_action::resume)
                             signal(run_id, action == run_control_action::cancel);
                                           });
        if (call.action_ == console_run_control_action::pause) {
          pause_run_request request;
          request.set_request_id(call.request_id_);
          request.set_console_session_id(call.console_session_id_);
          request.set_run_id(call.run_id_);
          request.set_expected_event_sequence(call.expected_event_sequence_);
          auto response = runs.pause_run(request, call.principal_);
          if (!response)
            return std::unexpected(bridge_error(std::move(response.error())));
          return control_value(response->result());
        }
        if (call.action_ == console_run_control_action::resume) {
          resume_run_request request;
          request.set_request_id(call.request_id_);
          request.set_console_session_id(call.console_session_id_);
          request.set_run_id(call.run_id_);
          request.set_expected_event_sequence(call.expected_event_sequence_);
          auto response = runs.resume_run(request, call.principal_);
          if (!response)
            return std::unexpected(bridge_error(std::move(response.error())));
          return control_value(response->result());
        }
        cancel_run_request request;
        request.set_request_id(call.request_id_);
        request.set_console_session_id(call.console_session_id_);
        request.set_run_id(call.run_id_);
        request.set_expected_event_sequence(call.expected_event_sequence_);
        auto response = runs.cancel_run(request, call.principal_);
        if (!response)
          return std::unexpected(bridge_error(std::move(response.error())));
        return control_value(response->result());
      };
}

} // namespace centurion::service
