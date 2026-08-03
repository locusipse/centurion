/**
 * @file
 * @brief Bridges generated `centurion.v1` descriptors into the protocol module.
 *
 * This conventional translation unit includes the generated Protobuf headers and exposes a narrow C linkage used by
 * `centurion.protocol`, preventing those headers from leaking through the C++ module interface.
 * @see centurion.protocol
 */
#include <centurion/v1/activity.pb.h>
#include <centurion/v1/agent.pb.h>
#include <centurion/v1/artifact.pb.h>
#include <centurion/v1/common.pb.h>
#include <centurion/v1/console.pb.h>
#include <centurion/v1/health.pb.h>
#include <centurion/v1/interaction.pb.h>
#include <centurion/v1/model.pb.h>
#include <centurion/v1/run.pb.h>
#include <centurion/v1/workflow.pb.h>
#include <centurion/v1/workspace.pb.h>

extern "C" auto centurion_protocol_api_package() noexcept -> const char* {
  return ::centurion::v1::Run::descriptor()->file()->package().data();
}

extern "C" auto centurion_protocol_schema_file(unsigned index) noexcept -> const char* {
  switch (index) {
  case 0:
    return ::centurion::v1::ErrorDetail::descriptor()->file()->name().data();
  case 1:
    return ::centurion::v1::WorkflowDefinition::descriptor()->file()->name().data();
  case 2:
    return ::centurion::v1::ActivityScheduledEvent::descriptor()->file()->name().data();
  case 3:
    return ::centurion::v1::Run::descriptor()->file()->name().data();
  case 4:
    return ::centurion::v1::ConsoleSession::descriptor()->file()->name().data();
  case 5:
    return ::centurion::v1::CheckResponse::descriptor()->file()->name().data();
  case 6:
    return ::centurion::v1::Interaction::descriptor()->file()->name().data();
  case 7:
    return ::centurion::v1::Workspace::descriptor()->file()->name().data();
  case 8:
    return ::centurion::v1::ModelCatalogEntry::descriptor()->file()->name().data();
  case 9:
    return ::centurion::v1::AgentTurn::descriptor()->file()->name().data();
  case 10:
    return ::centurion::v1::Artifact::descriptor()->file()->name().data();
  default:
    return "";
  }
}
