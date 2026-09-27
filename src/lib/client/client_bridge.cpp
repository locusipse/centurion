/**
 * @file
 * @brief Implements the `centurion::client::bridge` seam behind `centurion.client` (`client_bridge.hpp`).
 *
 * Plain (non-module) translation unit: it reaches generated Protobuf/gRPC headers directly, which do not compile
 * inside a C++ module unit on the pinned toolchain (see `docs/transport.md`'s "invariant that shapes everything").
 * `client.cpp` is the module implementation unit of `centurion.client` that forwards each exported function here --
 * the same plain-header-crosses-the-module-boundary split `src/lib/daemon_model/model_refresh.cppm` uses with
 * `chat_prerequisites.hpp`. `centurion.protocol`'s `protocol_bridge.cpp` exposes only `extern "C"` primitives and
 * shares no rich C++ types, so it sidesteps this purview problem rather than solving it.
 * @see client_bridge.hpp
 * @see client.cpp
 * @see client.cppm
 */
#include "client_bridge.hpp"

#include "centurion/v1/common.pb.h"
#include "centurion/v1/interaction.grpc.pb.h"
#include "centurion/v1/run.grpc.pb.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <google/protobuf/util/json_util.h>
#include <grpcpp/grpcpp.h>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

import centurion.config;
import centurion.crypto;
import centurion.identity;

