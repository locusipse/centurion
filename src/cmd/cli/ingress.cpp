#include "ingress.hpp"

#include <format>
#include <google/protobuf/util/json_util.h>
#include <run_service.hpp>
#include <utility>

// import centurion.notify is required for module-attached symbol mangling:
// run_service::run_service() takes a `notify::run_notifier*` parameter, and
// without importing the module that owns the type, the mangled name in this
// TU does not match the compiled symbol in libcenturion_service.a (same root
// cause that was diagnosed in iteration 1 of this cycle). This import is NOT
// unused; removing it causes a linker error.
import centurion.notify;
import centurion.store;

// Plain (non-module) translation unit: it may freely `import centurion.store`
// and `#include` generated Protobuf headers, which do not compile inside a
// named-module interface with the pinned toolchain. It bridges the CLI's
// std-only dispatch surface (centurion.cli) to the embedded
// `centurion::service::run_service`, the same pattern `centurion::daemon`
// uses for its ingress.{hpp,cpp}.

namespace centurion::cli {
namespace {

// The builtin `fake.echo` workflow definition's identity and the UUIDv7
// bit-layout are shared with `src/cmd/daemon/app.cpp` (and both modules' test
// fixtures) via `centurion::store::builtin_workflow_definition_id` and
// `centurion::store::uuid_v7_source` — see task 5002.

/** @brief Generate a fresh UUIDv7 request id when the operator did not supply one. */
auto generate_request_id() -> std::string {
  store::uuid_v7_source identifiers;
  return identifiers();
}

/**
 * @brief Map the service error taxonomy onto the CLI's exit-code buckets (Decision 659).
 *
 * First stage of the two-stage mapping documented in full on
 * `exit_code_for(service::error_code)` (ingress.hpp); this stage alone is
 * exhaustive over `service::error_code` (no `default:` case, so a new member
 * fails the build under `-Wswitch -Werror`) and is reused by both
 * `exit_code_for(service::error_code)` below and every service call site in
 * this file that needs the intermediate `ingress_error_code` bucket to build
 * an `ingress_error`.
 */
auto classify(service::error_code code) noexcept -> ingress_error_code {
  switch (code) {
  case service::error_code::invalid_argument:
    return ingress_error_code::invalid_argument;
  case service::error_code::not_found:
    return ingress_error_code::not_found;
  case service::error_code::already_exists:
  case service::error_code::conflict:
    return ingress_error_code::conflict;
  case service::error_code::failed_precondition:
    return ingress_error_code::failed_precondition;
  case service::error_code::internal:
    return ingress_error_code::internal;
  }
  std::unreachable();
}

auto migrate_only_hint(const std::filesystem::path& database_path) -> std::string {
  return std::format("run `centuriond --migrate-only --database {}` first", database_path.string());
}

/** @brief Serialize a Protobuf message to canonical single-line JSON with proto field names preserved. */
template <typename Message>
auto serialize_json(const Message& message) -> std::optional<std::string> {
  ::google::protobuf::util::JsonPrintOptions options;
  options.preserve_proto_field_names = true;
  std::string json;
  if (const auto status = ::google::protobuf::util::MessageToJsonString(message, &json, options); !status.ok()) {
    return std::nullopt;
  }
  return json;
}

/** @brief Stable event-type discriminator string for one committed RunEvent (mirrors store event_type_ values). */
auto event_type_name(const ::centurion::v1::RunEvent& event) -> std::string_view {
  switch (event.payload_case()) {
  case ::centurion::v1::RunEvent::kStarted:
    return "workflow.started";
  case ::centurion::v1::RunEvent::kStatusChanged:
    return "workflow.status_changed";
  case ::centurion::v1::RunEvent::kCompleted:
    return "workflow.completed";
  case ::centurion::v1::RunEvent::kFailed:
    return "workflow.failed";
  case ::centurion::v1::RunEvent::kCancelled:
    return "workflow.cancelled";
  case ::centurion::v1::RunEvent::kActivityScheduled:
    return "activity.scheduled";
  case ::centurion::v1::RunEvent::kActivityCompleted:
    return "activity.completed";
  case ::centurion::v1::RunEvent::kActivityRetryScheduled:
    return "activity.retry_scheduled";
  case ::centurion::v1::RunEvent::kActivityFailed:
    return "activity.failed";
  case ::centurion::v1::RunEvent::kActivityReconciliationRequired:
    return "activity.reconciliation_required";
  case ::centurion::v1::RunEvent::kActivityCancelled:
    return "activity.cancelled";
  case ::centurion::v1::RunEvent::PAYLOAD_NOT_SET:
    return "unknown";
  }
  return "unknown";
}

} // namespace

auto exit_code_for(ingress_error_code code) noexcept -> int {
  switch (code) {
  case ingress_error_code::invalid_argument:
    return 2;
  case ingress_error_code::not_found:
    return 3;
  case ingress_error_code::conflict:
    return 4;
  case ingress_error_code::failed_precondition:
    return 5;
  case ingress_error_code::internal:
    return 1;
  }
  std::unreachable();
}

auto exit_code_for(service::error_code code) noexcept -> int {
  return exit_code_for(classify(code));
}

auto check_database_ready(const std::filesystem::path& database_path) -> std::expected<void, ingress_error> {
  if (!std::filesystem::exists(database_path)) {
    return std::unexpected(ingress_error{
        .code_    = ingress_error_code::failed_precondition,
        .message_ = std::format("database not found at {}: {}", database_path.string(), migrate_only_hint(database_path)),
    });
  }

  auto database = store::database::open(store::options{.path_ = database_path, .create_ = false});
  if (!database) {
    return std::unexpected(ingress_error{
        .code_    = ingress_error_code::failed_precondition,
        .message_ = std::format("cannot open database at {}: {}; {}", database_path.string(), database.error().message(),
                                 migrate_only_hint(database_path)),
    });
  }

  // The CLI never migrates (Decision 661); a cheap, harmless lookup against
  // the workflow-definitions table is enough to distinguish "schema present"
  // from "database exists but is unmigrated" without touching migrations.
  store::workflow_repository workflows(*database);
  auto                       probe = workflows.definition("00000000-0000-0000-0000-000000000000");
  if (!probe) {
    return std::unexpected(ingress_error{
        .code_    = ingress_error_code::failed_precondition,
        .message_ = std::format("database at {} is not initialized ({}); {}", database_path.string(), probe.error().message(),
                                 migrate_only_hint(database_path)),
    });
  }
  return {};
}

auto start_run(const start_run_input& input) -> std::expected<start_run_outcome, ingress_error> {
  if (auto ready = check_database_ready(input.database_path_); !ready) {
    return std::unexpected(std::move(ready.error()));
  }

  auto database = store::database::open(store::options{.path_ = input.database_path_, .create_ = false});
  if (!database) {
    return std::unexpected(ingress_error{
        .code_    = ingress_error_code::failed_precondition,
        .message_ = std::format("cannot open database at {}: {}", input.database_path_.string(), database.error().message()),
    });
  }
  store::workflow_repository workflows(*database);
  service::run_service       service(workflows);

  service::start_run_request request;
  request.set_request_id(input.request_id_.value_or(generate_request_id()));
  request.set_workflow_definition_id(input.definition_id_.value_or(std::string(store::builtin_workflow_definition_id)));
  request.set_auto_resume(true);
  if (const auto parsed = ::google::protobuf::util::JsonStringToMessage(input.input_json_, request.mutable_input()); !parsed.ok()) {
    return std::unexpected(ingress_error{
        .code_    = ingress_error_code::invalid_argument,
        .message_ = std::format("invalid --input JSON '{}': {}", input.input_json_, parsed.message()),
    });
  }

  auto started = service.start_run(request);
  if (!started) {
    return std::unexpected(ingress_error{
        .code_    = classify(started.error().code()),
        .message_ = std::string(started.error().message()),
    });
  }

  return start_run_outcome{
      .run_id_              = started->run().id(),
      .status_              = ::centurion::v1::RunStatus_Name(started->run().status()),
      .last_event_sequence_ = started->run().last_event_sequence(),
  };
}

auto show_run(const show_run_input& input) -> std::expected<show_run_outcome, ingress_error> {
  if (auto ready = check_database_ready(input.database_path_); !ready) {
    return std::unexpected(std::move(ready.error()));
  }

  auto database = store::database::open(store::options{.path_ = input.database_path_, .create_ = false});
  if (!database) {
    return std::unexpected(ingress_error{
        .code_    = ingress_error_code::failed_precondition,
        .message_ = std::format("cannot open database at {}: {}", input.database_path_.string(), database.error().message()),
    });
  }
  store::workflow_repository workflows(*database);
  service::run_service       service(workflows);

  service::get_run_request request;
  request.set_run_id(input.run_id_);
  auto got = service.get_run(request);
  if (!got) {
    return std::unexpected(ingress_error{
        .code_    = classify(got.error().code()),
        .message_ = std::string(got.error().message()),
    });
  }

  const auto& run = got->run();
  auto        input_json = serialize_json(run.input());
  if (!input_json) {
    return std::unexpected(ingress_error{
        .code_    = ingress_error_code::internal,
        .message_ = "serialize run input to JSON failed",
    });
  }

  show_run_outcome outcome{
      .run_id_              = run.id(),
      .status_              = ::centurion::v1::RunStatus_Name(run.status()),
      .input_json_          = std::move(*input_json),
      .result_json_         = std::nullopt,
      .error_json_          = std::nullopt,
      .last_event_sequence_ = run.last_event_sequence(),
  };

  if (run.has_result()) {
    auto result_json = serialize_json(run.result());
    if (!result_json) {
      return std::unexpected(ingress_error{
          .code_    = ingress_error_code::internal,
          .message_ = "serialize run result to JSON failed",
      });
    }
    outcome.result_json_ = std::move(*result_json);
  }
  if (run.has_error()) {
    auto error_json = serialize_json(run.error());
    if (!error_json) {
      return std::unexpected(ingress_error{
          .code_    = ingress_error_code::internal,
          .message_ = "serialize run error to JSON failed",
      });
    }
    outcome.error_json_ = std::move(*error_json);
  }

  return outcome;
}

auto watch_run(const watch_run_input& input, const watch_run_line_sink& sink, std::stop_token stop)
    -> std::expected<void, ingress_error> {
  if (auto ready = check_database_ready(input.database_path_); !ready) {
    return std::unexpected(std::move(ready.error()));
  }

  auto database = store::database::open(store::options{.path_ = input.database_path_, .create_ = false});
  if (!database) {
    return std::unexpected(ingress_error{
        .code_    = ingress_error_code::failed_precondition,
        .message_ = std::format("cannot open database at {}: {}", input.database_path_.string(), database.error().message()),
    });
  }
  store::workflow_repository workflows(*database);
  // No in-process notifier is attached: the CLI opens its own connection
  // against a database that may be shared with a separately running daemon,
  // so follow_run falls back to polling at input.poll_interval_ (tech spec
  // "Concepts / Follow"; Q795: 250 ms default, flag-overridable).
  service::run_service service(workflows, service::clock_source{}, nullptr, input.poll_interval_);

  service::watch_run_request request;
  request.set_run_id(input.run_id_);
  request.set_after_sequence(input.after_sequence_);
  request.set_replay_only(false);

  auto followed = service.follow_run(
      request,
      [&sink](const service::watch_run_response& response) {
        const auto& event = response.event();
        watch_run_line line{
            .sequence_     = event.sequence(),
            .event_type_   = std::string(event_type_name(event)),
            .payload_json_ = serialize_json(event).value_or(std::string{}),
        };
        sink(line);
      },
      std::move(stop));

  if (!followed) {
    return std::unexpected(ingress_error{
        .code_    = classify(followed.error().code()),
        .message_ = std::string(followed.error().message()),
    });
  }
  return {};
}

} // namespace centurion::cli
