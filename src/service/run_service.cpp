#include "run_service.hpp"

#include <cstdint>
#include <format>
#include <google/protobuf/util/json_util.h>
#include <google/protobuf/util/message_differencer.h>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

import centurion.notify;
import centurion.store;

namespace centurion::service {
namespace {

auto service_error(store::error failure) -> error {
  switch (failure.code()) {
  case store::error_code::invalid_configuration:
  case store::error_code::invalid_data:
    return error(error_code::invalid_argument, std::string(failure.message()));
  case store::error_code::not_found:
    return error(error_code::not_found, std::string(failure.message()));
  case store::error_code::already_exists:
    return error(error_code::already_exists, std::string(failure.message()));
  case store::error_code::conflict:
    return error(error_code::conflict, std::string(failure.message()));
  case store::error_code::invalid_state:
    return error(error_code::failed_precondition, std::string(failure.message()));
  case store::error_code::sqlite:
  case store::error_code::io:
  case store::error_code::invalid_migration:
  case store::error_code::sequence_gap:
  case store::error_code::checksum_mismatch:
  case store::error_code::missing_migration:
  case store::error_code::dirty_migration:
  case store::error_code::closed:
    return error(error_code::internal, std::string(failure.message()));
  }
  std::unreachable();
}

auto protobuf_error_code(error_code code) noexcept -> ::centurion::v1::ErrorCode {
  switch (code) {
  case error_code::invalid_argument:
    return ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT;
  case error_code::not_found:
    return ::centurion::v1::ERROR_CODE_NOT_FOUND;
  case error_code::already_exists:
    return ::centurion::v1::ERROR_CODE_ALREADY_EXISTS;
  case error_code::conflict:
    return ::centurion::v1::ERROR_CODE_CONFLICT;
  case error_code::failed_precondition:
    return ::centurion::v1::ERROR_CODE_FAILED_PRECONDITION;
  case error_code::internal:
    return ::centurion::v1::ERROR_CODE_INTERNAL;
  }
  std::unreachable();
}

auto protobuf_timestamp(store::timestamp value) -> ::google::protobuf::Timestamp {
  const auto                    seconds     = std::chrono::floor<std::chrono::seconds>(value);
  const auto                    nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(value - seconds);
  ::google::protobuf::Timestamp result;
  result.set_seconds(seconds.time_since_epoch().count());
  result.set_nanos(static_cast<std::int32_t>(nanoseconds.count()));
  return result;
}

auto protobuf_origin(store::workflow_origin origin) noexcept -> ::centurion::v1::WorkflowOrigin {
  switch (origin) {
  case store::workflow_origin::builtin:
    return ::centurion::v1::WORKFLOW_ORIGIN_BUILTIN;
  case store::workflow_origin::file:
    return ::centurion::v1::WORKFLOW_ORIGIN_FILE;
  case store::workflow_origin::generated:
    return ::centurion::v1::WORKFLOW_ORIGIN_GENERATED;
  case store::workflow_origin::imported:
    return ::centurion::v1::WORKFLOW_ORIGIN_IMPORTED;
  }
  std::unreachable();
}

auto protobuf_status(store::run_status status) noexcept -> ::centurion::v1::RunStatus {
  switch (status) {
  case store::run_status::pending:
    return ::centurion::v1::RUN_STATUS_PENDING;
  case store::run_status::runnable:
    return ::centurion::v1::RUN_STATUS_RUNNABLE;
  case store::run_status::running:
    return ::centurion::v1::RUN_STATUS_RUNNING;
  case store::run_status::waiting_activity:
    return ::centurion::v1::RUN_STATUS_WAITING_ACTIVITY;
  case store::run_status::waiting_retry:
    return ::centurion::v1::RUN_STATUS_WAITING_RETRY;
  case store::run_status::waiting_user:
    return ::centurion::v1::RUN_STATUS_WAITING_USER;
  case store::run_status::paused:
    return ::centurion::v1::RUN_STATUS_PAUSED;
  case store::run_status::suspended:
    return ::centurion::v1::RUN_STATUS_SUSPENDED;
  case store::run_status::completed:
    return ::centurion::v1::RUN_STATUS_COMPLETED;
  case store::run_status::failed:
    return ::centurion::v1::RUN_STATUS_FAILED;
  case store::run_status::cancelled:
    return ::centurion::v1::RUN_STATUS_CANCELLED;
  case store::run_status::nondeterministic:
    return ::centurion::v1::RUN_STATUS_NONDETERMINISTIC;
  }
  std::unreachable();
}

auto protobuf_definition(const store::workflow_definition& definition) -> ::centurion::v1::WorkflowDefinition {
  ::centurion::v1::WorkflowDefinition result;
  result.set_id(definition.id_);
  result.set_name(definition.name_);
  result.set_version(definition.version_);
  result.set_source_sha256(definition.source_sha256_);
  result.set_origin(protobuf_origin(definition.origin_));
  result.set_lua_version(definition.lua_version_);
  result.set_engine_version(definition.engine_version_);
  *result.mutable_created_at() = protobuf_timestamp(definition.created_at_);
  return result;
}

template <typename Message>
auto message_json(const Message& message) -> std::expected<std::string, error> {
  ::google::protobuf::util::JsonPrintOptions options;
  options.preserve_proto_field_names = true;
  std::string json;
  const auto  status = ::google::protobuf::util::MessageToJsonString(message, &json, options);
  if (!status.ok()) {
    return std::unexpected(error(error_code::internal, std::format("serialize Protobuf JSON: {}", status.message())));
  }
  return json;
}

template <typename Message>
auto parse_json(std::string_view json, Message& message, std::string_view context) -> std::expected<void, error> {
  ::google::protobuf::util::JsonParseOptions options;
  // Durable event payloads are allowed to evolve their own envelope fields
  // (data-model.md: "An event payload includes a schema version when its
  // shape can evolve") independently of the v1 Protobuf message shape they
  // are read into. A stored field the current v1 schema does not know about
  // (for example "schema_version") is not a wire-contract violation — it is
  // exactly the durable-payload evolution the data model documents — so the
  // reader tolerates it rather than failing. This is a tolerant-reader fix,
  // not a wire change: the v1 Protobuf schemas in protos/ are untouched.
  options.ignore_unknown_fields = true;
  const auto status             = ::google::protobuf::util::JsonStringToMessage(json, &message, options);
  if (!status.ok()) {
    return std::unexpected(error(error_code::internal, std::format("{}: {}", context, status.message())));
  }
  return {};
}

auto protobuf_run(store::workflow_repository& repository, const store::workflow_run& run)
    -> std::expected<::centurion::v1::Run, error> {
  auto definition = repository.definition(run.definition_id_);
  if (!definition) {
    return std::unexpected(service_error(std::move(definition.error())));
  }
  if (!*definition) {
    return std::unexpected(error(error_code::internal, "workflow run references a missing definition"));
  }

  ::centurion::v1::Run result;
  result.set_id(run.id_);
  *result.mutable_workflow() = protobuf_definition(**definition);
  if (run.parent_run_id_) {
    result.set_parent_run_id(*run.parent_run_id_);
  }
  result.set_root_run_id(run.root_run_id_);
  result.set_status(protobuf_status(run.status_));
  if (auto parsed = parse_json(run.input_json_, *result.mutable_input(), "parse stored workflow input"); !parsed) {
    return std::unexpected(std::move(parsed.error()));
  }
  if (run.result_json_) {
    if (auto parsed = parse_json(*run.result_json_, *result.mutable_result(), "parse stored workflow result"); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  }
  if (run.error_json_) {
    if (auto parsed = parse_json(*run.error_json_, *result.mutable_error(), "parse stored workflow error"); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  }
  result.set_auto_resume(run.auto_resume_);
  result.set_last_event_sequence(run.last_event_sequence_);
  *result.mutable_created_at() = protobuf_timestamp(run.created_at_);
  if (run.started_at_) {
    *result.mutable_started_at() = protobuf_timestamp(*run.started_at_);
  }
  *result.mutable_updated_at() = protobuf_timestamp(run.updated_at_);
  if (run.completed_at_) {
    *result.mutable_completed_at() = protobuf_timestamp(*run.completed_at_);
  }
  return result;
}

auto protobuf_event(const store::workflow_event& event) -> std::expected<::centurion::v1::RunEvent, error> {
  ::centurion::v1::RunEvent result;
  result.set_id(event.id_);
  result.set_run_id(event.run_id_);
  result.set_sequence(event.sequence_);
  result.set_correlation_id(event.correlation_id_);
  *result.mutable_created_at() = protobuf_timestamp(event.created_at_);

  if (event.event_type_ == "workflow.started") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_started(), "parse workflow.started payload"); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "workflow.status_changed") {
    // workflow.status_changed has exactly two real writers: admit_one's
    // continuous-supervisor admission (workflow.cpp, expected_status_ =
    // pending) and recover_workflows's fresh-run admission (daemon/app.cpp,
    // also expected_status_ = pending). Both commit only the pending ->
    // runnable transition, enforced by transition_run's expected_status_
    // check at commit time, so the previous/current status is provably
    // unique from the event type alone. The continuous-admission payload
    // additionally carries a free-text "reason" string that does not match
    // RunStatusChangedEvent's structured ErrorDetail reason field (the same
    // type mismatch parse_json's ignore_unknown_fields tolerance cannot
    // paper over as workflow.running below), so this is synthesised
    // directly rather than parsed.
    ::centurion::v1::RunStatusChangedEvent status_changed;
    status_changed.set_previous_status(::centurion::v1::RUN_STATUS_PENDING);
    status_changed.set_current_status(::centurion::v1::RUN_STATUS_RUNNABLE);
    *result.mutable_status_changed() = std::move(status_changed);
  } else if (event.event_type_ == "workflow.running") {
    // workflow.running (workflow_worker::dispatch_one's runnable -> running
    // evaluator claim) always represents that exact transition, enforced by
    // transition_run's expected_status_ check at commit time. Its durable
    // payload carries a free-text "reason" string, which does not match
    // RunStatusChangedEvent's structured ErrorDetail reason field (a type
    // mismatch parse_json's ignore_unknown_fields tolerance cannot paper
    // over), so the transition is synthesised directly from the known state
    // machine invariant instead of parsed, mirroring the
    // workflow.nondeterministic case below.
    ::centurion::v1::RunStatusChangedEvent status_changed;
    status_changed.set_previous_status(::centurion::v1::RUN_STATUS_RUNNABLE);
    status_changed.set_current_status(::centurion::v1::RUN_STATUS_RUNNING);
    *result.mutable_status_changed() = std::move(status_changed);
  } else if (event.event_type_ == "workflow.suspended") {
    // workflow.suspended has exactly one real writer: recover_workflows's
    // interrupted-run detection (daemon/app.cpp), which only ever transitions
    // running -> suspended (expected_status_ = running, target_status_ =
    // suspended, enforced by transition_run at commit time), so the
    // transition is provably unique from the event type alone. Its durable
    // payload carries a free-text "reason" string (same shape as
    // workflow.status_changed's continuous-admission payload above), which
    // does not match RunStatusChangedEvent's structured ErrorDetail reason
    // field, so this is synthesised directly rather than parsed.
    ::centurion::v1::RunStatusChangedEvent status_changed;
    status_changed.set_previous_status(::centurion::v1::RUN_STATUS_RUNNING);
    status_changed.set_current_status(::centurion::v1::RUN_STATUS_SUSPENDED);
    *result.mutable_status_changed() = std::move(status_changed);
  } else if (event.event_type_ == "workflow.resumed") {
    // workflow.resumed has exactly one real writer: recover_workflows's
    // auto-resume step (daemon/app.cpp), which only ever transitions
    // suspended -> runnable (expected_status_ = suspended, target_status_ =
    // runnable, enforced by transition_run at commit time), so the
    // transition is provably unique from the event type alone. Same
    // free-text "reason" payload shape as workflow.suspended above, so this
    // is synthesised directly rather than parsed.
    ::centurion::v1::RunStatusChangedEvent status_changed;
    status_changed.set_previous_status(::centurion::v1::RUN_STATUS_SUSPENDED);
    status_changed.set_current_status(::centurion::v1::RUN_STATUS_RUNNABLE);
    *result.mutable_status_changed() = std::move(status_changed);
  } else if (event.event_type_ == "workflow.completed") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_completed(), "parse workflow.completed payload"); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "workflow.failed") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_failed(), "parse workflow.failed payload"); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "workflow.cancelled") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_cancelled(), "parse workflow.cancelled payload"); !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "workflow.nondeterministic") {
    // workflow.nondeterministic has no dedicated Protobuf payload field; map it
    // to the failed case with a synthesised error detail so followers can still
    // deliver the event and callers can detect the terminal state.
    ::centurion::v1::RunFailedEvent failed_event;
    failed_event.mutable_error()->set_code(::centurion::v1::ERROR_CODE_INTERNAL);
    failed_event.mutable_error()->set_message("nondeterministic: workflow command history mismatch");
    *result.mutable_failed() = std::move(failed_event);
  } else if (event.event_type_ == "activity.scheduled") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_activity_scheduled(), "parse activity.scheduled payload");
        !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "activity.completed") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_activity_completed(), "parse activity.completed payload");
        !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "activity.retry_scheduled") {
    if (auto parsed =
            parse_json(event.payload_json_, *result.mutable_activity_retry_scheduled(), "parse activity.retry_scheduled payload");
        !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "activity.failed") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_activity_failed(), "parse activity.failed payload");
        !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "activity.reconciliation_required") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_activity_reconciliation_required(),
                                 "parse activity.reconciliation_required payload");
        !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else if (event.event_type_ == "activity.cancelled") {
    if (auto parsed = parse_json(event.payload_json_, *result.mutable_activity_cancelled(), "parse activity.cancelled payload");
        !parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
  } else {
    return std::unexpected(
        error(error_code::internal, std::format("event type {} has no v1 Protobuf payload", event.event_type_)));
  }
  return result;
}