namespace centurion::client::bridge {
namespace {

auto internal(std::string message) -> error {
  return {.code_ = error_code::internal, .message_ = std::move(message)};
}

// The exact refusal `rpc_semantics.cpp::capability_refusal` emits for the
// non-console bundle surface. Matching it precisely is what lets
// `probe_bundle_capability` tell "this deployment never armed the bundle
// surface" apart from any other `unavailable` (a draining host, for example)
// without guessing from the proto declaration.
constexpr std::string_view bundle_capability_message = "required capability centurion.workflow.bundles is not advertised";

auto classify(const ::grpc::Status& status) -> error {
  error_code code = error_code::internal;
  switch (status.error_code()) {
  case ::grpc::StatusCode::UNAUTHENTICATED:
    code = error_code::unauthenticated;
    break;
  case ::grpc::StatusCode::PERMISSION_DENIED:
    code = error_code::permission_denied;
    break;
  case ::grpc::StatusCode::INVALID_ARGUMENT:
    code = error_code::invalid_argument;
    break;
  case ::grpc::StatusCode::NOT_FOUND:
    code = error_code::not_found;
    break;
  case ::grpc::StatusCode::ALREADY_EXISTS:
    code = error_code::already_exists;
    break;
  case ::grpc::StatusCode::ABORTED:
    // The gRPC status *code* collapses the service's distinct `conflict` and
    // `aborted` classifications onto the same `ABORTED` value
    // (`unix_listener.cpp::to_status_code` and its per-transport copies --
    // see `tls_listener.cpp` and `inprocess_server.cpp` -- none of them
    // encode the distinction into the status code itself). The distinction
    // is not lost on the wire, though: every listener also serializes the
    // service's `ErrorDetail` (with its own `code` and `retryable` fields)
    // into `grpc::Status::error_details()`. Decode it below so `conflict`
    // (never retryable) is not merged into `aborted` (retryable).
    code = error_code::aborted;
    break;
  case ::grpc::StatusCode::FAILED_PRECONDITION:
    code = error_code::failed_precondition;
    break;
  case ::grpc::StatusCode::RESOURCE_EXHAUSTED:
    code = error_code::resource_exhausted;
    break;
  case ::grpc::StatusCode::UNAVAILABLE:
    code = error_code::unavailable;
    break;
  case ::grpc::StatusCode::DEADLINE_EXCEEDED:
    code = error_code::deadline_exceeded;
    break;
  case ::grpc::StatusCode::CANCELLED:
    code = error_code::cancelled;
    break;
  case ::grpc::StatusCode::UNIMPLEMENTED:
    // Synthesized by gRPC's C-core only for a method belonging to no
    // registered service at all (see unix_listener.cpp's arming note and
    // `answer_interaction`'s documented contract). Reported distinctly so a
    // caller never confuses "this transport never wired this service" with
    // an ordinary internal failure.
    code = error_code::unimplemented;
    break;
  default:
    break;
  }
  if (code == error_code::aborted) {
    // Recover the `conflict` vs. `aborted` distinction the gRPC status code
    // discards: every listener (`unix_listener.cpp`, `tls_listener.cpp`,
    // `inprocess_server.cpp`) serializes the service's `ErrorDetail` into
    // `error_details()`. A conflict is never retryable with the same input
    // (ADR-0047); only report it as such when the detail actually says so --
    // an absent or unparseable detail leaves `aborted`, the honest fallback.
    if (::centurion::v1::ErrorDetail detail;
        detail.ParseFromString(status.error_details()) && detail.code() == ::centurion::v1::ERROR_CODE_CONFLICT) {
      code = error_code::conflict;
    }
  }
  return {.code_ = code, .message_ = status.error_message().empty() ? "gRPC call failed" : status.error_message()};
}

auto read_file(const std::filesystem::path& path) -> std::expected<std::string, error> {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return std::unexpected(internal(std::format("cannot read client credential reference {}", path.string())));
  }
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

auto valid_unix_target(std::string_view target) -> bool {
  if (!target.starts_with("unix:/") || target.starts_with("unix://")) {
    return false;
  }
  const std::filesystem::path path(target.substr(std::string_view("unix:").size()));
  return path.is_absolute() && path.has_filename() && path.lexically_normal() == path;
}

auto channel_for(const endpoint& target) -> std::expected<std::shared_ptr<::grpc::Channel>, error> {
  std::shared_ptr<::grpc::ChannelCredentials> credentials;
  if (target.tls_) {
    auto roots       = read_file(target.trust_roots_);
    auto certificate = read_file(target.certificate_);
    auto key         = read_file(target.private_key_);
    if (!roots || !certificate || !key) {
      return std::unexpected(!roots ? roots.error() : !certificate ? certificate.error() : key.error());
    }
    ::grpc::SslCredentialsOptions options;
    options.pem_root_certs  = std::move(*roots);
    options.pem_cert_chain  = std::move(*certificate);
    options.pem_private_key = std::move(*key);
    credentials             = ::grpc::SslCredentials(options);
  } else {
    if (!valid_unix_target(target.target_)) {
      return std::unexpected(error{
          .code_    = error_code::invalid_argument,
          .message_ = "insecure gRPC endpoints require a canonical unix:/absolute/socket-path target",
      });
    }
    credentials = ::grpc::InsecureChannelCredentials();
  }
  if (!credentials) {
    return std::unexpected(internal("failed to construct gRPC channel credentials"));
  }
  return ::grpc::CreateChannel(target.target_, std::move(credentials));
}

auto set_deadline(::grpc::ClientContext& context, std::chrono::milliseconds deadline) -> void {
  context.set_deadline(std::chrono::system_clock::now() + deadline);
}

auto serialize_json(const ::google::protobuf::Message& message) -> std::expected<std::string, error> {
  ::google::protobuf::util::JsonPrintOptions options;
  options.preserve_proto_field_names = true;
  std::string output;
  const auto  status = ::google::protobuf::util::MessageToJsonString(message, &output, options);
  if (!status.ok()) {
    return std::unexpected(internal(std::format("serialize Protobuf JSON failed: {}", status.message())));
  }
  return output;
}

auto next_request_id(const std::optional<std::string>& requested) -> std::string {
  static crypto::uuid_v7_source identifiers;
  return requested.value_or(identifiers());
}

auto to_run_snapshot(const ::centurion::v1::Run& run) -> std::expected<run_snapshot, error> {
  auto input = serialize_json(run.input());
  if (!input)
    return std::unexpected(input.error());
  run_snapshot result{.run_id_              = run.id(),
                      .status_              = ::centurion::v1::RunStatus_Name(run.status()),
                      .input_json_          = std::move(*input),
                      .result_json_         = std::nullopt,
                      .error_json_          = std::nullopt,
                      .last_event_sequence_ = run.last_event_sequence()};
  if (run.has_result()) {
    auto value = serialize_json(run.result());
    if (!value)
      return std::unexpected(value.error());
    result.result_json_ = std::move(*value);
  }
  if (run.has_error()) {
    auto value = serialize_json(run.error());
    if (!value)
      return std::unexpected(value.error());
    result.error_json_ = std::move(*value);
  }
  return result;
}

auto to_bundle_snapshot(const ::centurion::v1::WorkflowBundle& bundle) -> bundle_snapshot {
  return bundle_snapshot{.id_                     = bundle.id(),
                         .name_                   = bundle.name(),
                         .version_                = bundle.version(),
                         .qualified_name_         = bundle.qualified_name(),
                         .workflow_definition_id_ = bundle.workflow_definition_id(),
                         .input_contract_sha256_  = bundle.input_contract_sha256(),
                         .published_              = bundle.published()};
}

auto event_type_name(const ::centurion::v1::RunEvent& event) -> std::expected<std::string_view, error> {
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
  case ::centurion::v1::RunEvent::kPauseRequested:
    return "workflow.pause_requested";
  case ::centurion::v1::RunEvent::kPaused:
    return "workflow.paused";
  case ::centurion::v1::RunEvent::kResumed:
    return "workflow.resumed";
  case ::centurion::v1::RunEvent::kCancelRequested:
    return "workflow.cancel_requested";
  case ::centurion::v1::RunEvent::kInteractionRequested:
    return "interaction.requested";
  case ::centurion::v1::RunEvent::kInteractionAnswered:
    return "interaction.answered";
  case ::centurion::v1::RunEvent::kInteractionTerminal: {
    switch (event.interaction_terminal().status()) {
    case ::centurion::v1::INTERACTION_STATUS_EXPIRED:
      return "interaction.expired";
    case ::centurion::v1::INTERACTION_STATUS_CANCELLED:
      return "interaction.cancelled";
    case ::centurion::v1::INTERACTION_STATUS_UNSPECIFIED:
    case ::centurion::v1::INTERACTION_STATUS_PENDING:
    case ::centurion::v1::INTERACTION_STATUS_ANSWERED:
      return std::unexpected(internal("daemon returned a non-terminal interaction status in a terminal event"));
    case ::centurion::v1::InteractionStatus_INT_MIN_SENTINEL_DO_NOT_USE_:
    case ::centurion::v1::InteractionStatus_INT_MAX_SENTINEL_DO_NOT_USE_:
      return std::unexpected(internal("daemon returned an unknown interaction status in a terminal event"));
    }
    return std::unexpected(internal("daemon returned an unknown interaction status in a terminal event"));
  }
  case ::centurion::v1::RunEvent::kTimerCancelled:
    return "timer.cancelled";
  case ::centurion::v1::RunEvent::PAYLOAD_NOT_SET:
    return "unknown";
  }
  return "unknown";
}

auto event_status(const ::centurion::v1::RunEvent& event) -> std::optional<std::string> {
  switch (event.payload_case()) {
  case ::centurion::v1::RunEvent::kStarted:
    return ::centurion::v1::RunStatus_Name(::centurion::v1::RUN_STATUS_PENDING);
  case ::centurion::v1::RunEvent::kStatusChanged:
    return ::centurion::v1::RunStatus_Name(event.status_changed().current_status());
  case ::centurion::v1::RunEvent::kCompleted:
    return ::centurion::v1::RunStatus_Name(::centurion::v1::RUN_STATUS_COMPLETED);
  case ::centurion::v1::RunEvent::kFailed:
    return ::centurion::v1::RunStatus_Name(::centurion::v1::RUN_STATUS_FAILED);
  case ::centurion::v1::RunEvent::kCancelled:
    return ::centurion::v1::RunStatus_Name(::centurion::v1::RUN_STATUS_CANCELLED);
  case ::centurion::v1::RunEvent::kPaused:
    return ::centurion::v1::RunStatus_Name(::centurion::v1::RUN_STATUS_PAUSED);
  case ::centurion::v1::RunEvent::kResumed:
    return ::centurion::v1::RunStatus_Name(::centurion::v1::RUN_STATUS_RUNNABLE);
  default:
    return std::nullopt;
  }
}

} // namespace

