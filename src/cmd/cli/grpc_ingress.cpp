#include "grpc_ingress.hpp"

#include "centurion/v1/artifact.grpc.pb.h"
#include "centurion/v1/health.grpc.pb.h"
#include "centurion/v1/run.grpc.pb.h"

#include <fstream>
#include <google/protobuf/util/json_util.h>
#include <grpcpp/grpcpp.h>
#include <thread>

import centurion.config;
import centurion.crypto;
import centurion.identity;

namespace centurion::cli {
namespace {

auto internal(std::string message) -> ingress_error {
  return {.code_ = ingress_error_code::internal, .message_ = std::move(message)};
}

auto classify(const ::grpc::Status& status) -> ingress_error {
  ingress_error_code code = ingress_error_code::internal;
  switch (status.error_code()) {
  case ::grpc::StatusCode::UNAUTHENTICATED:
    code = ingress_error_code::unauthenticated;
    break;
  case ::grpc::StatusCode::PERMISSION_DENIED:
    code = ingress_error_code::permission_denied;
    break;
  case ::grpc::StatusCode::INVALID_ARGUMENT:
    code = ingress_error_code::invalid_argument;
    break;
  case ::grpc::StatusCode::NOT_FOUND:
    code = ingress_error_code::not_found;
    break;
  case ::grpc::StatusCode::ALREADY_EXISTS:
    code = ingress_error_code::already_exists;
    break;
  case ::grpc::StatusCode::ABORTED:
    code = ingress_error_code::aborted;
    break;
  case ::grpc::StatusCode::FAILED_PRECONDITION:
    code = ingress_error_code::failed_precondition;
    break;
  case ::grpc::StatusCode::RESOURCE_EXHAUSTED:
    code = ingress_error_code::resource_exhausted;
    break;
  case ::grpc::StatusCode::UNAVAILABLE:
    code = ingress_error_code::unavailable;
    break;
  case ::grpc::StatusCode::DEADLINE_EXCEEDED:
    code = ingress_error_code::deadline_exceeded;
    break;
  case ::grpc::StatusCode::CANCELLED:
    code = ingress_error_code::cancelled;
    break;
  default:
    break;
  }
  return {.code_ = code, .message_ = status.error_message().empty() ? "gRPC call failed" : status.error_message()};
}

auto read_file(const std::filesystem::path& path) -> std::expected<std::string, ingress_error> {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return std::unexpected(internal(std::format("cannot read client credential reference {}", path.string())));
  }
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

auto channel_for(const grpc_endpoint& endpoint) -> std::expected<std::shared_ptr<::grpc::Channel>, ingress_error> {
  std::shared_ptr<::grpc::ChannelCredentials> credentials;
  if (endpoint.tls_) {
    auto roots       = read_file(endpoint.trust_roots_);
    auto certificate = read_file(endpoint.certificate_);
    auto key         = read_file(endpoint.private_key_);
    if (!roots || !certificate || !key) {
      return std::unexpected(!roots ? roots.error() : !certificate ? certificate.error() : key.error());
    }
    ::grpc::SslCredentialsOptions options;
    options.pem_root_certs  = std::move(*roots);
    options.pem_cert_chain  = std::move(*certificate);
    options.pem_private_key = std::move(*key);
    credentials             = ::grpc::SslCredentials(options);
  } else {
    credentials = ::grpc::InsecureChannelCredentials();
  }
  if (!credentials) {
    return std::unexpected(internal("failed to construct gRPC channel credentials"));
  }
  return ::grpc::CreateChannel(endpoint.target_, std::move(credentials));
}

auto set_deadline(::grpc::ClientContext& context, std::chrono::milliseconds deadline) -> void {
  context.set_deadline(std::chrono::system_clock::now() + deadline);
}

auto serialize_json(const ::google::protobuf::Message& message) -> std::expected<std::string, ingress_error> {
  std::string output;
  const auto  status = ::google::protobuf::util::MessageToJsonString(message, &output);
  if (!status.ok()) {
    return std::unexpected(internal(std::format("serialize Protobuf JSON failed: {}", status.message())));
  }
  return output;
}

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
  case ::centurion::v1::RunEvent::kInteractionTerminal:
    return "interaction.terminal";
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

auto show_outcome(const ::centurion::v1::Run& run) -> std::expected<show_run_outcome, ingress_error> {
  auto input = serialize_json(run.input());
  if (!input)
    return std::unexpected(input.error());
  show_run_outcome result{.run_id_              = run.id(),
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

} // namespace

auto service_capabilities::supports(std::string_view capability, std::uint32_t minimum_version) const -> bool {
  const auto found = versions_.find(std::string(capability));
  return found != versions_.end() && found->second >= minimum_version;
}

auto resolve_grpc_endpoint(std::optional<std::filesystem::path> config_directory_override)
    -> std::expected<grpc_endpoint, ingress_error> {
  auto layout = config::resolve_paths(std::move(config_directory_override));
  if (!layout)
    return std::unexpected(internal(std::string(layout.error().message())));
  auto settings = config::load_client_settings(*layout);
  if (!settings) {
    return std::unexpected(
        ingress_error{.code_ = ingress_error_code::invalid_argument, .message_ = std::string(settings.error().message())});
  }
  if (settings->transport_ == config::client_transport::loopback) {
    return std::unexpected(ingress_error{.code_    = ingress_error_code::failed_precondition,
                                         .message_ = "client.json selects loopback; no gRPC endpoint is configured"});
  }
  return grpc_endpoint{.target_      = *settings->target_,
                       .tls_         = settings->transport_ == config::client_transport::tls,
                       .trust_roots_ = settings->trust_roots_,
                       .certificate_ = settings->certificate_,
                       .private_key_ = settings->private_key_,
                       .deadline_    = settings->deadline_};
}

auto negotiate_grpc_capabilities(const grpc_endpoint& endpoint) -> std::expected<service_capabilities, ingress_error> {
  auto channel = channel_for(endpoint);
  if (!channel)
    return std::unexpected(channel.error());
  auto                  stub = ::centurion::v1::HealthService::NewStub(*channel);
  ::grpc::ClientContext context;
  set_deadline(context, endpoint.deadline_);
  ::centurion::v1::CheckRequest  request;
  ::centurion::v1::CheckResponse response;
  const auto                     status = stub->Check(&context, request, &response);
  if (!status.ok()) {
    auto failure = classify(status);
    if (status.error_code() == ::grpc::StatusCode::UNIMPLEMENTED) {
      failure.code_    = ingress_error_code::failed_precondition;
      failure.message_ = "selected gRPC listener does not expose HealthService; optional capabilities are unavailable";
    }
    return std::unexpected(std::move(failure));
  }
  service_capabilities result;
  result.versions_.insert(response.capabilities().begin(), response.capabilities().end());
  return result;
}

auto start_run_over_grpc(const grpc_endpoint& endpoint, const start_run_input& input)
    -> std::expected<start_run_outcome, ingress_error> {
  auto channel = channel_for(endpoint);
  if (!channel)
    return std::unexpected(channel.error());
  auto                             stub = ::centurion::v1::RunService::NewStub(*channel);
  ::centurion::v1::StartRunRequest request;
  static crypto::uuid_v7_source    identifiers;
  request.set_request_id(input.request_id_.value_or(identifiers()));
  request.set_workflow_definition_id(input.definition_id_.value_or(std::string(identity::builtin_workflow_definition_id)));
  request.set_auto_resume(true);
  if (const auto parsed = ::google::protobuf::util::JsonStringToMessage(input.input_json_, request.mutable_input());
      !parsed.ok()) {
    return std::unexpected(
        ingress_error{.code_    = ingress_error_code::invalid_argument,
                      .message_ = std::format("invalid --input JSON '{}': {}", input.input_json_, parsed.message())});
  }
  ::grpc::ClientContext context;
  set_deadline(context, endpoint.deadline_);
  ::centurion::v1::StartRunResponse response;
  const auto                        status = stub->StartRun(&context, request, &response);
  if (!status.ok())
    return std::unexpected(classify(status));
  return start_run_outcome{.run_id_              = response.run().id(),
                           .status_              = ::centurion::v1::RunStatus_Name(response.run().status()),
                           .last_event_sequence_ = response.run().last_event_sequence()};
}

auto show_run_over_grpc(const grpc_endpoint& endpoint, const show_run_input& input)
    -> std::expected<show_run_outcome, ingress_error> {
  auto channel = channel_for(endpoint);
  if (!channel)
    return std::unexpected(channel.error());
  auto                           stub = ::centurion::v1::RunService::NewStub(*channel);
  ::centurion::v1::GetRunRequest request;
  request.set_run_id(input.run_id_);
  ::grpc::ClientContext context;
  set_deadline(context, endpoint.deadline_);
  ::centurion::v1::GetRunResponse response;
  const auto                      status = stub->GetRun(&context, request, &response);
  if (!status.ok())
    return std::unexpected(classify(status));
  return show_outcome(response.run());
}

auto watch_run_over_grpc(const grpc_endpoint& endpoint, const watch_run_input& input, const watch_run_line_sink& sink,
                         std::stop_token stop) -> std::expected<void, ingress_error> {
  std::uint64_t cursor = input.after_sequence_;
  for (std::size_t attempt = 0; attempt != 6U; ++attempt) {
    if (stop.stop_requested())
      return {};
    auto channel = channel_for(endpoint);
    if (!channel)
      return std::unexpected(channel.error());
    auto                             stub = ::centurion::v1::RunService::NewStub(*channel);
    ::centurion::v1::WatchRunRequest request;
    request.set_run_id(input.run_id_);
    request.set_after_sequence(cursor);
    request.set_replay_only(false);
    if (input.console_session_id_)
      request.set_console_session_id(*input.console_session_id_);
    ::grpc::ClientContext context;
    set_deadline(context, endpoint.deadline_);
    std::stop_callback                cancel(stop, [&context] { context.TryCancel(); });
    auto                              reader = stub->WatchRun(&context, request);
    ::centurion::v1::WatchRunResponse response;
    while (reader->Read(&response)) {
      const auto& event = response.event();
      if (event.sequence() <= cursor)
        continue;
      auto json = serialize_json(event);
      if (!json)
        return std::unexpected(json.error());
      auto accepted = sink({.sequence_       = event.sequence(),
                            .event_type_     = std::string(event_type_name(event)),
                            .payload_json_   = std::move(*json),
                            .current_status_ = event_status(event)});
      if (!accepted) {
        context.TryCancel();
        static_cast<void>(reader->Finish());
        return std::unexpected(accepted.error());
      }
      cursor = event.sequence();
    }
    const auto status = reader->Finish();
    if (status.ok() || stop.stop_requested() || status.error_code() == ::grpc::StatusCode::CANCELLED)
      return {};
    if (status.error_code() != ::grpc::StatusCode::UNAVAILABLE && status.error_code() != ::grpc::StatusCode::DEADLINE_EXCEEDED &&
        status.error_code() != ::grpc::StatusCode::RESOURCE_EXHAUSTED) {
      return std::unexpected(classify(status));
    }
    if (attempt == 5U)
      return std::unexpected(classify(status));
    std::this_thread::sleep_for(std::chrono::milliseconds(25U << attempt));
  }
  return std::unexpected(internal("gRPC watch reconnect budget exhausted"));
}

auto download_artifact_over_grpc(const grpc_endpoint& endpoint, const service_capabilities& capabilities,
                                 std::string_view console_session_id, std::string_view artifact_id, std::uint64_t offset,
                                 std::stop_token stop) -> std::expected<artifact_download, ingress_error> {
  constexpr std::uint64_t maximum_artifact_size = 64U * 1024U * 1024U;
  if (!capabilities.supports("centurion.artifacts.download")) {
    return std::unexpected(ingress_error{.code_    = ingress_error_code::failed_precondition,
                                         .message_ = "daemon does not advertise centurion.artifacts.download"});
  }
  if (offset > maximum_artifact_size) {
    return std::unexpected(ingress_error{.code_    = ingress_error_code::invalid_argument,
                                         .message_ = "artifact download offset exceeds the client size ceiling"});
  }
  artifact_download result{.artifact_id_ = std::string(artifact_id), .bytes_ = {}, .size_bytes_ = 0U, .sha256_ = {}};
  std::uint64_t     cursor = offset;
  for (std::size_t attempt = 0; attempt != 6U; ++attempt) {
    if (stop.stop_requested())
      return std::unexpected(ingress_error{.code_ = ingress_error_code::cancelled, .message_ = "artifact download cancelled"});
    auto channel = channel_for(endpoint);
    if (!channel)
      return std::unexpected(channel.error());
    auto                                     stub = ::centurion::v1::ArtifactService::NewStub(*channel);
    ::centurion::v1::DownloadArtifactRequest request;
    request.set_console_session_id(console_session_id);
    request.set_artifact_id(artifact_id);
    request.set_offset(cursor);
    ::grpc::ClientContext context;
    set_deadline(context, endpoint.deadline_);
    std::stop_callback                        cancel(stop, [&context] { context.TryCancel(); });
    auto                                      reader = stub->DownloadArtifact(&context, request);
    ::centurion::v1::DownloadArtifactResponse response;
    bool                                      received_complete = false;
    while (reader->Read(&response)) {
      if (received_complete) {
        context.TryCancel();
        static_cast<void>(reader->Finish());
        return std::unexpected(internal("artifact stream continued after terminal evidence"));
      }
      if (response.has_chunk()) {
        if (response.chunk().artifact_id() != artifact_id || response.chunk().offset() != cursor ||
            response.chunk().data().empty() ||
            static_cast<std::uint64_t>(response.chunk().data().size()) > maximum_artifact_size - cursor) {
          context.TryCancel();
          static_cast<void>(reader->Finish());
          return std::unexpected(internal("artifact stream violated the exact-offset cursor contract"));
        }
        const auto& bytes = response.chunk().data();
        result.bytes_.insert(result.bytes_.end(), reinterpret_cast<const std::byte*>(bytes.data()),
                             reinterpret_cast<const std::byte*>(bytes.data() + bytes.size()));
        cursor += static_cast<std::uint64_t>(bytes.size());
      } else if (response.has_complete()) {
        const auto& complete = response.complete();
        if (complete.artifact_id() != artifact_id || complete.total_size_bytes() != cursor ||
            complete.digest().algorithm() != ::centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256 ||
            complete.digest().value().size() != 32) {
          context.TryCancel();
          static_cast<void>(reader->Finish());
          return std::unexpected(internal("artifact stream returned inconsistent terminal evidence"));
        }
        received_complete  = true;
        result.size_bytes_ = response.complete().total_size_bytes();
        const auto& digest = response.complete().digest().value();
        result.sha256_.assign(reinterpret_cast<const std::byte*>(digest.data()),
                              reinterpret_cast<const std::byte*>(digest.data() + digest.size()));
      }
    }
    const auto status = reader->Finish();
    if (status.ok() && received_complete)
      return result;
    if (status.ok())
      return std::unexpected(internal("artifact stream ended without terminal size and digest evidence"));
    if (stop.stop_requested())
      return std::unexpected(ingress_error{.code_ = ingress_error_code::cancelled, .message_ = "artifact download cancelled"});
    if (status.error_code() != ::grpc::StatusCode::UNAVAILABLE && status.error_code() != ::grpc::StatusCode::DEADLINE_EXCEEDED &&
        status.error_code() != ::grpc::StatusCode::RESOURCE_EXHAUSTED)
      return std::unexpected(classify(status));
    if (attempt == 5U)
      return std::unexpected(classify(status));
  }
  return std::unexpected(internal("artifact download reconnect budget exhausted"));
}

} // namespace centurion::cli