auto equivalent_start(const store::workflow_run& existing, const start_run_request& request, bool auto_resume)
    -> std::expected<bool, error> {
  if (existing.definition_id_ != request.workflow_definition_id() || existing.auto_resume_ != auto_resume) {
    return false;
  }
  ::google::protobuf::Struct stored_input;
  if (auto parsed = parse_json(existing.input_json_, stored_input, "parse idempotent workflow input"); !parsed) {
    return std::unexpected(std::move(parsed.error()));
  }
  return ::google::protobuf::util::MessageDifferencer::Equivalent(stored_input, request.input());
}

/** @brief Return true when @p event_type is one of the four terminal run event types. */
constexpr auto is_terminal_event(std::string_view event_type) noexcept -> bool {
  return event_type == "workflow.completed" || event_type == "workflow.failed" || event_type == "workflow.cancelled" ||
         event_type == "workflow.nondeterministic";
}

constexpr auto is_terminal_status(store::run_status status) noexcept -> bool {
  return status == store::run_status::completed || status == store::run_status::failed ||
         status == store::run_status::cancelled || status == store::run_status::nondeterministic;
}

} // namespace

error::error(error_code code, std::string message) : _code(code), _message(std::move(message)) {
}

auto error::code() const noexcept -> error_code {
  return _code;
}

