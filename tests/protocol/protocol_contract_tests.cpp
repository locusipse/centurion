#include <array>
#include <catch2/catch_test_macros.hpp>
#include <centurion/v1/console.pb.h>
#include <centurion/v1/health.pb.h>
#include <centurion/v1/interaction.pb.h>
#include <centurion/v1/model.pb.h>
#include <centurion/v1/run.pb.h>
#include <centurion/v1/workflow.pb.h>
#include <centurion/v1/workspace.pb.h>
#include <google/protobuf/descriptor.h>
#include <google/protobuf/unknown_field_set.h>
#include <string_view>

extern "C" auto centurion_protocol_schema_file(unsigned index) noexcept -> const char*;

namespace {

auto field_number(const google::protobuf::Descriptor* message, std::string_view name) -> int {
  const auto* field = message->FindFieldByName(name);
  REQUIRE(field != nullptr);
  return field->number();
}

} // namespace

TEST_CASE("generated schema bridge appends additive contracts", "[protocol][bridge][golden]") {
  constexpr std::array original_files{
      std::string_view{"centurion/v1/common.proto"},   std::string_view{"centurion/v1/workflow.proto"},
      std::string_view{"centurion/v1/activity.proto"}, std::string_view{"centurion/v1/run.proto"},
      std::string_view{"centurion/v1/console.proto"},  std::string_view{"centurion/v1/health.proto"},
  };
  for (unsigned index = 0; index < original_files.size(); ++index)
    CHECK(std::string_view{centurion_protocol_schema_file(index)} == original_files[index]);
  CHECK(std::string_view{centurion_protocol_schema_file(6)} == "centurion/v1/interaction.proto");
  CHECK(std::string_view{centurion_protocol_schema_file(7)} == "centurion/v1/workspace.proto");
  CHECK(std::string_view{centurion_protocol_schema_file(8)} == "centurion/v1/model.proto");
  CHECK(std::string_view{centurion_protocol_schema_file(9)}.empty());
}

TEST_CASE("workspace service freezes explicit lifecycle operations", "[protocol][workspace][contract][golden]") {
  const auto* service = google::protobuf::DescriptorPool::generated_pool()->FindServiceByName("centurion.v1.WorkspaceService");
  REQUIRE(service != nullptr);
  REQUIRE(service->method_count() == 5);

  constexpr std::array methods{
      std::string_view{"RegisterWorkspace"}, std::string_view{"UnregisterWorkspace"}, std::string_view{"ListWorkspaces"},
      std::string_view{"ShowWorkspace"},     std::string_view{"SelectWorkspace"},
  };
  for (int index = 0; index < service->method_count(); ++index) {
    CHECK(service->method(index)->name() == methods[static_cast<std::size_t>(index)]);
    CHECK_FALSE(service->method(index)->client_streaming());
    CHECK_FALSE(service->method(index)->server_streaming());
  }
}

TEST_CASE("workspace requests preserve identity revision and idempotency fields", "[protocol][workspace][golden]") {
  CHECK(centurion::v1::WORKSPACE_REGISTRATION_MODE_UNSPECIFIED == 0);
  CHECK(centurion::v1::WORKSPACE_MOUNT_MODE_UNSPECIFIED == 0);
  CHECK(centurion::v1::WORKSPACE_STATUS_UNSPECIFIED == 0);
  CHECK(centurion::v1::WORKSPACE_FAILURE_REASON_UNSPECIFIED == 0);
  CHECK(field_number(centurion::v1::RegisterWorkspaceRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::RegisterWorkspaceRequest::descriptor(), "requested_workspace_id") == 2);
  CHECK(field_number(centurion::v1::RegisterWorkspaceRequest::descriptor(), "registration") == 3);
  CHECK(field_number(centurion::v1::WorkspaceRegistration::descriptor(), "canonical_host_path") == 2);
  CHECK(field_number(centurion::v1::WorkspaceRegistration::descriptor(), "daemon_path") == 3);
  CHECK(field_number(centurion::v1::UnregisterWorkspaceRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::UnregisterWorkspaceRequest::descriptor(), "expected_revision") == 3);
  CHECK(field_number(centurion::v1::SelectWorkspaceRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::SelectWorkspaceRequest::descriptor(), "console_session_id") == 2);
  CHECK(field_number(centurion::v1::SelectWorkspaceRequest::descriptor(), "workspace_id") == 3);
  CHECK(field_number(centurion::v1::SelectWorkspaceRequest::descriptor(), "expected_workspace_revision") == 4);
}