auto resolve_endpoint(std::optional<std::filesystem::path> config_directory_override) -> std::expected<endpoint, error> {
  auto layout = config::resolve_paths(std::move(config_directory_override));
  if (!layout)
    return std::unexpected(internal(std::string(layout.error().message())));
  auto settings = config::load_client_settings(*layout);
  if (!settings) {
    return std::unexpected(error{.code_ = error_code::invalid_argument, .message_ = std::string(settings.error().message())});
  }
  if (settings->transport_ == config::client_transport::loopback) {
    return std::unexpected(error{.code_    = error_code::failed_precondition,
                                 .message_ = "client.json selects loopback; no gRPC endpoint is configured"});
  }
  return endpoint{.target_      = *settings->target_,
                  .deadline_    = settings->deadline_,
                  .tls_         = settings->transport_ == config::client_transport::tls,
                  .trust_roots_ = settings->trust_roots_,
                  .certificate_ = settings->certificate_,
                  .private_key_ = settings->private_key_};
}

auto start_run(const endpoint& target, const start_run_input& input) -> std::expected<run_snapshot, error> {
  auto channel = channel_for(target);
  if (!channel)
    return std::unexpected(channel.error());
  auto                             stub = ::centurion::v1::RunService::NewStub(*channel);
  ::centurion::v1::StartRunRequest request;
  request.set_request_id(next_request_id(input.request_id_));
  request.set_workflow_definition_id(input.definition_id_.value_or(std::string(identity::builtin_workflow_definition_id)));
  request.set_auto_resume(true);
  if (const auto parsed = ::google::protobuf::util::JsonStringToMessage(input.input_json_, request.mutable_input());
      !parsed.ok()) {
    // The rejected text is not echoed into the message: input JSON may carry a
    // credential the caller intended to keep out of diagnostics, and a parse
    // failure is not license to place it in one anyway.
    return std::unexpected(
        error{.code_ = error_code::invalid_argument, .message_ = std::format("invalid input JSON: {}", parsed.message())});
  }
  ::grpc::ClientContext context;
  set_deadline(context, target.deadline_);
  ::centurion::v1::StartRunResponse response;
  const auto                        status = stub->StartRun(&context, request, &response);
  if (!status.ok())
    return std::unexpected(classify(status));
  return to_run_snapshot(response.run());
}

