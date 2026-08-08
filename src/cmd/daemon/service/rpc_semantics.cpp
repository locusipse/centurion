/**
 * @file
 * @brief Implements the canonical per-operation RPC semantics registry.
 *
 * Every supported method is mapped to its idempotency, streaming, deadline, request-identity, capability, and audit
 * rules, which dispatch and transport adapters query rather than redefining locally.
 * @see rpc_semantics.hpp
 * @see rpc_dispatch.hpp
 */
#include "rpc_semantics.hpp"

#include "centurion/v1/workspace.pb.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <google/protobuf/any.pb.h>
#include <google/protobuf/descriptor.h>
#include <google/protobuf/reflection.h>
#include <string>
#include <string_view>
#include <vector>

namespace centurion::service {
namespace {

using namespace std::chrono_literals;

constexpr auto kib = std::size_t{1024};
constexpr auto mib = kib * kib;

constexpr std::array policies{
    rpc_operation_semantics{"centurion.v1.RunService.StartRun", "", 256 * kib, 256 * kib, 30s, 120s,
                            rpc_idempotency::request_ledger, true, false},
    rpc_operation_semantics{"centurion.v1.RunService.GetRun", "", 4 * kib, 256 * kib, 10s, 60s, rpc_idempotency::read_only, false,
                            false},
    rpc_operation_semantics{"centurion.v1.RunService.WatchRun", "", 4 * kib, mib, 30s, 24h, rpc_idempotency::stream_cursor, false,
                            false},
    rpc_operation_semantics{"centurion.v1.RunService.PrepareRunFollow", "centurion.console.run_query", 4 * kib, 16 * kib, 10s,
                            60s, rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.RunService.PauseRun", "centurion.console.run_control", 8 * kib, 256 * kib, 30s, 120s,
                            rpc_idempotency::achieved_state, true, false},
    rpc_operation_semantics{"centurion.v1.RunService.ResumeRun", "centurion.console.run_control", 8 * kib, 256 * kib, 30s, 120s,
                            rpc_idempotency::achieved_state, true, false},
    rpc_operation_semantics{"centurion.v1.RunService.CancelRun", "centurion.console.run_control", 8 * kib, 256 * kib, 30s, 120s,
                            rpc_idempotency::achieved_state, true, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.CreateConsoleSession", "centurion.console", 16 * kib, 32 * kib, 30s,
                            120s, rpc_idempotency::request_ledger, true, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.GetConsoleSession", "centurion.console", 4 * kib, 32 * kib, 10s, 60s,
                            rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.ListConsoleSessions", "centurion.console", 8 * kib, 256 * kib, 10s, 60s,
                            rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.CloseConsoleSession", "centurion.console", 8 * kib, 32 * kib, 30s, 120s,
                            rpc_idempotency::achieved_state, true, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.SubmitConsoleInput", "centurion.console", 64 * kib, 256 * kib, 30s, 120s,
                            rpc_idempotency::request_ledger, true, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.WatchConsole", "centurion.console", 8 * kib, mib, 30s, 24h,
                            rpc_idempotency::stream_cursor, false, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.GetConsoleCommandCatalog", "centurion.console.command_catalog", 4 * kib,
                            256 * kib, 10s, 60s, rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.RefreshModels", "centurion.console.models_refresh", 8 * kib, 256 * kib,
                            30s, 120s, rpc_idempotency::request_ledger, true, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.ListModels", "centurion.console.models_catalog", 8 * kib, 512 * kib, 10s,
                            60s, rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.ExplainModel", "centurion.console.models_catalog", 8 * kib, 256 * kib,
                            10s, 60s, rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.GetConsoleModelSelection", "centurion.console.models_selection", 4 * kib,
                            64 * kib, 10s, 60s, rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.SelectConsoleModel", "centurion.console.models_selection", 16 * kib,
                            64 * kib, 30s, 120s, rpc_idempotency::request_ledger, true, false},
    rpc_operation_semantics{"centurion.v1.ConsoleService.WatchModels", "centurion.console.models_watch", 8 * kib, 512 * kib, 30s,
                            24h, rpc_idempotency::stream_cursor, false, false},
    rpc_operation_semantics{"centurion.v1.Health.Check", "", 4 * kib, 64 * kib, 10s, 60s, rpc_idempotency::read_only, false,
                            false},
    rpc_operation_semantics{"centurion.v1.InteractionService.ListInteractions", "centurion.interactions", 8 * kib, 256 * kib, 10s,
                            60s, rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.InteractionService.AnswerInteraction", "centurion.interactions", 64 * kib, 128 * kib,
                            30s, 120s, rpc_idempotency::achieved_state, true, false},
    rpc_operation_semantics{"centurion.v1.WorkspaceService.RegisterWorkspace", "centurion.workspace.registry", 16 * kib, 64 * kib,
                            30s, 120s, rpc_idempotency::request_ledger, true, false},
    rpc_operation_semantics{"centurion.v1.WorkspaceService.UnregisterWorkspace", "centurion.workspace.registry", 8 * kib,
                            64 * kib, 30s, 120s, rpc_idempotency::achieved_state, true, false},
    rpc_operation_semantics{"centurion.v1.WorkspaceService.ListWorkspaces", "centurion.workspace.registry", 8 * kib, 256 * kib,
                            10s, 60s, rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.WorkspaceService.ShowWorkspace", "centurion.workspace.registry", 4 * kib, 64 * kib, 10s,
                            60s, rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.WorkspaceService.SelectWorkspace", "centurion.workspace.selection", 8 * kib, 64 * kib,
                            30s, 120s, rpc_idempotency::request_ledger, true, false},
    // Grant/revoke administer a principal's model authority over a *registered root*,
    // so they bind `centurion.workspace.registry` — the same key the four operations
    // that manage roots declare — and not `centurion.workspace.selection`, which
    // covers the independent console-binding layer and can be degraded on its own.
    //
    // Grant is `request_ledger` for the same reason RegisterWorkspace is: repeating it
    // is not naturally idempotent. Granting {read}, then {read,write}, then {read}
    // again lands on a different grant identity each time, so exactly-once has to come
    // from the durable ledger rather than from the end state.
    //
    // Revoke is `achieved_state`, matching UnregisterWorkspace: a *distinct* request
    // that finds nothing to withdraw converges on the one end state a principal can be
    // in with no grant, and reports `achieved_state` rather than a refusal. That is a
    // claim about repeating the operation, not about repeating a request — both
    // methods, like UnregisterWorkspace, still run under the durable ledger, so a
    // retry of the *same* request identity replays its recorded outcome and is marked
    // `replayed`. The classification tells a client which of the two it is holding.
    rpc_operation_semantics{"centurion.v1.WorkspaceService.GrantWorkspaceCapabilities", "centurion.workspace.registry", 8 * kib,
                            64 * kib, 30s, 120s, rpc_idempotency::request_ledger, true, false},
    rpc_operation_semantics{"centurion.v1.WorkspaceService.RevokeWorkspaceCapabilities", "centurion.workspace.registry", 8 * kib,
                            64 * kib, 30s, 120s, rpc_idempotency::achieved_state, true, false},
    rpc_operation_semantics{"centurion.v1.AgentService.GetAgentTurn", "centurion.agent.generalized_turns", 8 * kib, mib, 10s, 60s,
                            rpc_idempotency::read_only, false, true},
    rpc_operation_semantics{"centurion.v1.ArtifactService.GetArtifact", "centurion.artifacts.metadata", 4 * kib, 64 * kib, 10s,
                            60s, rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.ArtifactService.ListArtifacts", "centurion.artifacts.metadata", 8 * kib, 256 * kib, 10s,
                            60s, rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.ArtifactService.DownloadArtifact", "centurion.artifacts.download", 4 * kib, mib, 30s,
                            24h, rpc_idempotency::stream_cursor, false, false},
    rpc_operation_semantics{"centurion.v1.ArtifactService.BeginArtifactUpload", "centurion.artifacts.upload", 8 * kib, 64 * kib,
                            30s, 120s, rpc_idempotency::request_ledger, true, false},
    // UploadArtifact is exactly-once by durable committed offset (ADR-0032), not by a
    // per-request-id ledger row, so it is classified `offset_resume` rather than
    // `request_ledger`: the streamed chunks carry one begin-correlated request identity
    // whose reuse across chunks is absorbed by the offset resume instead of deduped.
    rpc_operation_semantics{"centurion.v1.ArtifactService.UploadArtifact", "centurion.artifacts.upload", mib, 64 * kib, 60s, 24h,
                            rpc_idempotency::offset_resume, true, false},
    rpc_operation_semantics{"centurion.v1.ArtifactService.GetArtifactUpload", "centurion.artifacts.upload", 4 * kib, 64 * kib,
                            10s, 60s, rpc_idempotency::read_only, false, false},
    rpc_operation_semantics{"centurion.v1.ArtifactService.CommitArtifactUpload", "centurion.artifacts.upload", 8 * kib, 64 * kib,
                            30s, 120s, rpc_idempotency::achieved_state, true, false},
    rpc_operation_semantics{"centurion.v1.ArtifactService.AbortArtifactUpload", "centurion.artifacts.upload", 8 * kib, 64 * kib,
                            30s, 120s, rpc_idempotency::achieved_state, true, false},
};

static_assert(policies.size() == static_cast<std::size_t>(rpc_operation::abort_artifact_upload) + 1U);

// `authorize_rpc_capability` returns early on an empty `capability_`, so a row
// that declares no key is not gated at all. That is the correct contract for
// exactly the four rows named below, and it must never become true for a fifth
// by omission — an operation added without a capability key would otherwise ship
// as an ungated surface that looks identical, in the table, to one deliberately
// left open. Freezing the ungated set here makes the distinction a build error
// rather than a reading exercise: adding an operation without a key, or clearing
// a key an operation already declares, fails to compile.
//
//   - `Health.Check` is the negotiation surface. A client discovers which
//     capabilities a daemon advertises by calling it, so requiring an advertised
//     capability to reach it would be circular and would make a daemon whose
//     health projection is degraded undiscoverable rather than merely degraded.
//   - `StartRun`, `GetRun`, and `WatchRun` are the baseline run surface, ungated
//     for two independent reasons. First, no key in the advertised set names run
//     execution at all. Second — and this is the trap for anyone tempted to reach
//     for the nearest neighbours — `centurion.console.run_query` and
//     `centurion.console.run_control` are console-owned *projections*:
//     `console_service.cpp` resolves both to `available(...) ? 1U : 0U`, so the
//     key is always present and merely carries console-command readiness in its
//     value. This gate refuses only on an absent value, never on the value
//     itself, so binding either key here would not restrict a plain run read on a
//     console-degraded daemon — it would install a gate incapable of ever
//     refusing. That is strictly worse than declaring no key: the table would
//     read as gated while nothing whatsoever is enforced, which is exactly the
//     invisible hole this assertion exists to prevent. Giving the run surface a
//     real gate therefore means minting a key whose probe can fail closed, and
//     that is a client-observable refusal, not a table edit.
//
// Note the scope of this assertion: it constrains only whether a row declares a
// key, not whether any transport supplies a probe. A gate context built with an
// empty `rpc_capability_probe` disables the check for every operation, which is a
// per-transport wiring property this file cannot observe.
consteval auto only_the_declared_rows_omit_a_capability() -> bool {
  constexpr rpc_operation ungated[]{rpc_operation::start_run, rpc_operation::get_run, rpc_operation::watch_run,
                                    rpc_operation::check_health};
  for (auto value = 0U; value <= static_cast<unsigned>(rpc_operation::abort_artifact_upload); ++value) {
    auto declared_ungated = false;
    for (const auto operation : ungated)
      if (operation == static_cast<rpc_operation>(value))
        declared_ungated = true;
    if (policies[value].capability_.empty() != declared_ungated)
      return false;
  }
  return true;
}

static_assert(only_the_declared_rows_omit_a_capability(),
              "every rpc_operation outside the baseline run/health surface must declare a capability key");

// `declared_capability_source` is stated as an exhaustive switch over the
// operation enum so a transport TU can consult it at compile time — the policies
// table lives here and is not reachable from a header. That makes it a second
// statement of the same fact, so it is proved against the first one here.
//
// The rule it is proved against is the composition contract itself: a
// `centurion.artifacts.*` key is answered only behind `artifact_capability_probe`,
// a `centurion.workspace.*` key only behind `workspace_capability_probe`, and
// every other declared key by `console_service::advertised_capability`'s own
// resolution. Re-keying an operation onto a different family without restating its
// source — or classifying a new operation into the wrong one — fails the build
// here rather than silently making a transport's coverage assertion vacuous.
consteval auto every_classification_matches_its_declared_key() -> bool {
  for (auto value = 0U; value <= static_cast<unsigned>(rpc_operation::abort_artifact_upload); ++value) {
    const auto key      = policies[value].capability_;
    const auto expected = key.empty()                               ? capability_probe_source::none
                          : key.starts_with("centurion.artifacts.") ? capability_probe_source::artifact
                          : key.starts_with("centurion.workspace.") ? capability_probe_source::workspace
                                                                    : capability_probe_source::console;
    if (declared_capability_source(static_cast<rpc_operation>(value)) != expected)
      return false;
  }
  return true;
}

static_assert(every_classification_matches_its_declared_key(),
              "declared_capability_source must agree with the capability key each operation declares");

// The workspace service's fully qualified method prefix. Workspace-ness is read
// off the row's own `name_` rather than from a second hand-maintained list of
// `rpc_operation` values: a list would have to be kept in step with the table by
// hand, which is exactly the drift the `consteval` guard above exists to prevent
// for the ungated set. Deriving it from data the row already carries means a
// WorkspaceService operation added later is typed automatically and cannot be
// forgotten, and no non-workspace operation can acquire the detail by accident.
constexpr std::string_view workspace_service_prefix{"centurion.v1.WorkspaceService."};

/**
 * @brief Build the capability refusal, typed for the workspace service only.
 *
 * The refusal's code and message are identical for every operation and are the
 * contract clients already depend on; this only decides whether a typed detail
 * rides along with them.
 *
 * The detail is attached exclusively to `centurion.v1.WorkspaceService` methods
 * because `WorkspaceErrorDetail` is a workspace-shaped message. Packing it onto,
 * say, an artifact or console refusal would tell a client that a workspace
 * operation failed when none was attempted. Non-workspace operations therefore
 * keep the untyped refusal they have always returned, unchanged.
 *
 * `reason` is the only classification carried. The gate cannot say more than
 * this and must not try: `advertise_workspace_capability` collapses the
 * configured, operational, and authorized axes into a single `nullopt`, so by
 * the time a key reaches this function the axis that failed is already
 * unrecoverable — and deliberately so. Reporting *why* a capability is
 * unavailable would disclose, to a caller that was just refused, whether the
 * daemon has the feature configured at all and whether this principal in
 * particular is unauthorized for it. Those are distinguishable probes into
 * deployment configuration and into the authorization decision itself, so the
 * uniform reason is the disclosure-minimizing answer as well as the only
 * honest one.
 *
 * `required_capability` names the key, which is safe for a different reason: the
 * capability vocabulary is already published to any caller by `Health.Check`,
 * the deliberately ungated negotiation surface. Naming the key back on refusal
 * reveals nothing a client could not already enumerate, and it is what makes the
 * refusal actionable rather than merely opaque.
 *
 * `workspace_id` is deliberately left unset. The gate runs before the request is
 * validated, so any identity here would be unvalidated caller-supplied input
 * echoed back, and it would carry no information the caller did not just send.
 */
auto capability_refusal(const rpc_operation_semantics& policy) -> error {
  auto message = std::format("required capability {} is not advertised", policy.capability_);
  if (!policy.name_.starts_with(workspace_service_prefix))
    return {error_code::unavailable, std::move(message)};
  ::centurion::v1::WorkspaceErrorDetail detail;
  detail.set_reason(::centurion::v1::WORKSPACE_FAILURE_REASON_CAPABILITY_UNAVAILABLE);
  detail.set_required_capability(std::string(policy.capability_));
  ::google::protobuf::Any packed;
  if (!packed.PackFrom(detail))
    return {error_code::unavailable, std::move(message)};
  return {error_code::unavailable, std::move(message), std::move(packed)};
}

auto valid_utf8(std::string_view value) noexcept -> bool {
  std::size_t index{};
  while (index < value.size()) {
    const auto    lead = static_cast<unsigned char>(value[index]);
    std::size_t   width{};
    std::uint32_t codepoint{};
    if (lead <= 0x7fU) {
      width     = 1U;
      codepoint = lead;
    } else if (lead >= 0xc2U && lead <= 0xdfU) {
      width     = 2U;
      codepoint = lead & 0x1fU;
    } else if (lead >= 0xe0U && lead <= 0xefU) {
      width     = 3U;
      codepoint = lead & 0x0fU;
    } else if (lead >= 0xf0U && lead <= 0xf4U) {
      width     = 4U;
      codepoint = lead & 0x07U;
    } else {
      return false;
    }
    if (index + width > value.size())
      return false;
    for (std::size_t offset = 1U; offset < width; ++offset) {
      const auto continuation = static_cast<unsigned char>(value[index + offset]);
      if ((continuation & 0xc0U) != 0x80U)
        return false;
      codepoint = (codepoint << 6U) | (continuation & 0x3fU);
    }
    if ((width == 2U && codepoint < 0x80U) || (width == 3U && codepoint < 0x800U) || (width == 4U && codepoint < 0x10000U) ||
        codepoint > 0x10ffffU || (codepoint >= 0xd800U && codepoint <= 0xdfffU))
      return false;
    index += width;
  }
  return true;
}

auto validate_message(const ::google::protobuf::Message& message) -> std::expected<void, error> {
  const auto* reflection = message.GetReflection();
  if (!reflection->GetUnknownFields(message).empty()) {
    return std::unexpected(error(error_code::invalid_argument, "request contains unknown fields"));
  }
  std::vector<const ::google::protobuf::FieldDescriptor*> fields;
  reflection->ListFields(message, &fields);
  for (const auto* field : fields) {
    const auto count = field->is_repeated() ? reflection->FieldSize(message, field) : 1;
    for (auto index = 0; index < count; ++index) {
      // Protobuf reflection reports both `string` and `bytes` as CPPTYPE_STRING,
      // but only `string` is UTF-8 on the wire — `bytes` is arbitrary octets
      // (proto3 enforces UTF-8 on `string` alone). The artifact-transfer surface
      // is the first to carry binary `bytes` (a raw SHA-256 digest, an upload
      // chunk's `data`), so restricting the UTF-8 check to TYPE_STRING is required
      // for those requests to validate at the transport boundary rather than being
      // rejected as invalid UTF-8; a `bytes` field is left unconstrained here.
      if (field->type() == ::google::protobuf::FieldDescriptor::TYPE_STRING) {
        const auto& value = field->is_repeated() ? reflection->GetRepeatedStringReference(message, field, index, nullptr)
                                                 : reflection->GetStringReference(message, field, nullptr);
        if (!valid_utf8(value))
          return std::unexpected(error(error_code::invalid_argument, "request contains invalid UTF-8"));
      } else if (field->cpp_type() == ::google::protobuf::FieldDescriptor::CPPTYPE_ENUM) {
        const auto number = field->is_repeated() ? reflection->GetRepeatedEnumValue(message, field, index)
                                                 : reflection->GetEnumValue(message, field);
        if (field->enum_type()->FindValueByNumber(number) == nullptr)
          return std::unexpected(error(error_code::invalid_argument, "request contains an unknown enum value"));
      } else if (field->cpp_type() == ::google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE) {
        const auto& nested =
            field->is_repeated() ? reflection->GetRepeatedMessage(message, field, index) : reflection->GetMessage(message, field);
        if (auto checked = validate_message(nested); !checked)
          return checked;
      }
    }
  }
  return {};
}

} // namespace

auto rpc_semantics(rpc_operation operation) noexcept -> const rpc_operation_semantics& {
  return policies[static_cast<std::size_t>(operation)];
}

auto rpc_streams(rpc_operation operation) noexcept -> bool {
  return rpc_semantics(operation).idempotency_ == rpc_idempotency::stream_cursor;
}

auto rpc_transport_deadline(rpc_operation operation) noexcept -> std::chrono::milliseconds {
  const auto& policy = rpc_semantics(operation);
  return rpc_streams(operation) ? policy.maximum_deadline_ : policy.default_deadline_;
}

auto authorize_rpc_capability(rpc_operation operation, const rpc_capability_probe& probe) -> std::expected<void, error> {
  const auto& policy = rpc_semantics(operation);
  if (policy.capability_.empty() || !probe)
    return {};
  if (!probe(policy.capability_).has_value())
    return std::unexpected(capability_refusal(policy));
  return {};
}

auto rpc_authorization_scope(rpc_operation operation) noexcept -> std::string_view {
  switch (operation) {
  case rpc_operation::start_run:
    return "run.start";
  case rpc_operation::get_run:
  case rpc_operation::watch_run:
    return "run.observe";
  case rpc_operation::watch_console:
    return "transcript.read";
  case rpc_operation::watch_models:
    return "session.read";
  case rpc_operation::get_artifact:
  case rpc_operation::list_artifacts:
  case rpc_operation::download_artifact:
    return "artifact.read";
  case rpc_operation::begin_artifact_upload:
  case rpc_operation::upload_artifact:
  case rpc_operation::get_artifact_upload:
  case rpc_operation::commit_artifact_upload:
  case rpc_operation::abort_artifact_upload:
    return "artifact.write";
  default:
    return {};
  }
}

auto authorize_rpc_scope(rpc_operation operation, std::span<const std::string> scopes) -> std::expected<void, error> {
  if (std::ranges::contains(scopes, std::string{"centurion.local.v1"})) {
    return {};
  }
  const auto required = rpc_authorization_scope(operation);
  if (!required.empty() && !std::ranges::contains(scopes, required)) {
    return std::unexpected(error(error_code::permission_denied, "authenticated principal lacks the required operation scope"));
  }
  return {};
}

auto validate_rpc_idempotency(rpc_operation operation, const ::google::protobuf::Message& request) -> std::expected<void, error> {
  const auto& policy           = rpc_semantics(operation);
  const auto* descriptor       = request.GetDescriptor()->FindFieldByName("request_id");
  const auto  carries_identity = descriptor != nullptr &&
                                 descriptor->cpp_type() == ::google::protobuf::FieldDescriptor::CPPTYPE_STRING &&
                                 !descriptor->is_repeated();
  switch (policy.idempotency_) {
  case rpc_idempotency::request_ledger:
  case rpc_idempotency::offset_resume:
    // Both require a non-empty durable request identity on the wire. For
    // `request_ledger` it keys the durable dedup row; for `offset_resume` it
    // correlates the chunk stream to its begin-ledger admission and audit record,
    // while exactly-once itself is enforced by the committed offset (ADR-0032).
    if (!carries_identity || request.GetReflection()->GetString(request, descriptor).empty())
      return std::unexpected(error(error_code::invalid_argument, "request requires a durable request identity"));
    return {};
  case rpc_idempotency::achieved_state:
    if (carries_identity && request.GetReflection()->GetString(request, descriptor).empty())
      return std::unexpected(error(error_code::invalid_argument, "request requires a durable request identity"));
    return {};
  case rpc_idempotency::read_only:
  case rpc_idempotency::stream_cursor:
    if (carries_identity && !request.GetReflection()->GetString(request, descriptor).empty())
      return std::unexpected(error(error_code::invalid_argument, "non-mutating request must not carry a request identity"));
    return {};
  }
  return {};
}

auto validate_rpc_call(rpc_operation operation, const rpc_call_context& context, bool durable_commit)
    -> std::expected<void, error> {
  if (durable_commit)
    return {};
  if (context.stop_.stop_requested())
    return std::unexpected(error(error_code::cancelled, "request cancelled before commit"));
  const auto& policy  = rpc_semantics(operation);
  const auto  timeout = context.requested_deadline_.value_or(policy.default_deadline_);
  if (timeout <= 0ms || timeout > policy.maximum_deadline_)
    return std::unexpected(error(error_code::invalid_argument, "request deadline is outside the operation bound"));
  if (std::chrono::steady_clock::now() - context.started_at_ >= timeout)
    return std::unexpected(error(error_code::deadline_exceeded, "request deadline exceeded before commit"));
  return {};
}

auto validate_rpc_request(rpc_operation operation, const ::google::protobuf::Message& request, const rpc_call_context& context)
    -> std::expected<void, error> {
  if (auto call = validate_rpc_call(operation, context); !call)
    return call;
  if (request.ByteSizeLong() > rpc_semantics(operation).maximum_request_bytes_)
    return std::unexpected(error(error_code::resource_exhausted, "serialized request exceeds the operation limit"));
  return validate_message(request);
}

auto validate_rpc_response(rpc_operation operation, const ::google::protobuf::Message& response) -> std::expected<void, error> {
  if (response.ByteSizeLong() > rpc_semantics(operation).maximum_response_bytes_)
    return std::unexpected(error(error_code::resource_exhausted, "serialized response exceeds the operation limit"));
  return {};
}

auto validate_field_mask(std::span<const std::string_view> paths, std::span<const std::string_view> allowlist,
                         std::span<const std::string_view> immutable_paths, bool has_effective_update)
    -> std::expected<void, error> {
  if (paths.empty() || !has_effective_update)
    return std::unexpected(error(error_code::invalid_argument, "field mask has no effective update"));
  std::vector<std::string_view> sorted(paths.begin(), paths.end());
  std::ranges::sort(sorted);
  for (std::size_t index = 0; index < sorted.size(); ++index) {
    const auto path = sorted[index];
    if (path.empty() || !std::ranges::contains(allowlist, path))
      return std::unexpected(error(error_code::invalid_argument, "field mask contains an unknown path"));
    if (std::ranges::contains(immutable_paths, path))
      return std::unexpected(error(error_code::invalid_argument, "field mask contains an immutable path"));
    if (index > 0U && (path == sorted[index - 1U] || path.starts_with(std::string(sorted[index - 1U]) + ".") ||
                       sorted[index - 1U].starts_with(std::string(path) + ".")))
      return std::unexpected(error(error_code::invalid_argument, "field mask paths overlap"));
  }
  return {};
}

} // namespace centurion::service