TEST_CASE("workspace responses are safe projections without canonical roots", "[protocol][workspace][security][golden]") {
  const auto* projection = centurion::v1::Workspace::descriptor();
  CHECK(field_number(projection, "id") == 1);
  CHECK(field_number(projection, "revision") == 2);
  CHECK(field_number(projection, "mount_mode") == 6);
  CHECK(projection->FindFieldByName("canonical_host_path") == nullptr);
  CHECK(projection->FindFieldByName("daemon_path") == nullptr);
  CHECK(projection->FindFieldByName("root_path") == nullptr);
  CHECK(field_number(centurion::v1::ConsoleWorkspaceSelection::descriptor(), "console_session_id") == 1);
  CHECK(field_number(centurion::v1::ConsoleWorkspaceSelection::descriptor(), "workspace_revision") == 3);
  CHECK(field_number(centurion::v1::WorkspaceErrorDetail::descriptor(), "reason") == 1);
  CHECK(field_number(centurion::v1::WorkspaceErrorDetail::descriptor(), "required_capability") == 4);
}

TEST_CASE("ConsoleService has the accepted additive v1 surface", "[protocol][console][contract]") {
  const auto* service = google::protobuf::DescriptorPool::generated_pool()->FindServiceByName("centurion.v1.ConsoleService");
  REQUIRE(service != nullptr);
  REQUIRE(service->method_count() == 13);

  constexpr std::array methods{
      std::string_view{"CreateConsoleSession"},
      std::string_view{"GetConsoleSession"},
      std::string_view{"ListConsoleSessions"},
      std::string_view{"CloseConsoleSession"},
      std::string_view{"SubmitConsoleInput"},
      std::string_view{"WatchConsole"},
      std::string_view{"GetConsoleCommandCatalog"},
      std::string_view{"RefreshModels"},
      std::string_view{"ListModels"},
      std::string_view{"ExplainModel"},
      std::string_view{"GetConsoleModelSelection"},
      std::string_view{"SelectConsoleModel"},
      std::string_view{"WatchModels"},
  };
  for (const auto name : methods) {
    const auto* method = service->FindMethodByName(name);
    REQUIRE(method != nullptr);
    CHECK_FALSE(method->client_streaming());
    CHECK(method->server_streaming() == (name == "WatchConsole" || name == "WatchModels"));
  }
}

TEST_CASE("model refresh operation keeps additive golden field numbers", "[protocol][console][models][golden]") {
  CHECK(field_number(centurion::v1::RefreshModelsRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::ModelRefreshResult::descriptor(), "snapshot_id") == 1);
  CHECK(field_number(centurion::v1::ModelRefreshResult::descriptor(), "completed_at") == 6);
  CHECK(field_number(centurion::v1::ModelRefreshResult::descriptor(), "admission_ready") == 8);
  CHECK(field_number(centurion::v1::ModelRefreshResult::descriptor(), "error_detail") == 11);
  CHECK(field_number(centurion::v1::ModelRefreshResult::descriptor(), "generation_id") == 12);
  CHECK(field_number(centurion::v1::ModelRefreshResult::descriptor(), "catalog_revision") == 13);
  CHECK(field_number(centurion::v1::ModelRefreshResult::descriptor(), "availability_evidence") == 15);
}