auto error::message() const noexcept -> std::string_view {
  return _message;
}

auto error::detail() const -> error_detail {
  error_detail result;
  result.set_code(protobuf_error_code(_code));
  result.set_message(_message);
  return result;
}

run_service::run_service(store::workflow_repository& repository, clock_source clock, notify::run_notifier* notifier,
                         std::chrono::milliseconds poll_interval)
    : _repository(std::addressof(repository)), _clock(std::move(clock)), _notifier(notifier), _poll_interval(poll_interval) {
  if (!_clock) {
    _clock = [] { return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()); };
  }
}

auto run_service::start_run(const start_run_request& request) -> std::expected<start_run_response, error> {
  if (request.request_id().empty()) {
    return std::unexpected(error(error_code::invalid_argument, "request_id is required"));
  }
  if (request.workflow_definition_id().empty()) {
    return std::unexpected(error(error_code::invalid_argument, "workflow_definition_id is required"));
  }
  const auto auto_resume = request.has_auto_resume() ? request.auto_resume() : true;

  const auto existing_response = [this, &request,
                                  auto_resume](const store::workflow_run& existing) -> std::expected<start_run_response, error> {
    auto equivalent = equivalent_start(existing, request, auto_resume);
    if (!equivalent) {
      return std::unexpected(std::move(equivalent.error()));
    }
    if (!*equivalent) {
      return std::unexpected(error(error_code::conflict, "request_id was already used with different run semantics"));
    }
    auto run = protobuf_run(*_repository, existing);
    if (!run) {
      return std::unexpected(std::move(run.error()));
    }
    start_run_response response;
    *response.mutable_run() = std::move(*run);
    return response;
  };

  auto existing = _repository->run(request.request_id());
  if (!existing) {
    return std::unexpected(service_error(std::move(existing.error())));
  }
  if (*existing) {
    return existing_response(**existing);
  }

  auto definition = _repository->definition(request.workflow_definition_id());
  if (!definition) {
    return std::unexpected(service_error(std::move(definition.error())));
  }
  if (!*definition) {
    return std::unexpected(error(error_code::not_found, "workflow definition does not exist"));
  }

  auto input_json = message_json(request.input());
  if (!input_json) {
    return std::unexpected(std::move(input_json.error()));
  }
  ::centurion::v1::RunStartedEvent started;
  *started.mutable_workflow() = protobuf_definition(**definition);
  *started.mutable_input()    = request.input();
  auto started_json           = message_json(started);
  if (!started_json) {
    return std::unexpected(std::move(started_json.error()));
  }

  const auto created_at = _clock();
  auto       created    = _repository->create_run(store::new_workflow_run{
      .id_                    = request.request_id(),
      .definition_id_         = request.workflow_definition_id(),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = std::move(*input_json),
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = auto_resume,
      .event_id_              = request.request_id(),
      .correlation_id_        = request.request_id(),
      .started_payload_json_  = std::move(*started_json),
      .created_at_            = created_at,
  });
  if (!created && created.error().code() == store::error_code::already_exists) {
    auto raced = _repository->run(request.request_id());
    if (!raced) {
      return std::unexpected(service_error(std::move(raced.error())));
    }
    if (*raced) {
      return existing_response(**raced);
    }
  }
  if (!created) {
    return std::unexpected(service_error(std::move(created.error())));
  }

  auto run = protobuf_run(*_repository, *created);
  if (!run) {
    return std::unexpected(std::move(run.error()));
  }
  start_run_response response;
  *response.mutable_run() = std::move(*run);
  return response;
}