auto start_bundle_run(const endpoint& target, const start_bundle_run_input& input)
    -> std::expected<start_bundle_run_outcome, error> {
  auto channel = channel_for(target);
  if (!channel)
    return std::unexpected(channel.error());
  auto                                   stub = ::centurion::v1::RunService::NewStub(*channel);
  ::centurion::v1::StartBundleRunRequest request;
  request.set_request_id(next_request_id(input.request_id_));
  request.set_bundle_name(input.bundle_name_);
  request.set_bundle_version(input.bundle_version_);
  request.set_use_published_version(input.use_published_version_);
  if (input.auto_resume_)
    request.set_auto_resume(*input.auto_resume_);
  if (const auto parsed = ::google::protobuf::util::JsonStringToMessage(input.input_json_, request.mutable_input());
      !parsed.ok()) {
    // The rejected text is not echoed into the message: input JSON may carry a
    // credential the caller intended to keep out of diagnostics, and a parse
    // failure is not license to place it in one anyway.
    return std::unexpected(
        error{.code_ = error_code::invalid_argument, .message_ = std::format("invalid input JSON: {}", parsed.message())});
  }
  ::grpc::ClientContext context;
  set_deadline(context, target.deadline_);
  ::centurion::v1::StartBundleRunResponse response;
  const auto                              status = stub->StartBundleRun(&context, request, &response);
  if (!status.ok())
    return std::unexpected(classify(status));
  auto run = to_run_snapshot(response.run());
  if (!run)
    return std::unexpected(run.error());
  return start_bundle_run_outcome{.run_ = std::move(*run), .bundle_ = to_bundle_snapshot(response.bundle())};
}