TEST_CASE("model catalog and selection operations are additive and snapshot-bound", "[protocol][console][models][golden]") {
  CHECK(centurion::v1::MODEL_CATALOG_STATE_UNSPECIFIED == 0);
  CHECK(centurion::v1::MODEL_AVAILABILITY_EVIDENCE_UNSPECIFIED == 0);
  CHECK(centurion::v1::MODEL_CATALOG_REVISION_SOURCE_UNSPECIFIED == 0);
  CHECK(centurion::v1::CONSOLE_MODEL_SELECTION_MODE_UNSPECIFIED == 0);
  CHECK(field_number(centurion::v1::ListModelsRequest::descriptor(), "page") == 1);
  CHECK(field_number(centurion::v1::ListModelsRequest::descriptor(), "provider") == 2);
  CHECK(field_number(centurion::v1::ListModelsResponse::descriptor(), "snapshot") == 3);
  CHECK(field_number(centurion::v1::ExplainModelRequest::descriptor(), "provider") == 1);
  CHECK(field_number(centurion::v1::ExplainModelRequest::descriptor(), "console_session_id") == 3);
  CHECK(field_number(centurion::v1::GetConsoleModelSelectionRequest::descriptor(), "console_session_id") == 1);
  CHECK(field_number(centurion::v1::SelectConsoleModelRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::SelectConsoleModelRequest::descriptor(), "expected_revision") == 3);
  CHECK(field_number(centurion::v1::SelectConsoleModelRequest::descriptor(), "mode") == 4);
  CHECK(field_number(centurion::v1::WatchModelsRequest::descriptor(), "after_revision") == 1);
  CHECK(field_number(centurion::v1::WatchModelsResponse::descriptor(), "revision") == 1);
  CHECK(field_number(centurion::v1::ModelCatalogSnapshot::descriptor(), "catalog_revision") == 1);
  CHECK(field_number(centurion::v1::ModelCatalogSnapshot::descriptor(), "availability_evidence") == 11);
  CHECK(field_number(centurion::v1::ModelCatalogEntry::descriptor(), "availability_evidence") == 5);
  CHECK(field_number(centurion::v1::ModelCatalogEntry::descriptor(), "context_limit") == 14);
  CHECK(field_number(centurion::v1::ModelCatalogEntry::descriptor(), "output_limit") == 15);
  CHECK(field_number(centurion::v1::ModelCatalogRevision::descriptor(), "source") == 2);
  CHECK(field_number(centurion::v1::ModelCatalogRevision::descriptor(), "availability_evidence") == 9);
}

TEST_CASE("console mutation, cursor, and lineage fields keep their golden numbers", "[protocol][console][golden]") {
  CHECK(field_number(centurion::v1::CreateConsoleSessionRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::CloseConsoleSessionRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::SubmitConsoleInputRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::SubmitConsoleInputRequest::descriptor(), "console_session_id") == 2);
  CHECK(field_number(centurion::v1::SubmitConsoleInputRequest::descriptor(), "input") == 3);
  CHECK(field_number(centurion::v1::WatchConsoleRequest::descriptor(), "console_session_id") == 1);
  CHECK(field_number(centurion::v1::WatchConsoleRequest::descriptor(), "after_sequence") == 2);
  CHECK(field_number(centurion::v1::ConsoleEntry::descriptor(), "sequence") == 3);
  CHECK(field_number(centurion::v1::ConsoleEntry::descriptor(), "turn") == 7);
  CHECK(field_number(centurion::v1::ConsoleEntry::descriptor(), "run_links") == 8);
  CHECK(field_number(centurion::v1::ConsoleCommand::descriptor(), "key") == 1);
  CHECK(field_number(centurion::v1::ConsoleCommand::descriptor(), "available") == 6);
  CHECK(field_number(centurion::v1::ConsoleCommand::descriptor(), "arguments") == 8);
  CHECK(field_number(centurion::v1::ConsoleCommandCatalog::descriptor(), "version") == 1);
}

TEST_CASE("RunService preserves its original methods and adds operational control", "[protocol][run][compatibility]") {
  const auto* service = google::protobuf::DescriptorPool::generated_pool()->FindServiceByName("centurion.v1.RunService");
  REQUIRE(service != nullptr);
  REQUIRE(service->method_count() == 8);
  CHECK(service->method(0)->name() == "StartRun");
  CHECK(service->method(1)->name() == "GetRun");
  CHECK(service->method(2)->name() == "ListRuns");
  CHECK(service->method(3)->name() == "WatchRun");
  CHECK(service->method(4)->name() == "PrepareRunFollow");
  CHECK(service->method(5)->name() == "PauseRun");
  CHECK(service->method(6)->name() == "ResumeRun");
  CHECK(service->method(7)->name() == "CancelRun");
  CHECK_FALSE(service->method(0)->server_streaming());
  CHECK(service->method(3)->server_streaming());

  CHECK(field_number(centurion::v1::Run::descriptor(), "id") == 1);
  CHECK(field_number(centurion::v1::Run::descriptor(), "last_event_sequence") == 10);
  CHECK(field_number(centurion::v1::StartRunRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::WatchRunRequest::descriptor(), "after_sequence") == 2);
  CHECK(field_number(centurion::v1::GetRunRequest::descriptor(), "console_session_id") == 2);
  CHECK(field_number(centurion::v1::ListRunsRequest::descriptor(), "console_session_id") == 4);
  CHECK(field_number(centurion::v1::WatchRunRequest::descriptor(), "console_session_id") == 4);
}