auto run_service::get_run(const get_run_request& request) const -> std::expected<get_run_response, error> {
  if (request.run_id().empty()) {
    return std::unexpected(error(error_code::invalid_argument, "run_id is required"));
  }
  auto stored = _repository->run(request.run_id());
  if (!stored) {
    return std::unexpected(service_error(std::move(stored.error())));
  }
  if (!*stored) {
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  }
  auto run = protobuf_run(*_repository, **stored);
  if (!run) {
    return std::unexpected(std::move(run.error()));
  }
  get_run_response response;
  *response.mutable_run() = std::move(*run);
  return response;
}

auto run_service::watch_run(const watch_run_request& request) const -> std::expected<std::vector<watch_run_response>, error> {
  if (request.run_id().empty()) {
    return std::unexpected(error(error_code::invalid_argument, "run_id is required"));
  }
  if (!request.replay_only()) {
    // Delegate to follow_run with a collecting sink.  Blocks until the run
    // reaches a terminal state.  Documented as buffering; intended for
    // short-lived runs.
    std::vector<watch_run_response> collected;
    std::stop_source                follow_stop;
    auto                            followed =
        follow_run(request, [&collected](const watch_run_response& r) { collected.push_back(r); }, follow_stop.get_token());
    if (!followed) {
      return std::unexpected(std::move(followed.error()));
    }
    return collected;
  }
  auto run = _repository->run(request.run_id());
  if (!run) {
    return std::unexpected(service_error(std::move(run.error())));
  }
  if (!*run) {
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  }
  auto stored_events = _repository->events(request.run_id(), request.after_sequence());
  if (!stored_events) {
    return std::unexpected(service_error(std::move(stored_events.error())));
  }

  std::vector<watch_run_response> responses;
  responses.reserve(stored_events->size());
  for (const auto& stored_event : *stored_events) {
    auto event = protobuf_event(stored_event);
    if (!event) {
      return std::unexpected(std::move(event.error()));
    }
    auto& response            = responses.emplace_back();
    *response.mutable_event() = std::move(*event);
  }
  return responses;
}