auto list_workflow_bundles(const endpoint& target, const list_workflow_bundles_input& input)
    -> std::expected<list_workflow_bundles_outcome, error> {
  auto channel = channel_for(target);
  if (!channel)
    return std::unexpected(channel.error());
  auto                                        stub = ::centurion::v1::RunService::NewStub(*channel);
  ::centurion::v1::ListWorkflowBundlesRequest request;
  request.mutable_page()->set_page_size(input.page_size_);
  request.mutable_page()->set_page_token(input.page_token_);
  ::grpc::ClientContext context;
  set_deadline(context, target.deadline_);
  ::centurion::v1::ListWorkflowBundlesResponse response;
  const auto                                   status = stub->ListWorkflowBundles(&context, request, &response);
  if (!status.ok())
    return std::unexpected(classify(status));
  list_workflow_bundles_outcome outcome{.bundles_ = {}, .next_page_token_ = response.page().next_page_token()};
  outcome.bundles_.reserve(static_cast<std::size_t>(response.bundles_size()));
  for (const auto& bundle : response.bundles())
    outcome.bundles_.push_back(to_bundle_snapshot(bundle));
  return outcome;
}

auto probe_bundle_capability(const endpoint& target) -> std::expected<capability_readiness, error> {
  // ListWorkflowBundles is a read with a small bound (`rpc_semantics.cpp`), so
  // a page of size 1 is a cheap negotiation probe: it needs no bundle to
  // exist and mutates nothing. The Unix listener routes no `Health.Check`
  // (`docs/transport.md`), so this is the honest, transport-appropriate
  // negotiation this client has, rather than a call this client cannot make.
  auto probed = bridge::list_workflow_bundles(target, {.page_size_ = 1U, .page_token_ = {}});
  if (probed)
    return capability_readiness::ready;
  const auto& failure = probed.error();
  if (failure.code_ == error_code::unavailable && failure.message_ == bundle_capability_message)
    return capability_readiness::unsupported;
  return std::unexpected(failure);
}

auto list_run_executions(const endpoint& target, const list_run_executions_input& input)
    -> std::expected<list_run_executions_outcome, error> {
  auto channel = channel_for(target);
  if (!channel)
    return std::unexpected(channel.error());
  auto                                      stub = ::centurion::v1::RunService::NewStub(*channel);
  ::centurion::v1::ListRunExecutionsRequest request;
  request.set_run_id(input.run_id_);
  request.mutable_page()->set_page_size(input.page_size_);
  request.mutable_page()->set_page_token(input.page_token_);
  ::grpc::ClientContext context;
  set_deadline(context, target.deadline_);
  ::centurion::v1::ListRunExecutionsResponse response;
  const auto                                 status = stub->ListRunExecutions(&context, request, &response);
  if (!status.ok())
    return std::unexpected(classify(status));
  const auto milliseconds = [](const ::google::protobuf::Timestamp& at) { return at.seconds() * 1000 + at.nanos() / 1'000'000; };
  const auto optional     = [](bool present, const std::string& value) {
    return present ? std::optional<std::string>{value} : std::nullopt;
  };
  list_run_executions_outcome outcome{.executions_ = {}, .next_page_token_ = response.page().next_page_token()};
  outcome.executions_.reserve(static_cast<std::size_t>(response.executions_size()));
  for (const auto& row : response.executions()) {
    outcome.executions_.push_back(run_execution{
        .execution_id_            = row.execution_id(),
        .activity_id_             = row.activity_id(),
        .attempt_id_              = row.attempt_id(),
        .workspace_id_            = optional(row.has_workspace_id(), row.workspace_id()),
        .kind_                    = row.kind(),
        .policy_entry_            = row.policy_entry(),
        .policy_digest_           = row.policy_digest(),
        .vendor_                  = optional(row.has_vendor(), row.vendor()),
        .model_                   = optional(row.has_model(), row.model()),
        .process_group_           = optional(row.has_process_group(), row.process_group()),
        .started_at_ms_           = milliseconds(row.started_at()),
        .completed_at_ms_         = row.has_completed_at() ? std::optional{milliseconds(row.completed_at())} : std::nullopt,
        .terminal_class_          = optional(row.has_terminal_class(), row.terminal_class()),
        .exit_status_             = row.has_exit_status() ? std::optional{row.exit_status()} : std::nullopt,
        .termination_signal_      = row.has_termination_signal() ? std::optional{row.termination_signal()} : std::nullopt,
        .standard_output_bytes_   = row.standard_output_bytes(),
        .standard_error_bytes_    = row.standard_error_bytes(),
        .output_truncated_        = row.output_truncated(),
        .error_truncated_         = row.error_truncated(),
        .termination_unconfirmed_ = row.termination_unconfirmed(),
        .usage_json_              = optional(row.has_usage_json(), row.usage_json()),
        .transcript_artifact_id_  = optional(row.has_transcript_artifact_id(), row.transcript_artifact_id()),
        .transcript_staged_key_   = optional(row.has_transcript_staged_key(), row.transcript_staged_key()),
        .network_access_          = row.network_access(),
    });
  }
  return outcome;
}