TEST_CASE("workflow queries use selected-console identity and bounded pages", "[protocol][workflow][golden]") {
  const auto* service = google::protobuf::DescriptorPool::generated_pool()->FindServiceByName("centurion.v1.WorkflowService");
  REQUIRE(service != nullptr);
  REQUIRE(service->method_count() == 2);
  CHECK(service->method(0)->name() == "GetWorkflow");
  CHECK(service->method(1)->name() == "ListWorkflows");
  CHECK(field_number(centurion::v1::GetWorkflowRequest::descriptor(), "console_session_id") == 1);
  CHECK(field_number(centurion::v1::GetWorkflowRequest::descriptor(), "workflow_definition_id") == 2);
  CHECK(field_number(centurion::v1::ListWorkflowsRequest::descriptor(), "page") == 2);
  CHECK(field_number(centurion::v1::ListWorkflowsResponse::descriptor(), "page") == 2);
}

TEST_CASE("run follow and control preserve cursor, identity, and generation fields", "[protocol][run][control][golden]") {
  CHECK(centurion::v1::RUN_CONTROL_INTENT_UNSPECIFIED == 0);
  CHECK(field_number(centurion::v1::Run::descriptor(), "control_intent") == 15);
  CHECK(field_number(centurion::v1::Run::descriptor(), "cancellation_generation") == 19);
  CHECK(field_number(centurion::v1::PrepareRunFollowRequest::descriptor(), "console_session_id") == 1);
  CHECK(field_number(centurion::v1::PrepareRunFollowRequest::descriptor(), "after_sequence") == 3);
  CHECK(field_number(centurion::v1::RunFollowDirective::descriptor(), "current_sequence") == 4);
  CHECK(field_number(centurion::v1::PauseRunRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::PauseRunRequest::descriptor(), "console_session_id") == 2);
  CHECK(field_number(centurion::v1::PauseRunRequest::descriptor(), "run_id") == 3);
  CHECK(field_number(centurion::v1::PauseRunRequest::descriptor(), "expected_event_sequence") == 4);
  CHECK(field_number(centurion::v1::ResumeRunRequest::descriptor(), "expected_event_sequence") == 4);
  CHECK(field_number(centurion::v1::CancelRunRequest::descriptor(), "expected_event_sequence") == 4);
  CHECK(field_number(centurion::v1::RunControlResult::descriptor(), "replayed") == 5);
  CHECK(field_number(centurion::v1::RunControlResult::descriptor(), "achieved_state") == 6);
  CHECK(field_number(centurion::v1::RunControlResult::descriptor(), "quiesced") == 7);
  CHECK(field_number(centurion::v1::RunEvent::descriptor(), "pause_requested") == 21);
  CHECK(field_number(centurion::v1::RunEvent::descriptor(), "cancel_requested") == 24);
  CHECK(field_number(centurion::v1::RunEvent::descriptor(), "timer_cancelled") == 28);
}

TEST_CASE("interaction service freezes bounded metadata and answer replay fields", "[protocol][interaction][golden]") {
  const auto* service = google::protobuf::DescriptorPool::generated_pool()->FindServiceByName("centurion.v1.InteractionService");
  REQUIRE(service != nullptr);
  REQUIRE(service->method_count() == 2);
  CHECK(service->method(0)->name() == "ListInteractions");
  CHECK(service->method(1)->name() == "AnswerInteraction");
  CHECK(centurion::v1::INTERACTION_TYPE_UNSPECIFIED == 0);
  CHECK(centurion::v1::INTERACTION_STATUS_UNSPECIFIED == 0);
  CHECK(field_number(centurion::v1::Interaction::descriptor(), "id") == 1);
  CHECK(field_number(centurion::v1::Interaction::descriptor(), "options") == 7);
  CHECK(field_number(centurion::v1::Interaction::descriptor(), "response") == 8);
  CHECK(field_number(centurion::v1::Interaction::descriptor(), "expires_at") == 13);
  CHECK(field_number(centurion::v1::ListInteractionsRequest::descriptor(), "console_session_id") == 1);
  CHECK(field_number(centurion::v1::ListInteractionsRequest::descriptor(), "page") == 2);
  CHECK(field_number(centurion::v1::AnswerInteractionRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::AnswerInteractionRequest::descriptor(), "console_session_id") == 2);
  CHECK(field_number(centurion::v1::AnswerInteractionRequest::descriptor(), "expected_run_sequence") == 5);
  CHECK(field_number(centurion::v1::AnswerInteractionResult::descriptor(), "replayed") == 4);
  CHECK(field_number(centurion::v1::AnswerInteractionResult::descriptor(), "achieved_state") == 5);
}