auto run_service::follow_run(const watch_run_request& request, const event_sink& sink, std::stop_token stop) const
    -> std::expected<void, error> {
  if (request.run_id().empty()) {
    return std::unexpected(error(error_code::invalid_argument, "run_id is required"));
  }
  if (!sink) {
    return std::unexpected(error(error_code::invalid_argument, "event sink is required"));
  }
  if (_notifier == nullptr && _poll_interval <= std::chrono::milliseconds::zero()) {
    return std::unexpected(error(error_code::invalid_argument, "poll interval must be positive"));
  }
  // Validate the run exists BEFORE any sink call (not_found/invalid_argument
  // must be returned without invoking the sink — scenario 1506).
  auto run_check = _repository->run(request.run_id());
  if (!run_check) {
    return std::unexpected(service_error(std::move(run_check.error())));
  }
  if (!*run_check) {
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  }

  // Establish the per-run subscription BEFORE the initial store replay.
  // This is load-bearing: a publish that arrives during or immediately after
  // the initial replay updates the HWM while the subscription is active, so
  // the subsequent wait() call returns immediately rather than blocking until
  // the next independent hint.  See run_notifier::wait() Doxygen for the full
  // usage contract.
  std::optional<notify::registration> run_reg;
  if (_notifier != nullptr) {
    run_reg = _notifier->subscribe_run(request.run_id(), [](std::string_view, std::uint64_t) {});
  }

  std::uint64_t cursor = request.after_sequence();

  while (true) {
    if (stop.stop_requested()) {
      return {};
    }

    auto stored_events = _repository->events(request.run_id(), cursor);
    if (!stored_events) {
      return std::unexpected(service_error(std::move(stored_events.error())));
    }

    for (const auto& stored_event : *stored_events) {
      if (stop.stop_requested()) {
        return {};
      }
      auto event_proto = protobuf_event(stored_event);
      if (!event_proto) {
        return std::unexpected(std::move(event_proto.error()));
      }
      watch_run_response response;
      *response.mutable_event() = std::move(*event_proto);
      sink(response);
      cursor = stored_event.sequence_;
      if (is_terminal_event(stored_event.event_type_)) {
        return {};
      }
    }

    if (stop.stop_requested()) {
      return {};
    }

    // A caller may resume from a cursor that already includes the terminal
    // event. In that case there is nothing to deliver and no future commit to
    // wake a notifier or polling follower, so terminate from the projection.
    auto current = _repository->run(request.run_id());
    if (!current) {
      return std::unexpected(service_error(std::move(current.error())));
    }
    if (!*current) {
      return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
    }
    if (is_terminal_status((**current).status_) && (**current).last_event_sequence_ <= cursor) {
      return {};
    }

    if (_notifier != nullptr) {
      // Hint-driven: block until a hint arrives for this run or stop is requested.
      auto hint = _notifier->wait(request.run_id(), cursor, stop);
      if (!hint.has_value()) {
        // Stop requested or notifier quiesced — exit cleanly.
        return {};
      }
    } else {
      // Poll fallback: sleep for the configured interval in short chunks so
      // that stop requests are honoured promptly without requiring a
      // condition-variable / stop_callback setup.
      auto remaining = _poll_interval;
      while (remaining > std::chrono::milliseconds::zero() && !stop.stop_requested()) {
        const auto chunk = std::min(remaining, std::chrono::milliseconds{5});
        std::this_thread::sleep_for(chunk);
        remaining -= chunk;
      }
      if (stop.stop_requested()) {
        return {};
      }
    }
  }
}

} // namespace centurion::service