auto get_run(const endpoint& target, std::string_view run_id) -> std::expected<run_snapshot, error> {
  auto channel = channel_for(target);
  if (!channel)
    return std::unexpected(channel.error());
  auto                           stub = ::centurion::v1::RunService::NewStub(*channel);
  ::centurion::v1::GetRunRequest request;
  request.set_run_id(std::string(run_id));
  ::grpc::ClientContext context;
  set_deadline(context, target.deadline_);
  ::centurion::v1::GetRunResponse response;
  const auto                      status = stub->GetRun(&context, request, &response);
  if (!status.ok())
    return std::unexpected(classify(status));
  return to_run_snapshot(response.run());
}

auto watch_run(const endpoint& target, std::string_view run_id, std::uint64_t after_sequence, const run_event_sink& sink,
               const cancellation_source& stop) -> std::expected<void, error> {
  std::uint64_t cursor                    = after_sequence;
  std::size_t   failures_without_progress = 0U;
  while (true) {
    if (stop.stop_requested())
      return {};
    auto channel = channel_for(target);
    if (!channel)
      return std::unexpected(channel.error());
    auto                             stub = ::centurion::v1::RunService::NewStub(*channel);
    ::centurion::v1::WatchRunRequest request;
    request.set_run_id(std::string(run_id));
    request.set_after_sequence(cursor);
    request.set_replay_only(false);
    request.set_include_keepalives(true);
    ::grpc::ClientContext context;
    set_deadline(context, target.deadline_);
    // Armed and disarmed at exactly the scope the former `std::stop_callback` occupied: one registration per
    // reconnect attempt, bound to that attempt's context. See `cancellation_source` for why the callback itself
    // is instantiated in `client.cpp` rather than here.
    const auto                        cancel = stop.on_stop([&context] { context.TryCancel(); });
    auto                              reader = stub->WatchRun(&context, request);
    ::centurion::v1::WatchRunResponse response;
    bool                              made_progress = false;
    while (reader->Read(&response)) {
      if (response.has_keepalive()) {
        if (response.has_event() || response.keepalive().last_sequence() != cursor) {
          context.TryCancel();
          static_cast<void>(reader->Finish());
          return std::unexpected(internal("run stream returned a keepalive with a mismatched cursor"));
        }
        continue;
      }
      if (!response.has_event()) {
        context.TryCancel();
        static_cast<void>(reader->Finish());
        return std::unexpected(internal("run stream returned an empty payload"));
      }
      const auto& event = response.event();
      if (event.sequence() <= cursor)
        continue;
      auto event_type = event_type_name(event);
      if (!event_type) {
        context.TryCancel();
        static_cast<void>(reader->Finish());
        return std::unexpected(event_type.error());
      }
      auto json = serialize_json(event);
      if (!json) {
        context.TryCancel();
        static_cast<void>(reader->Finish());
        return std::unexpected(json.error());
      }
      auto accepted = sink({.sequence_       = event.sequence(),
                            .event_type_     = std::string(*event_type),
                            .payload_json_   = std::move(*json),
                            .current_status_ = event_status(event)});
      if (!accepted) {
        context.TryCancel();
        static_cast<void>(reader->Finish());
        return std::unexpected(accepted.error());
      }
      cursor        = event.sequence();
      made_progress = true;
    }
    const auto status = reader->Finish();
    if (status.ok() || stop.stop_requested())
      return {};
    if (status.error_code() != ::grpc::StatusCode::UNAVAILABLE && status.error_code() != ::grpc::StatusCode::DEADLINE_EXCEEDED &&
        status.error_code() != ::grpc::StatusCode::RESOURCE_EXHAUSTED) {
      return std::unexpected(classify(status));
    }
    failures_without_progress = made_progress ? 0U : failures_without_progress + 1U;
    if (failures_without_progress >= 6U)
      return std::unexpected(classify(status));
    const auto backoff_step = std::min<std::size_t>(failures_without_progress, 5U);
    std::this_thread::sleep_for(std::chrono::milliseconds(25U << backoff_step));
  }
}