TEST_CASE("health negotiation has an additive capability-version map", "[protocol][console][capability]") {
  const auto* capabilities = centurion::v1::CheckResponse::descriptor()->FindFieldByName("capabilities");
  REQUIRE(capabilities != nullptr);
  CHECK(capabilities->number() == 4);
  CHECK(capabilities->is_map());
  CHECK(field_number(centurion::v1::ErrorDetail::descriptor(), "details") == 6);
}

TEST_CASE("every v1 enum keeps an unspecified zero and unknown values remain non-authoritative",
          "[protocol][compatibility][enum][golden]") {
  constexpr std::array files{
      std::string_view{"centurion/v1/common.proto"},      std::string_view{"centurion/v1/workflow.proto"},
      std::string_view{"centurion/v1/activity.proto"},    std::string_view{"centurion/v1/run.proto"},
      std::string_view{"centurion/v1/console.proto"},     std::string_view{"centurion/v1/health.proto"},
      std::string_view{"centurion/v1/interaction.proto"}, std::string_view{"centurion/v1/workspace.proto"},
      std::string_view{"centurion/v1/model.proto"},
  };
  for (const auto file_name : files) {
    const auto* file = google::protobuf::DescriptorPool::generated_pool()->FindFileByName(std::string(file_name));
    REQUIRE(file != nullptr);
    for (int index = 0; index < file->enum_type_count(); ++index) {
      const auto* type = file->enum_type(index);
      CAPTURE(file_name, type->full_name());
      REQUIRE(type->value_count() > 0);
      CHECK(type->value(0)->number() == 0);
      CHECK(type->value(0)->name().ends_with("UNSPECIFIED"));
    }
  }

  centurion::v1::RunControlResult control;
  control.set_intent(static_cast<centurion::v1::RunControlIntent>(777));
  centurion::v1::RunControlResult parsed_control;
  REQUIRE(parsed_control.ParseFromString(control.SerializeAsString()));
  CHECK(static_cast<int>(parsed_control.intent()) == 777);
  CHECK(parsed_control.intent() != centurion::v1::RUN_CONTROL_INTENT_UNSPECIFIED);
  CHECK(parsed_control.intent() != centurion::v1::RUN_CONTROL_INTENT_PAUSE);
  CHECK(parsed_control.intent() != centurion::v1::RUN_CONTROL_INTENT_CANCEL);

  centurion::v1::Interaction interaction;
  interaction.set_status(static_cast<centurion::v1::InteractionStatus>(777));
  centurion::v1::Interaction parsed_interaction;
  REQUIRE(parsed_interaction.ParseFromString(interaction.SerializeAsString()));
  CHECK(static_cast<int>(parsed_interaction.status()) == 777);
  CHECK(parsed_interaction.status() != centurion::v1::INTERACTION_STATUS_PENDING);
  CHECK(parsed_interaction.status() != centurion::v1::INTERACTION_STATUS_ANSWERED);
}

TEST_CASE("additive unknown fields survive an older-message parse and reserialization",
          "[protocol][compatibility][unknown-field]") {
  centurion::v1::StartRunRequest request;
  request.set_request_id("01980000-0000-7000-8000-000000000001");
  request.GetReflection()->MutableUnknownFields(&request)->AddLengthDelimited(127, "future-additive-field");

  centurion::v1::StartRunRequest parsed;
  REQUIRE(parsed.ParseFromString(request.SerializeAsString()));
  CHECK(parsed.request_id() == request.request_id());
  const auto& unknown = parsed.GetReflection()->GetUnknownFields(parsed);
  REQUIRE(unknown.field_count() == 1);
  CHECK(unknown.field(0).number() == 127);
  CHECK(unknown.field(0).length_delimited() == "future-additive-field");

  centurion::v1::StartRunRequest reparsed;
  REQUIRE(reparsed.ParseFromString(parsed.SerializeAsString()));
  const auto& round_trip = reparsed.GetReflection()->GetUnknownFields(reparsed);
  REQUIRE(round_trip.field_count() == 1);
  CHECK(round_trip.field(0).number() == 127);
  CHECK(round_trip.field(0).length_delimited() == "future-additive-field");
}