auto cancel_run(const endpoint& target, const cancel_run_input& input) -> std::expected<control_outcome, error> {
  auto channel = channel_for(target);
  if (!channel)
    return std::unexpected(channel.error());
  auto                              stub = ::centurion::v1::RunService::NewStub(*channel);
  ::centurion::v1::CancelRunRequest request;
  request.set_request_id(next_request_id(input.request_id_));
  request.set_console_session_id(input.console_session_id_);
  request.set_run_id(input.run_id_);
  request.set_expected_event_sequence(input.expected_event_sequence_);
  ::grpc::ClientContext context;
  set_deadline(context, target.deadline_);
  ::centurion::v1::CancelRunResponse response;
  const auto                         status = stub->CancelRun(&context, request, &response);
  if (!status.ok())
    return std::unexpected(classify(status));
  auto run = to_run_snapshot(response.result().run());
  if (!run)
    return std::unexpected(run.error());
  return control_outcome{
      .run_            = std::move(*run),
      .replayed_       = response.result().replayed(),
      .achieved_state_ = response.result().achieved_state(),
  };
}

auto answer_interaction(const endpoint& target, const answer_interaction_input& input)
    -> std::expected<answer_interaction_outcome, error> {
  auto channel = channel_for(target);
  if (!channel)
    return std::unexpected(channel.error());
  auto                                      stub = ::centurion::v1::InteractionService::NewStub(*channel);
  ::centurion::v1::AnswerInteractionRequest request;
  request.set_request_id(next_request_id(input.request_id_));
  request.set_console_session_id(input.console_session_id_);
  request.set_interaction_id(input.interaction_id_);
  request.set_answer(input.answer_);
  if (input.expected_run_sequence_)
    request.set_expected_run_sequence(*input.expected_run_sequence_);
  ::grpc::ClientContext context;
  set_deadline(context, target.deadline_);
  ::centurion::v1::AnswerInteractionResponse response;
  const auto                                 status = stub->AnswerInteraction(&context, request, &response);
  if (!status.ok())
    return std::unexpected(classify(status));
  const auto& result = response.result();
  return answer_interaction_outcome{
      .interaction_id_     = result.interaction().id(),
      .status_             = ::centurion::v1::InteractionStatus_Name(result.interaction().status()),
      .run_event_sequence_ = result.run_event_sequence(),
      .run_released_       = result.run_released(),
      .replayed_           = result.replayed(),
      .achieved_state_     = result.achieved_state(),
  };
}

} // namespace centurion::client::bridge
