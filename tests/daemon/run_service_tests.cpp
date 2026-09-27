/**
 * @file
 * @brief Verifies canonical run service, dispatch, and watch semantics.
 *
 * The suite covers admission replay, ownership, inspection, pause/resume/cancel fences, durable cursors, notification
 * races, deadlines, cancellation, and transport-neutral RPC gating.
 */
#include "rpc_dispatch.hpp"
#include "rpc_semantics.hpp"
#include "run_service.hpp"

#include <catch2/catch_test_macros.hpp>
#include <centurion/v1/artifact.pb.h>
#include <centurion/v1/health.pb.h>
#include <centurion/v1/workspace.pb.h>

import centurion.notify;
import centurion.runtime.policy;
import centurion.store;

#include <array>
#include <barrier>
#include <chrono>
#include <expected>
#include <filesystem>
#include <format>
#include <future>
#include <latch>
#include <limits>
#include <mutex>
#include <optional>
#include <sqlite3.h>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

class service_workspace {
  std::filesystem::path _path;

public:
  explicit service_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-service-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~service_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  service_workspace(const service_workspace&)                    = delete;
  auto operator=(const service_workspace&) -> service_workspace& = delete;

  [[nodiscard]] auto path() const noexcept -> const std::filesystem::path& {
    return _path;
  }
};

constexpr auto fixed_time() -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'750'000'000'123));
}

TEST_CASE("canonical RPC policies cover every shipped operation with bounded deadlines and messages",
          "[service][rpc][semantics][bounds]") {
  using centurion::service::rpc_operation;
  // Bounded by `rpc_operation_count`, the enum's one stated extent, never by an
  // enumerator named here: a hard-coded final enumerator keeps compiling and keeps
  // passing while proving nothing about anything appended after it.
  for (auto value = 0U; value < centurion::service::rpc_operation_count; ++value) {
    const auto& policy = centurion::service::rpc_semantics(static_cast<rpc_operation>(value));
    CHECK_FALSE(policy.name_.empty());
    CHECK(policy.maximum_request_bytes_ > 0U);
    CHECK(policy.maximum_response_bytes_ > 0U);
    CHECK(policy.default_deadline_.count() > 0);
    CHECK(policy.default_deadline_ <= policy.maximum_deadline_);
  }

  const auto& projection = centurion::service::rpc_semantics(rpc_operation::get_agent_turn);
  CHECK(projection.accepts_field_mask_);
  CHECK_FALSE(centurion::service::rpc_semantics(rpc_operation::start_run).accepts_field_mask_);
}

TEST_CASE("canonical RPC policy rows are positionally bound to their enumerator", "[service][rpc][semantics][binding]") {
  using centurion::service::rpc_operation;
  // `rpc_semantics()` indexes the table purely by position and is guarded only by a
  // size assertion, which still passes when a future enumerator and its row are added
  // at different positions — silently giving every later operation the wrong limits,
  // deadline, and mutating flag. Every row is therefore bound to its enumerator by
  // name here, so a misordered insertion fails loudly instead of drifting.
  constexpr std::array<std::pair<rpc_operation, std::string_view>, 40> bindings{{
      {rpc_operation::start_run, "centurion.v1.RunService.StartRun"},
      {rpc_operation::get_run, "centurion.v1.RunService.GetRun"},
      {rpc_operation::watch_run, "centurion.v1.RunService.WatchRun"},
      {rpc_operation::prepare_run_follow, "centurion.v1.RunService.PrepareRunFollow"},
      {rpc_operation::pause_run, "centurion.v1.RunService.PauseRun"},
      {rpc_operation::resume_run, "centurion.v1.RunService.ResumeRun"},
      {rpc_operation::cancel_run, "centurion.v1.RunService.CancelRun"},
      {rpc_operation::create_console, "centurion.v1.ConsoleService.CreateConsoleSession"},
      {rpc_operation::get_console, "centurion.v1.ConsoleService.GetConsoleSession"},
      {rpc_operation::list_consoles, "centurion.v1.ConsoleService.ListConsoleSessions"},
      {rpc_operation::close_console, "centurion.v1.ConsoleService.CloseConsoleSession"},
      {rpc_operation::submit_console, "centurion.v1.ConsoleService.SubmitConsoleInput"},
      {rpc_operation::watch_console, "centurion.v1.ConsoleService.WatchConsole"},
      {rpc_operation::command_catalog, "centurion.v1.ConsoleService.GetConsoleCommandCatalog"},
      {rpc_operation::refresh_models, "centurion.v1.ConsoleService.RefreshModels"},
      {rpc_operation::list_models, "centurion.v1.ConsoleService.ListModels"},
      {rpc_operation::explain_model, "centurion.v1.ConsoleService.ExplainModel"},
      {rpc_operation::get_console_model_selection, "centurion.v1.ConsoleService.GetConsoleModelSelection"},
      {rpc_operation::select_console_model, "centurion.v1.ConsoleService.SelectConsoleModel"},
      {rpc_operation::watch_models, "centurion.v1.ConsoleService.WatchModels"},
      {rpc_operation::check_health, "centurion.v1.Health.Check"},
      {rpc_operation::list_interactions, "centurion.v1.InteractionService.ListInteractions"},
      {rpc_operation::answer_interaction, "centurion.v1.InteractionService.AnswerInteraction"},
      {rpc_operation::register_workspace, "centurion.v1.WorkspaceService.RegisterWorkspace"},
      {rpc_operation::unregister_workspace, "centurion.v1.WorkspaceService.UnregisterWorkspace"},
      {rpc_operation::list_workspaces, "centurion.v1.WorkspaceService.ListWorkspaces"},
      {rpc_operation::show_workspace, "centurion.v1.WorkspaceService.ShowWorkspace"},
      {rpc_operation::select_workspace, "centurion.v1.WorkspaceService.SelectWorkspace"},
      {rpc_operation::get_agent_turn, "centurion.v1.AgentService.GetAgentTurn"},
      {rpc_operation::get_artifact, "centurion.v1.ArtifactService.GetArtifact"},
      {rpc_operation::list_artifacts, "centurion.v1.ArtifactService.ListArtifacts"},
      {rpc_operation::download_artifact, "centurion.v1.ArtifactService.DownloadArtifact"},
      {rpc_operation::begin_artifact_upload, "centurion.v1.ArtifactService.BeginArtifactUpload"},
      {rpc_operation::upload_artifact, "centurion.v1.ArtifactService.UploadArtifact"},
      {rpc_operation::get_artifact_upload, "centurion.v1.ArtifactService.GetArtifactUpload"},
      {rpc_operation::commit_artifact_upload, "centurion.v1.ArtifactService.CommitArtifactUpload"},
      {rpc_operation::abort_artifact_upload, "centurion.v1.ArtifactService.AbortArtifactUpload"},
      {rpc_operation::start_bundle_run, "centurion.v1.RunService.StartBundleRun"},
      {rpc_operation::list_workflow_bundles, "centurion.v1.RunService.ListWorkflowBundles"},
      {rpc_operation::list_run_executions, "centurion.v1.RunService.ListRunExecutions"},
  }};
  static_assert(bindings.size() == static_cast<std::size_t>(rpc_operation::list_run_executions) + 1U,
                "every enumerator must be bound to its canonical method name");

  // A size check alone is satisfied by a duplicated entry paired with an
  // omission: the count stays correct while one enumerator is bound twice and
  // another never appears, silently leaving that row's canonical name unchecked
  // below. This asserts, at compile time, that every enumerator appears in the
  // binding list exactly once, so a duplicate-plus-omission fails to compile
  // instead of passing vacuously. The bound comes from the table, which the size
  // assertion above already ties to the enum, so an appended enumerator cannot
  // fall outside this proof while still compiling.
  static_assert(
      [](const auto& table) constexpr {
        for (auto value = 0U; value < table.size(); ++value) {
          const auto  probed      = static_cast<rpc_operation>(value);
          std::size_t occurrences = 0U;
          for (const auto& entry : table) {
            if (entry.first == probed) {
              ++occurrences;
            }
          }
          if (occurrences != 1U) {
            return false;
          }
        }
        return true;
      }(bindings),
      "each rpc_operation enumerator must appear in the binding list exactly once");

  for (const auto& [operation, name] : bindings) {
    INFO(name);
    CHECK(centurion::service::rpc_semantics(operation).name_ == name);
  }
}

TEST_CASE("ArtifactService operations register their ADR-0032 capability, idempotency, and streaming semantics",
          "[service][rpc][semantics][artifact]") {
  using centurion::service::rpc_idempotency;
  using centurion::service::rpc_operation;
  using centurion::service::rpc_semantics;
  using centurion::service::rpc_streams;

  struct expectation {
    rpc_operation    operation;
    std::string_view capability;
    rpc_idempotency  idempotency;
    bool             mutating;
    bool             stream;
  };

  // Capability split follows ADR-0032 "Artifact authority and transfer": metadata
  // reads, offset download, and durable upload staging negotiate independently.
  // Begin is keyed by a durable request ledger; Upload is exactly-once by committed
  // offset (`offset_resume`), not a per-chunk ledger; Commit/Abort converge to a
  // terminal published/aborted state, so a new equivalent request is achieved-state.
  constexpr std::array<expectation, 8> expectations{{
      {rpc_operation::get_artifact, "centurion.artifacts.metadata", rpc_idempotency::read_only, false, false},
      {rpc_operation::list_artifacts, "centurion.artifacts.metadata", rpc_idempotency::read_only, false, false},
      {rpc_operation::download_artifact, "centurion.artifacts.download", rpc_idempotency::stream_cursor, false, true},
      {rpc_operation::begin_artifact_upload, "centurion.artifacts.upload", rpc_idempotency::request_ledger, true, false},
      {rpc_operation::upload_artifact, "centurion.artifacts.upload", rpc_idempotency::offset_resume, true, false},
      {rpc_operation::get_artifact_upload, "centurion.artifacts.upload", rpc_idempotency::read_only, false, false},
      {rpc_operation::commit_artifact_upload, "centurion.artifacts.upload", rpc_idempotency::achieved_state, true, false},
      {rpc_operation::abort_artifact_upload, "centurion.artifacts.upload", rpc_idempotency::achieved_state, true, false},
  }};

  for (const auto& [operation, capability, idempotency, mutating, stream] : expectations) {
    const auto& policy = rpc_semantics(operation);
    INFO(policy.name_);
    CHECK(policy.capability_ == capability);
    CHECK(policy.idempotency_ == idempotency);
    CHECK(policy.mutating_ == mutating);
    CHECK_FALSE(policy.accepts_field_mask_);
    CHECK(rpc_streams(operation) == stream);
    CHECK(policy.default_deadline_ <= policy.maximum_deadline_);
  }

  // Only DownloadArtifact resumes from a durable offset cursor; the client-streamed
  // upload is a ledgered mutation, not a server durable-cursor stream.
  CHECK(rpc_streams(rpc_operation::download_artifact));
  CHECK_FALSE(rpc_streams(rpc_operation::upload_artifact));
}

TEST_CASE("canonical RPC streams keep their declared long-lived deadline", "[service][rpc][semantics][stream][deadline]") {
  using namespace std::chrono_literals;
  using centurion::service::rpc_operation;
  using centurion::service::rpc_streams;
  using centurion::service::rpc_transport_deadline;

  // Exactly the durable-cursor server streams are exempt from the unary boundary.
  CHECK(rpc_streams(rpc_operation::watch_run));
  CHECK(rpc_streams(rpc_operation::watch_console));
  CHECK(rpc_streams(rpc_operation::watch_models));
  CHECK_FALSE(rpc_streams(rpc_operation::get_run));
  CHECK_FALSE(rpc_streams(rpc_operation::start_run));

  // A transport whose wire carries no caller deadline must request the operation's
  // declared maximum for a stream. Leaving `requested_deadline_` unset silently
  // truncated every watch to the 30s unary default.
  for (const auto operation : {rpc_operation::watch_run, rpc_operation::watch_console, rpc_operation::watch_models}) {
    const auto& policy = centurion::service::rpc_semantics(operation);
    CHECK(rpc_transport_deadline(operation) == policy.maximum_deadline_);
    CHECK(rpc_transport_deadline(operation) == 24h);
    CHECK(policy.default_deadline_ == 30s);

    // The truncation this replaces: a stream that has been running for ten minutes.
    const centurion::service::rpc_call_context truncated{.started_at_         = std::chrono::steady_clock::now() - 10min,
                                                         .requested_deadline_ = policy.default_deadline_};
    CHECK_FALSE(centurion::service::validate_rpc_call(operation, truncated).has_value());

    const centurion::service::rpc_call_context wired{.started_at_         = std::chrono::steady_clock::now() - 10min,
                                                     .requested_deadline_ = rpc_transport_deadline(operation)};
    CHECK(centurion::service::validate_rpc_call(operation, wired).has_value());
  }

  CHECK(rpc_transport_deadline(rpc_operation::get_run) ==
        centurion::service::rpc_semantics(rpc_operation::get_run).default_deadline_);
}

TEST_CASE("canonical RPC idempotency and capability contracts are enforced, not merely declared",
          "[service][rpc][semantics][idempotency][capability]") {
  using centurion::service::error_code;
  using centurion::service::rpc_operation;

  // request_ledger operations must carry a durable request identity.
  centurion::service::start_run_request anonymous;
  anonymous.set_workflow_definition_id("01990000-0000-7000-8000-0000000000ff");
  auto result = centurion::service::validate_rpc_idempotency(rpc_operation::start_run, anonymous);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == error_code::invalid_argument);

  anonymous.set_request_id("01990000-0000-7000-8000-000000000001");
  CHECK(centurion::service::validate_rpc_idempotency(rpc_operation::start_run, anonymous).has_value());

  // Non-mutating operations must not carry one at all.
  centurion::service::get_run_request read;
  read.set_run_id("01990000-0000-7000-8000-000000000002");
  CHECK(centurion::service::validate_rpc_idempotency(rpc_operation::get_run, read).has_value());

  // UploadArtifact is `offset_resume` (ADR-0032): exactly-once by committed offset, not a
  // per-chunk ledger. The class must still enforce a durable begin-correlated request
  // identity, so an identity-less chunk is rejected and one carrying it is accepted. This
  // pins the enforced semantics to the declared class so the label cannot silently drift
  // back to a request_ledger it does not implement.
  CHECK(centurion::service::rpc_semantics(rpc_operation::upload_artifact).idempotency_ ==
        centurion::service::rpc_idempotency::offset_resume);
  centurion::v1::UploadArtifactRequest chunk;
  chunk.set_console_session_id("01990000-0000-7000-8000-000000000003");
  chunk.set_upload_id("01990000-0000-7000-8000-000000000004");
  auto without_identity = centurion::service::validate_rpc_idempotency(rpc_operation::upload_artifact, chunk);
  REQUIRE_FALSE(without_identity.has_value());
  CHECK(without_identity.error().code() == error_code::invalid_argument);
  chunk.set_request_id("01990000-0000-7000-8000-000000000005");
  CHECK(centurion::service::validate_rpc_idempotency(rpc_operation::upload_artifact, chunk).has_value());

  // An operation whose declared capability the daemon does not advertise fails closed.
  const auto absent =
      centurion::service::authorize_rpc_capability(rpc_operation::list_workspaces, [](std::string_view) { return std::nullopt; });
  REQUIRE_FALSE(absent.has_value());
  CHECK(absent.error().code() == error_code::unavailable);

  // An advertised-but-degraded capability is the owning service's decision, not a
  // dispatch rejection: gating on it would make a durable read require live readiness.
  CHECK(centurion::service::authorize_rpc_capability(rpc_operation::get_agent_turn, [](std::string_view) {
          return std::optional<std::uint32_t>{0U};
        }).has_value());

  // The baseline run/health surface declares no capability and is never gated here.
  // WatchRun's empty capability is the same deliberate choice, not an oversight: the
  // advertised set has no key naming run execution, and the console `run_query`/
  // `run_control` projections resolve to `available(...) ? 1U : 0U`, so binding one
  // here would gate in appearance and never refuse. Whether the run surface should
  // grow a key of its own is the open decision tracked by task 5882; until it does,
  // wiring the capability field must not change this operation's effective
  // authorization.
  CHECK(centurion::service::rpc_semantics(rpc_operation::watch_run).capability_.empty());
  CHECK(centurion::service::authorize_rpc_capability(rpc_operation::watch_run, [](std::string_view) {
          return std::nullopt;
        }).has_value());
}

// The dispatch half of the fail-closed workspace design. The advertisement half
// (`workspace_readiness`, the console adapter, the listener health pair) decides
// whether a key resolves; this pins what the gate does with that answer for the
// five workspace operations, which is the effect the whole design exists to
// produce. Written from `rpc_semantics.cpp`'s declared table and the refusal the
// transport contract specifies, not from a captured message.
TEST_CASE("the dispatch gate fails every workspace operation closed on an unresolved capability",
          "[service][rpc][semantics][capability][workspace]") {
  using centurion::service::authorize_rpc_capability;
  using centurion::service::error_code;
  using centurion::service::rpc_operation;

  // The binding under test, restated from the contract rather than read back
  // from the table: the four operator-facing registry operations share one key,
  // and explicit console selection is a separate key with its own evidence.
  constexpr std::string_view                                      registry  = "centurion.workspace.registry";
  constexpr std::string_view                                      selection = "centurion.workspace.selection";
  const std::array<std::pair<rpc_operation, std::string_view>, 5> bound{{
      {rpc_operation::register_workspace, registry},
      {rpc_operation::unregister_workspace, registry},
      {rpc_operation::list_workspaces, registry},
      {rpc_operation::show_workspace, registry},
      {rpc_operation::select_workspace, selection},
  }};

  // A probe that resolves exactly one key and fails every other closed — the
  // shape `workspace_capability_probe` produces for a daemon whose registry
  // schema is not queryable but whose selection schema is.
  const auto only = [](std::string_view advertised, std::optional<std::uint32_t> version) {
    return [advertised, version](std::string_view key) -> std::optional<std::uint32_t> {
      return key == advertised ? version : std::nullopt;
    };
  };

  for (const auto& [operation, capability] : bound) {
    INFO(centurion::service::rpc_semantics(operation).name_);
    CHECK(centurion::service::rpc_semantics(operation).capability_ == capability);

    // Unresolved — the registry probe failed, or nobody owns the key at all.
    // The refusal is the canonical structured one: `unavailable`, naming the
    // capability, and produced before any repository is touched.
    const auto denied = authorize_rpc_capability(operation, [](std::string_view) { return std::nullopt; });
    REQUIRE_FALSE(denied.has_value());
    CHECK(denied.error().code() == error_code::unavailable);
    CHECK(denied.error().message() == std::format("required capability {} is not advertised", capability));

    // Advertised at version 1 admits the operation.
    CHECK(authorize_rpc_capability(operation, only(capability, 1U)).has_value());

    // Load-bearing asymmetry, pinned deliberately: the gate rejects on an
    // *absent* value, never on the value itself, so a capability present at `0`
    // passes. That is why the registry and selection keys — which health always
    // publishes, carrying readiness in the value via `.value_or(0U)` — must be
    // resolved through the probe and not read out of the health map, and why the
    // two model-facing tool keys are emitted only when advertised. A later change
    // that "hardens" this gate to reject `0`, or that turns an unmet tool key
    // into a published zero, is confronting a deliberate decision, not a bug.
    CHECK(authorize_rpc_capability(operation, only(capability, 0U)).has_value());

    // Per-key binding: advertising the *other* workspace key does not admit this
    // operation, so a partially degraded daemon degrades per layer.
    const auto other   = capability == registry ? selection : registry;
    const auto crossed = authorize_rpc_capability(operation, only(other, 1U));
    REQUIRE_FALSE(crossed.has_value());
    CHECK(crossed.error().code() == error_code::unavailable);
  }
}

// Companion to the positional name binding above, for the other half of the row a
// misordered or forgotten insertion corrupts. The name binding proves a row belongs
// to its enumerator; this proves the row's *gate* does. Without an exhaustive
// enumeration, a new operation that declares no capability, or one whose key is
// silently retargeted at a neighbouring key, is indistinguishable from an operation
// deliberately left open — and an operation with no declared key is not gated at all.
//
// The expectations below are restated from the contract each capability names, not
// read back from `rpc_semantics.cpp`: a test that copies the table it checks proves
// only that the table equals itself.
TEST_CASE("every canonical RPC operation is bound to its declared capability, or deliberately to none",
          "[service][rpc][semantics][binding][capability]") {
  using centurion::service::authorize_rpc_capability;
  using centurion::service::error_code;
  using centurion::service::rpc_operation;

  // An empty expectation asserts a *deliberately* ungated operation: Health.Check is
  // the negotiation surface a client must reach before it can present a capability,
  // and the three baseline run operations have no key in the advertised set that
  // names run execution. Binding the console `run_query`/`run_control` projections
  // instead would not tighten anything: `console_service.cpp` resolves both to
  // `available(...) ? 1U : 0U`, so the key is always present, and a gate that
  // refuses only on an absent value could never refuse — gated in appearance,
  // ungated in effect.
  constexpr std::array<std::pair<rpc_operation, std::string_view>, centurion::service::rpc_operation_count> gates{{
      {rpc_operation::start_run, ""},
      {rpc_operation::get_run, ""},
      {rpc_operation::watch_run, ""},
      {rpc_operation::prepare_run_follow, "centurion.console.run_query"},
      {rpc_operation::pause_run, "centurion.console.run_control"},
      {rpc_operation::resume_run, "centurion.console.run_control"},
      {rpc_operation::cancel_run, "centurion.console.run_control"},
      {rpc_operation::create_console, "centurion.console"},
      {rpc_operation::get_console, "centurion.console"},
      {rpc_operation::list_consoles, "centurion.console"},
      {rpc_operation::close_console, "centurion.console"},
      {rpc_operation::submit_console, "centurion.console"},
      {rpc_operation::watch_console, "centurion.console"},
      {rpc_operation::command_catalog, "centurion.console.command_catalog"},
      {rpc_operation::refresh_models, "centurion.console.models_refresh"},
      {rpc_operation::list_models, "centurion.console.models_catalog"},
      {rpc_operation::explain_model, "centurion.console.models_catalog"},
      {rpc_operation::get_console_model_selection, "centurion.console.models_selection"},
      {rpc_operation::select_console_model, "centurion.console.models_selection"},
      {rpc_operation::watch_models, "centurion.console.models_watch"},
      {rpc_operation::check_health, ""},
      {rpc_operation::list_interactions, "centurion.interactions"},
      {rpc_operation::answer_interaction, "centurion.interactions"},
      {rpc_operation::register_workspace, "centurion.workspace.registry"},
      {rpc_operation::unregister_workspace, "centurion.workspace.registry"},
      {rpc_operation::list_workspaces, "centurion.workspace.registry"},
      {rpc_operation::show_workspace, "centurion.workspace.registry"},
      {rpc_operation::select_workspace, "centurion.workspace.selection"},
      {rpc_operation::get_agent_turn, "centurion.agent.generalized_turns"},
      {rpc_operation::get_artifact, "centurion.artifacts.metadata"},
      {rpc_operation::list_artifacts, "centurion.artifacts.metadata"},
      {rpc_operation::download_artifact, "centurion.artifacts.download"},
      {rpc_operation::begin_artifact_upload, "centurion.artifacts.upload"},
      {rpc_operation::upload_artifact, "centurion.artifacts.upload"},
      {rpc_operation::get_artifact_upload, "centurion.artifacts.upload"},
      {rpc_operation::commit_artifact_upload, "centurion.artifacts.upload"},
      {rpc_operation::abort_artifact_upload, "centurion.artifacts.upload"},
      {rpc_operation::start_bundle_run, "centurion.workflow.bundles"},
      {rpc_operation::list_workflow_bundles, "centurion.workflow.bundles"},
      {rpc_operation::list_run_executions, ""},
  }};
  static_assert(gates.size() == centurion::service::rpc_operation_count,
                "every enumerator must have a declared capability expectation");

  // Same duplicate-plus-omission guard the name binding uses: a size check alone is
  // satisfied by one enumerator listed twice and another never listed, which would
  // leave the omitted operation's gate unchecked while the count still matches.
  // Bounded by `rpc_operation_count` rather than by a named enumerator, which is
  // how `start_bundle_run` and `list_workflow_bundles` previously shipped with no
  // asserted gate behaviour at all while this assertion still read as exhaustive.
  static_assert(
      [](const auto& table) constexpr {
        for (auto value = 0U; value < centurion::service::rpc_operation_count; ++value) {
          const auto  probed      = static_cast<rpc_operation>(value);
          std::size_t occurrences = 0U;
          for (const auto& entry : table) {
            if (entry.first == probed) {
              ++occurrences;
            }
          }
          if (occurrences != 1U) {
            return false;
          }
        }
        return true;
      }(gates),
      "each rpc_operation enumerator must appear in the capability list exactly once");

  // A probe that resolves nothing: the daemon advertises no capability at all.
  const auto advertises_nothing = [](std::string_view) { return std::optional<std::uint32_t>{}; };

  for (const auto& [operation, capability] : gates) {
    const auto& policy = centurion::service::rpc_semantics(operation);
    INFO(policy.name_);
    CHECK(policy.capability_ == capability);

    // The declaration is not merely recorded, it decides admission. A declared key
    // fails closed against a daemon advertising nothing; an empty declaration admits.
    const auto authorized = authorize_rpc_capability(operation, advertises_nothing);
    if (capability.empty()) {
      CHECK(authorized.has_value());
    } else {
      REQUIRE_FALSE(authorized.has_value());
      CHECK(authorized.error().code() == error_code::unavailable);
      CHECK(authorized.error().message() == std::format("required capability {} is not advertised", capability));

      // Per-key, not per-daemon: advertising every *other* declared key still
      // refuses this one, so retargeting a row at a neighbouring key is caught.
      const auto everything_else = [key = capability](std::string_view probed) {
        return probed == key ? std::optional<std::uint32_t>{} : std::optional<std::uint32_t>{1U};
      };
      CHECK_FALSE(authorize_rpc_capability(operation, everything_else).has_value());

      // The typed detail, asserted exhaustively here rather than only for the
      // workspace rows, because the property that matters is a *negative* one and
      // a negative is only worth anything when it is checked against everything.
      // `WorkspaceErrorDetail` is workspace-shaped: attaching it to an artifact or
      // console refusal would tell a client a workspace operation failed when none
      // was attempted. Enumerating all 37 operations means any future widening of
      // the producer — including one that packs the detail unconditionally in the
      // gate — fails here rather than shipping as a silently over-broad error.
      //
      // Expectation restated from the contract, not read back from the producer:
      // a method of `centurion.v1.WorkspaceService` carries exactly one detail,
      // and every other operation carries none.
      const auto wire          = authorized.error().detail();
      const auto expects_typed = policy.name_.starts_with("centurion.v1.WorkspaceService.");
      REQUIRE(wire.details_size() == (expects_typed ? 1 : 0));
      if (expects_typed) {
        ::centurion::v1::WorkspaceErrorDetail typed;
        REQUIRE(wire.details(0).UnpackTo(&typed));
        // Reason 8, the symbol that had no producer before this. It is uniform
        // across every refusal by design: the configured, operational, and
        // authorized axes collapse into one `nullopt` before reaching the gate,
        // and reporting which axis failed would disclose deployment configuration
        // and per-principal authorization to a caller that was just refused.
        CHECK(typed.reason() == ::centurion::v1::WORKSPACE_FAILURE_REASON_CAPABILITY_UNAVAILABLE);
        // The key the client must negotiate, which it can already enumerate from
        // the ungated `Health.Check` surface, so naming it discloses nothing new.
        REQUIRE(typed.has_required_capability());
        CHECK(typed.required_capability() == capability);
        // No workspace identity: the gate runs before request validation, so any
        // identity here would be unvalidated caller input echoed back.
        CHECK_FALSE(typed.has_workspace_id());
        CHECK_FALSE(typed.has_current_revision());
      }
    }
  }
}

// The detail is additive and nothing else moved. Six milestone cycles were blocked
// for claims outrunning the code, so the two client-observable facts that existed
// before the producer are restated here as their own case: a client parsing only
// `code` and `message` — every client shipped to date — must be unaffected, and the
// admission decision must be untouched. This milestone is exactly read-only, so a
// change to *whether* an operation is admitted is out of scope by construction.
TEST_CASE("the capability refusal detail is additive and changes neither the refusal code, message, nor admission",
          "[service][rpc][semantics][capability][workspace]") {
  using centurion::service::authorize_rpc_capability;
  using centurion::service::error_code;
  using centurion::service::rpc_operation;

  constexpr auto registry = std::string_view{"centurion.workspace.registry"};
  const auto     nothing  = [](std::string_view) { return std::optional<std::uint32_t>{}; };

  const auto refused = authorize_rpc_capability(rpc_operation::register_workspace, nothing);
  REQUIRE_FALSE(refused.has_value());
  // Unchanged, and pinned end to end over a real socket by the listener suite.
  CHECK(refused.error().code() == error_code::unavailable);
  CHECK(refused.error().message() == std::format("required capability {} is not advertised", registry));
  CHECK(refused.error().detail().code() == ::centurion::v1::ERROR_CODE_UNAVAILABLE);
  // `unavailable` is a retryable classification and the detail must not have
  // silently reclassified the failure by tripping the canonical error contract —
  // an invalid typed detail is swallowed into an `internal` error, so this
  // distinguishes "detail attached" from "detail rejected and error rewritten".
  CHECK(refused.error().detail().retryable());

  // Admission is untouched on every axis the gate has: an advertised key still
  // admits, and the deliberately ungated rows are still ungated. If a producer
  // change ever alters who is refused, it fails here.
  const auto advertises_registry = [registry](std::string_view key) {
    return key == registry ? std::optional<std::uint32_t>{1U} : std::optional<std::uint32_t>{};
  };
  CHECK(authorize_rpc_capability(rpc_operation::register_workspace, advertises_registry).has_value());
  // Value-agnostic: a key present at `0` still passes.
  const auto degraded_registry = [registry](std::string_view key) {
    return key == registry ? std::optional<std::uint32_t>{0U} : std::optional<std::uint32_t>{};
  };
  CHECK(authorize_rpc_capability(rpc_operation::register_workspace, degraded_registry).has_value());
  // An empty probe disables the gate for a workspace operation exactly as before,
  // so no detail can be produced on a transport that supplies no probe.
  CHECK(authorize_rpc_capability(rpc_operation::register_workspace, {}).has_value());
  for (const auto operation :
       {rpc_operation::start_run, rpc_operation::get_run, rpc_operation::watch_run, rpc_operation::check_health})
    CHECK(authorize_rpc_capability(operation, nothing).has_value());
}

TEST_CASE("canonical RPC validation rejects size, unknown fields, UTF-8, enum and expired calls",
          "[service][rpc][semantics][validation]") {
  using namespace std::chrono_literals;
  using centurion::service::error_code;
  using centurion::service::rpc_operation;

  centurion::service::start_run_request oversized;
  oversized.mutable_input()->mutable_fields()->operator[]("payload").set_string_value(std::string(300U * 1024U, 'x'));
  auto result = centurion::service::validate_rpc_request(rpc_operation::start_run, oversized);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == error_code::resource_exhausted);

  centurion::service::get_run_request unknown;
  unknown.GetReflection()->MutableUnknownFields(&unknown)->AddVarint(99, 1);
  result = centurion::service::validate_rpc_request(rpc_operation::get_run, unknown);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == error_code::invalid_argument);

  centurion::service::get_run_request invalid_utf8;
  invalid_utf8.set_run_id(std::string("\xC3\x28", 2));
  result = centurion::service::validate_rpc_request(rpc_operation::get_run, invalid_utf8);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == error_code::invalid_argument);

  ::centurion::v1::ListInteractionsRequest invalid_enum;
  const auto*                              statuses = invalid_enum.GetDescriptor()->FindFieldByName("statuses");
  invalid_enum.GetReflection()->AddEnumValue(&invalid_enum, statuses, 999);
  result = centurion::service::validate_rpc_request(rpc_operation::list_interactions, invalid_enum);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == error_code::invalid_argument);

  centurion::service::rpc_call_context expired{.started_at_ = std::chrono::steady_clock::now() - 11s, .requested_deadline_ = 10s};
  result = centurion::service::validate_rpc_call(rpc_operation::get_run, expired);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == error_code::deadline_exceeded);

  centurion::service::rpc_call_context excessive{.requested_deadline_ = 61s};
  result = centurion::service::validate_rpc_call(rpc_operation::get_run, excessive);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == error_code::invalid_argument);
}

TEST_CASE("canonical RPC cancellation and field masks preserve the durable commit boundary",
          "[service][rpc][semantics][cancel][field-mask]") {
  using centurion::service::error_code;
  using centurion::service::rpc_operation;
  std::stop_source cancelled;
  cancelled.request_stop();
  const centurion::service::rpc_call_context context{.stop_ = cancelled.get_token()};
  auto                                       result = centurion::service::validate_rpc_call(rpc_operation::pause_run, context);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == error_code::cancelled);
  CHECK(centurion::service::validate_rpc_call(rpc_operation::pause_run, context, true).has_value());

  constexpr std::array<std::string_view, 3> allowlist{"title", "settings", "settings.mode"};
  constexpr std::array<std::string_view, 1> immutable{"id"};
  const std::array<std::string_view, 1>     valid{"title"};
  CHECK(centurion::service::validate_field_mask(valid, allowlist, immutable, true).has_value());

  const std::array<std::string_view, 1> unknown{"missing"};
  result = centurion::service::validate_field_mask(unknown, allowlist, immutable, true);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == error_code::invalid_argument);

  const std::array<std::string_view, 2> overlap{"settings", "settings.mode"};
  CHECK_FALSE(centurion::service::validate_field_mask(overlap, allowlist, immutable, true).has_value());
  CHECK_FALSE(centurion::service::validate_field_mask(valid, allowlist, immutable, false).has_value());

  ::centurion::v1::CheckResponse oversized_response;
  for (auto index = 0; index < 8'000; ++index)
    (*oversized_response.mutable_capabilities())[std::format("capability-{:05}", index)] = 1U;
  result = centurion::service::validate_rpc_response(rpc_operation::check_health, oversized_response);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == error_code::resource_exhausted);
}

auto open_database(const std::filesystem::path& path, bool create = true) -> centurion::store::database {
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = path, .create_ = create});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto prepare_database(centurion::store::database& connection) -> void {
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

auto insert_definition(centurion::store::workflow_repository& repository) -> void {
  auto inserted = repository.insert_definition(centurion::store::workflow_definition{
      .id_                    = "01980000-0000-7000-8000-000000001001",
      .name_                  = "embedded-service",
      .version_               = 1,
      .source_                = "return workflow.complete({ ok = true })\n",
      .source_sha256_         = std::string(64, 'b'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = centurion::store::workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = fixed_time(),
  });
  INFO((inserted.has_value() ? std::string_view{} : inserted.error().message()));
  REQUIRE(inserted.has_value());
}

auto default_admission_snapshots() -> std::pair<std::string, std::string> {
  const auto configuration = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

auto start_request(std::string request_id = "01980000-0000-7000-8000-000000001010") -> centurion::service::start_run_request {
  centurion::service::start_run_request request;
  request.set_request_id(std::move(request_id));
  request.set_workflow_definition_id("01980000-0000-7000-8000-000000001001");
  (*request.mutable_input()->mutable_fields())["goal"].set_string_value("test embedded adapter");
  request.set_auto_resume(true);
  return request;
}

auto link_control_console(const std::filesystem::path& path, std::string_view run_id) -> void {
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  const auto sql     = std::format(R"sql(
insert into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('01980000-0000-7000-8000-000000001080', 'principal:operator', 'open', 1, 1);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
values ('01980000-0000-7000-8000-000000001081', '01980000-0000-7000-8000-000000001080', 1,
        'command_request', '{{}}', 1);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values ('01980000-0000-7000-8000-000000001080', '{}',
        '01980000-0000-7000-8000-000000001081', 'workflow_command', 1);
)sql",
                                   run_id);
  char*      failure = nullptr;
  INFO(sql);
  REQUIRE(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &failure) == SQLITE_OK);
  sqlite3_free(failure);
  sqlite3_close(raw);
}

// ---------------------------------------------------------------------------
// follow test helpers
// ---------------------------------------------------------------------------

// Definition for follow tests uses a distinct id so it can coexist in
// isolated per-test databases without conflicting with the service tests above.
constexpr std::string_view follow_definition_id = "01981000-0000-7000-8000-000000000001";
constexpr std::string_view follow_run_id        = "01981000-0000-7000-8000-000000000010";
constexpr std::string_view follow_run_id_2      = "01981000-0000-7000-8000-000000000011";
constexpr std::string_view follow_run_id_3      = "01981000-0000-7000-8000-000000000012";

auto insert_follow_definition(centurion::store::workflow_repository& repository) -> void {
  auto inserted = repository.insert_definition(centurion::store::workflow_definition{
      .id_                    = std::string(follow_definition_id),
      .name_                  = "follow-test",
      .version_               = 1,
      .source_                = "return true\n",
      .source_sha256_         = std::string(64, 'f'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = centurion::store::workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = fixed_time(),
  });
  INFO((inserted.has_value() ? std::string_view{} : inserted.error().message()));
  REQUIRE(inserted.has_value());
}

auto create_follow_run(centurion::store::workflow_repository& repository, std::string_view run_id, std::string_view event_id)
    -> void {
  auto created = repository.create_run(centurion::store::new_workflow_run{
      .id_                    = std::string(run_id),
      .definition_id_         = std::string(follow_definition_id),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = default_admission_snapshots().first,
      .budget_snapshot_json_  = default_admission_snapshots().second,
      .auto_resume_           = true,
      .event_id_              = std::string(event_id),
      .correlation_id_        = std::string(run_id),
      .started_payload_json_  = "{}",
      .created_at_            = fixed_time(),
  });
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
}

auto commit_status_changed(centurion::store::workflow_repository& repository, std::string_view run_id,
                           centurion::store::run_status from, centurion::store::run_status to, std::uint64_t expected_seq,
                           std::string_view event_id) -> void {
  auto result = repository.transition_run(centurion::store::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = from,
      .expected_sequence_  = expected_seq,
      .target_status_      = to,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = std::string(event_id),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::string(run_id),
      .payload_json_       = "{}",
      .created_at_         = fixed_time() + std::chrono::milliseconds(static_cast<int>(expected_seq)),
  });
  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
}

// Commit a terminal event from `running` status.  Only `running` allows
// transitions to completed/failed/cancelled (transition_allowed enforces this).
auto commit_terminal(centurion::store::workflow_repository& repository, std::string_view run_id,
                     centurion::store::run_status terminal, std::uint64_t expected_seq, std::string_view event_id) -> void {
  const auto [event_type, result_json,
              error_json] = [terminal]() -> std::tuple<std::string, std::optional<std::string>, std::optional<std::string>> {
    switch (terminal) {
    case centurion::store::run_status::completed:
      return {"workflow.completed", R"json({"ok":true})json", std::nullopt};
    case centurion::store::run_status::failed:
      return {"workflow.failed", std::nullopt, R"json({"code":"ERROR_CODE_INTERNAL","message":"test"})json"};
    case centurion::store::run_status::cancelled:
      return {"workflow.cancelled", std::nullopt, std::nullopt};
    default:
      return {"workflow.completed", R"json({"ok":true})json", std::nullopt};
    }
  }();
  const auto payload = terminal == centurion::store::run_status::completed ? R"json({"result":{"ok":true}})json"
                       : terminal == centurion::store::run_status::failed
                           ? R"json({"error":{"code":"ERROR_CODE_INTERNAL","message":"test"}})json"
                           : R"json({})json";
  auto       trans   = repository.transition_run(centurion::store::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = centurion::store::run_status::running,
      .expected_sequence_  = expected_seq,
      .target_status_      = terminal,
      .result_json_        = result_json,
      .error_json_         = error_json,
      .event_id_           = std::string(event_id),
      .event_type_         = event_type,
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::string(run_id),
      .payload_json_       = payload,
      .created_at_         = fixed_time() + std::chrono::milliseconds(static_cast<int>(expected_seq) + 10),
  });
  INFO((trans.has_value() ? std::string_view{} : trans.error().message()));
  REQUIRE(trans.has_value());
}

// Advance a run from pending through running to a terminal state, appending
// three events: pending→runnable (at expected_seq), runnable→running (at
// expected_seq+1), running→terminal (at expected_seq+2).  Returns the
// sequence of the terminal event.
auto advance_to_terminal(centurion::store::workflow_repository& repository, std::string_view run_id, std::uint64_t expected_seq,
                         std::string_view             id_prefix,
                         centurion::store::run_status terminal = centurion::store::run_status::completed) -> std::uint64_t {
  commit_status_changed(repository, run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable,
                        expected_seq, std::format("{}1", id_prefix));
  commit_status_changed(repository, run_id, centurion::store::run_status::runnable, centurion::store::run_status::running,
                        expected_seq + 1, std::format("{}2", id_prefix));
  commit_terminal(repository, run_id, terminal, expected_seq + 2, std::format("{}3", id_prefix));
  return expected_seq + 3;
}

auto watch_request(std::string_view run_id, std::uint64_t after_sequence = 0) -> centurion::service::watch_run_request {
  centurion::service::watch_run_request req;
  req.set_run_id(std::string(run_id));
  req.set_after_sequence(after_sequence);
  return req;
}

} // namespace

TEST_CASE("canonical service errors map every domain code with stable retryability", "[service][error][contract]") {
  using centurion::service::error;
  using centurion::service::error_code;
  struct expected_mapping {
    error_code                 domain;
    ::centurion::v1::ErrorCode wire;
    bool                       retryable;
  };
  constexpr std::array mappings{
      expected_mapping{error_code::unauthenticated, ::centurion::v1::ERROR_CODE_UNAUTHENTICATED, false},
      expected_mapping{error_code::permission_denied, ::centurion::v1::ERROR_CODE_PERMISSION_DENIED, false},
      expected_mapping{error_code::invalid_argument, ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT, false},
      expected_mapping{error_code::not_found, ::centurion::v1::ERROR_CODE_NOT_FOUND, false},
      expected_mapping{error_code::already_exists, ::centurion::v1::ERROR_CODE_ALREADY_EXISTS, false},
      expected_mapping{error_code::conflict, ::centurion::v1::ERROR_CODE_CONFLICT, false},
      expected_mapping{error_code::aborted, ::centurion::v1::ERROR_CODE_ABORTED, true},
      expected_mapping{error_code::failed_precondition, ::centurion::v1::ERROR_CODE_FAILED_PRECONDITION, false},
      expected_mapping{error_code::resource_exhausted, ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED, false},
      expected_mapping{error_code::unavailable, ::centurion::v1::ERROR_CODE_UNAVAILABLE, true},
      expected_mapping{error_code::deadline_exceeded, ::centurion::v1::ERROR_CODE_DEADLINE_EXCEEDED, true},
      expected_mapping{error_code::cancelled, ::centurion::v1::ERROR_CODE_CANCELLED, false},
      expected_mapping{error_code::internal, ::centurion::v1::ERROR_CODE_INTERNAL, false},
  };
  for (const auto& mapping : mappings) {
    const auto detail = error(mapping.domain, "safe diagnostic").detail();
    CAPTURE(static_cast<int>(mapping.domain));
    CHECK(detail.code() == mapping.wire);
    CHECK(detail.retryable() == mapping.retryable);
    CHECK_FALSE(detail.has_retry_after());
    CHECK(detail.metadata().empty());
    CHECK(detail.details().empty());
  }
}

TEST_CASE("canonical service errors retain only bounded allowlisted safe facts", "[service][error][contract][boundary]") {
  ::centurion::v1::FieldViolationDetail violation;
  violation.set_field("request.goal");
  violation.set_description("must be non-empty");
  ::google::protobuf::Any packed;
  REQUIRE(packed.PackFrom(violation));

  const auto                        retry_at = centurion::service::timestamp(std::chrono::milliseconds(1'750'000'123'456));
  centurion::service::error_options options{
      .retryable_   = true,
      .retry_after_ = retry_at,
      .metadata_    = {{"operation", "StartRun"}, {"retry_scope", "same-request"}},
      .details_     = {packed},
  };
  const auto detail =
      centurion::service::error(centurion::service::error_code::aborted, "transaction was aborted", options).detail();
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_ABORTED);
  CHECK(detail.retryable());
  REQUIRE(detail.has_retry_after());
  CHECK(detail.retry_after().seconds() == 1'750'000'123);
  CHECK(detail.retry_after().nanos() == 456'000'000);
  CHECK(detail.metadata().at("operation") == "StartRun");
  CHECK(detail.metadata().at("retry_scope") == "same-request");
  REQUIRE(detail.details_size() == 1);
  ::centurion::v1::FieldViolationDetail unpacked;
  REQUIRE(detail.details(0).UnpackTo(&unpacked));
  CHECK(unpacked.field() == "request.goal");

  SECTION("unknown metadata fails closed") {
    options.metadata_   = {{"secret", "must-not-cross"}};
    const auto rejected = centurion::service::error(centurion::service::error_code::aborted, "unsafe", options).detail();
    CHECK(rejected.code() == ::centurion::v1::ERROR_CODE_INTERNAL);
    CHECK_FALSE(rejected.retryable());
    CHECK(rejected.metadata().empty());
    CHECK(rejected.details().empty());
    CHECK_FALSE(rejected.message().contains("must-not-cross"));
  }

  SECTION("metadata count and value boundaries are enforced") {
    options.retry_after_ = std::nullopt;
    options.metadata_    = {{"correlation_id", std::string(256U, 'a')},
                            {"limit", "frame-bytes"},
                            {"operation", "StartRun"},
                            {"request_id", "request"},
                            {"resource_type", "run"},
                            {"retry_scope", "same-request"},
                            {"stream", "run-events"},
                            {"trace_id", "trace"}};
    const auto accepted  = centurion::service::error(centurion::service::error_code::aborted, "bounded", options).detail();
    CHECK(accepted.code() == ::centurion::v1::ERROR_CODE_ABORTED);
    CHECK(accepted.metadata_size() == 8);

    options.metadata_.front().second.push_back('x');
    const auto oversized = centurion::service::error(centurion::service::error_code::aborted, "unsafe", options).detail();
    CHECK(oversized.code() == ::centurion::v1::ERROR_CODE_INTERNAL);

    options.metadata_.front().second.resize(256U);
    options.metadata_.push_back({"operation", "duplicate"});
    const auto too_many = centurion::service::error(centurion::service::error_code::aborted, "unsafe", options).detail();
    CHECK(too_many.code() == ::centurion::v1::ERROR_CODE_INTERNAL);
  }

  SECTION("unknown typed details fail closed") {
    ::google::protobuf::Any unknown;
    unknown.set_type_url("type.googleapis.com/foreign.SecretDetail");
    unknown.set_value("must-not-cross");
    options.details_    = {unknown};
    const auto rejected = centurion::service::error(centurion::service::error_code::aborted, "unsafe", options).detail();
    CHECK(rejected.code() == ::centurion::v1::ERROR_CODE_INTERNAL);
    CHECK(rejected.details().empty());
  }

  SECTION("typed detail count and unknown fields are rejected") {
    options.retry_after_ = std::nullopt;
    options.details_     = {packed, packed, packed, packed};
    const auto accepted  = centurion::service::error(centurion::service::error_code::aborted, "bounded", options).detail();
    CHECK(accepted.details_size() == 4);

    options.details_.push_back(packed);
    const auto too_many = centurion::service::error(centurion::service::error_code::aborted, "unsafe", options).detail();
    CHECK(too_many.code() == ::centurion::v1::ERROR_CODE_INTERNAL);

    std::string encoded;
    REQUIRE(violation.SerializeToString(&encoded));
    encoded.append("\x98\x06\x01", 3);
    ::centurion::v1::FieldViolationDetail future;
    REQUIRE(future.ParseFromString(encoded));
    ::google::protobuf::Any future_packed;
    REQUIRE(future_packed.PackFrom(future));
    options.details_   = {future_packed};
    const auto unknown = centurion::service::error(centurion::service::error_code::aborted, "unsafe", options).detail();
    CHECK(unknown.code() == ::centurion::v1::ERROR_CODE_INTERNAL);
  }

  SECTION("oversized diagnostics and inconsistent retry timestamps fail closed") {
    const auto oversized =
        centurion::service::error(centurion::service::error_code::invalid_argument,
                                  std::string(centurion::service::error_limits::maximum_message_bytes + 1U, 'x'))
            .detail();
    CHECK(oversized.code() == ::centurion::v1::ERROR_CODE_INTERNAL);
    options.retryable_      = false;
    const auto inconsistent = centurion::service::error(centurion::service::error_code::conflict, "unsafe", options).detail();
    CHECK(inconsistent.code() == ::centurion::v1::ERROR_CODE_INTERNAL);
    CHECK_FALSE(inconsistent.has_retry_after());
  }
}

TEST_CASE("embedded service starts, gets, and replays a run", "[service][run]") {
  service_workspace workspace("start-get-watch");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  auto started = service.start_run(start_request());
  INFO((started.has_value() ? std::string_view{} : started.error().message()));
  REQUIRE(started.has_value());
  CHECK(started->run().id() != "01980000-0000-7000-8000-000000001010");
  CHECK(started->run().workflow().id() == "01980000-0000-7000-8000-000000001001");
  CHECK(started->run().status() == ::centurion::v1::RUN_STATUS_PENDING);
  CHECK(started->run().last_event_sequence() == 1U);
  CHECK(started->run().created_at().seconds() == 1'750'000'000);
  CHECK(started->run().created_at().nanos() == 123'000'000);

  centurion::service::get_run_request get;
  get.set_run_id(started->run().id());
  auto loaded = service.get_run(get);
  REQUIRE(loaded.has_value());
  CHECK(loaded->run().input().fields().at("goal").string_value() == "test embedded adapter");

  centurion::service::watch_run_request watch;
  watch.set_run_id(started->run().id());
  watch.set_replay_only(true);
  auto replay = service.watch_run(watch);
  INFO((replay.has_value() ? std::string_view{} : replay.error().message()));
  REQUIRE(replay.has_value());
  REQUIRE(replay->size() == 1U);
  CHECK(replay->front().event().sequence() == 1U);
  CHECK(replay->front().event().payload_case() == ::centurion::v1::RunEvent::kStarted);
  CHECK(replay->front().event().started().workflow().id() == started->run().workflow().id());

  watch.set_after_sequence(1);
  auto tail = service.watch_run(watch);
  REQUIRE(tail.has_value());
  CHECK(tail->empty());
}

TEST_CASE("configured run admission persists the resolved policy and budget", "[service][run][configuration]") {
  service_workspace workspace("configured-admission");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  const std::array profile{centurion::runtime_policy::configuration_entry{"input_bytes", "2048"},
                           centurion::runtime_policy::configuration_entry{"run_deadline", "30s"},
                           centurion::runtime_policy::configuration_entry{"api_key", "not-durable"}};
  const std::array invocation{centurion::runtime_policy::configuration_entry{"input_bytes", "1024"}};
  const auto       configuration = centurion::runtime_policy::resolve_configuration(profile, invocation);
  REQUIRE(configuration.has_value());
  const auto                      policy = centurion::runtime_policy::policy_snapshot_json(*configuration);
  const auto                      budget = centurion::runtime_policy::budget_snapshot_json(*configuration);
  centurion::service::run_service service(repository, fixed_time, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {},
                                          policy, budget);

  auto started = service.start_run(start_request("01980000-0000-7000-8000-000000001045"));
  REQUIRE(started.has_value());
  const auto durable = repository.run(started->run().id());
  REQUIRE(durable.has_value());
  REQUIRE(durable->has_value());
  CHECK((**durable).policy_snapshot_json_ == policy);
  CHECK((**durable).budget_snapshot_json_ == budget);
  CHECK((**durable).policy_snapshot_json_.find("not-durable") == std::string::npos);
  CHECK((**durable).policy_snapshot_json_.find("\"input_bytes\":\"invocation\"") != std::string::npos);
  CHECK((**durable).budget_snapshot_json_.find("\"input_bytes\":1024") != std::string::npos);
}

TEST_CASE("run admission rejects forged or incomplete frozen snapshots before persistence",
          "[service][run][configuration][negative]") {
  service_workspace workspace("configured-admission-rejection");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);

  const std::array profile{centurion::runtime_policy::configuration_entry{"input_bytes", "2048"}};
  const auto       configuration = centurion::runtime_policy::resolve_configuration(profile, {});
  REQUIRE(configuration.has_value());
  const auto policy = centurion::runtime_policy::policy_snapshot_json(*configuration);
  const auto budget = centurion::runtime_policy::budget_snapshot_json(*configuration);

  const auto count_runs = [&workspace] {
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open_v2((workspace.path() / "centurion.db").c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt* statement = nullptr;
    REQUIRE(sqlite3_prepare_v2(raw, "SELECT count(*) FROM workflow_runs;", -1, &statement, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
    const auto count = sqlite3_column_int64(statement, 0);
    REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
    REQUIRE(sqlite3_close(raw) == SQLITE_OK);
    return count;
  };
  const auto expect_rejected = [&](std::string policy_snapshot, std::string budget_snapshot, std::string request_id) {
    const auto                      before = count_runs();
    centurion::service::run_service service(repository, fixed_time, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {},
                                            std::move(policy_snapshot), std::move(budget_snapshot));
    const auto                      result = service.start_run(start_request(std::move(request_id)));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code() == centurion::service::error_code::invalid_argument);
    CHECK(count_runs() == before);
  };

  auto forged_fingerprint = policy;
  forged_fingerprint.replace(forged_fingerprint.find("\"fingerprint\":\"") + 15U, 64U, std::string(64U, 'a'));
  expect_rejected(std::move(forged_fingerprint), budget, "01980000-0000-7000-8000-000000001046");

  auto mismatched_budget = budget;
  mismatched_budget.replace(mismatched_budget.find("\"input_bytes\":") + 14U, 4U, "1024");
  expect_rejected(policy, std::move(mismatched_budget), "01980000-0000-7000-8000-000000001047");

  auto extra_provenance = policy;
  extra_provenance.replace(extra_provenance.find("\"provenance\":{") + 14U, 0U, "\"forged\":\"profile\",");
  expect_rejected(std::move(extra_provenance), budget, "01980000-0000-7000-8000-000000001048");
  expect_rejected("{}", budget, "01980000-0000-7000-8000-000000001049");
}

TEST_CASE("start run retries are idempotent and semantic conflicts fail", "[service][run][idempotency]") {
  service_workspace workspace("idempotency");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  auto request = start_request();
  auto first   = service.start_run(request);
  REQUIRE(first.has_value());

  auto                                  resumed_connection = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository resumed_repository(resumed_connection);
  centurion::service::run_service       resumed_service(resumed_repository, fixed_time);
  auto                                  repeated = resumed_service.start_run(request);
  REQUIRE(repeated.has_value());
  CHECK(repeated->run().id() == first->run().id());

  auto events = repository.events(first->run().id());
  REQUIRE(events.has_value());
  CHECK(events->size() == 1U);

  (*request.mutable_input()->mutable_fields())["goal"].set_string_value("different semantics");
  auto conflict = resumed_service.start_run(request);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::service::error_code::conflict);
  CHECK(conflict.error().detail().code() == ::centurion::v1::ERROR_CODE_CONFLICT);
}

TEST_CASE("start run replay preserves its creation response after the run advances and the repository reopens",
          "[service][run][idempotency][replay]") {
  service_workspace workspace("immutable-start-response");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              connection    = open_database(database_path);
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  const auto request = start_request("01980000-0000-7000-8000-000000001017");
  auto       first   = service.start_run(request);
  REQUIRE(first.has_value());
  const auto original_bytes = first->SerializeAsString();

  commit_status_changed(repository, first->run().id(), centurion::store::run_status::pending,
                        centurion::store::run_status::runnable, 1, "01980000-0000-7000-8000-000000001018");
  auto current = service.get_run([&] {
    centurion::service::get_run_request get;
    get.set_run_id(first->run().id());
    return get;
  }());
  REQUIRE(current.has_value());
  CHECK(current->run().status() == ::centurion::v1::RUN_STATUS_RUNNABLE);
  CHECK(current->SerializeAsString() != original_bytes);

  auto                                  reopened_connection = open_database(database_path, false);
  centurion::store::workflow_repository reopened_repository(reopened_connection);
  centurion::service::run_service       reopened_service(reopened_repository, fixed_time);
  auto                                  replay = reopened_service.start_run(request);
  REQUIRE(replay.has_value());
  CHECK(replay->SerializeAsString() == original_bytes);
  CHECK(replay->run().status() == ::centurion::v1::RUN_STATUS_PENDING);
  CHECK(replay->run().last_event_sequence() == 1U);
}

TEST_CASE("start run hashing canonicalizes top-level and nested Struct maps", "[service][run][idempotency][canonical]") {
  service_workspace workspace("canonical-struct-hash");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              connection    = open_database(database_path);
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  const auto make_request = [](bool reverse_order) {
    auto request = start_request("01980000-0000-7000-8000-000000001019");
    request.clear_input();
    auto&      fields     = *request.mutable_input()->mutable_fields();
    const auto add_nested = [&fields](std::string_view name, bool nested_reverse) {
      auto& nested = *fields[std::string(name)].mutable_struct_value()->mutable_fields();
      if (nested_reverse) {
        auto* list = nested["items"].mutable_list_value();
        list->add_values()->set_string_value("first");
        list->add_values()->set_number_value(2.5);
        nested["signed_zero"].set_number_value(0.0);
        nested["enabled"].set_bool_value(true);
      } else {
        nested["enabled"].set_bool_value(true);
        nested["signed_zero"].set_number_value(-0.0);
        auto* list = nested["items"].mutable_list_value();
        list->add_values()->set_string_value("first");
        list->add_values()->set_number_value(2.5);
      }
    };
    if (reverse_order) {
      fields["count"].set_number_value(7.0);
      add_nested("options", true);
      fields["name"].set_string_value("canonical");
    } else {
      fields["name"].set_string_value("canonical");
      add_nested("options", false);
      fields["count"].set_number_value(7.0);
    }
    return request;
  };

  auto first = service.start_run(make_request(false));
  REQUIRE(first.has_value());

  auto                                  reopened_connection = open_database(database_path, false);
  centurion::store::workflow_repository reopened_repository(reopened_connection);
  centurion::service::run_service       reopened_service(reopened_repository, fixed_time);
  auto                                  reordered = reopened_service.start_run(make_request(true));
  REQUIRE(reordered.has_value());
  CHECK(reordered->run().id() == first->run().id());
  CHECK(reordered->run().status() == first->run().status());
  CHECK(reordered->run().input().fields().at("name").string_value() == "canonical");
  CHECK(reordered->run().input().fields().at("options").struct_value().fields().at("enabled").bool_value());

  auto  reordered_array = make_request(true);
  auto* values          = (*reordered_array.mutable_input()->mutable_fields())["options"]
                              .mutable_struct_value()
                              ->mutable_fields()
                              ->at("items")
                              .mutable_list_value()
                              ->mutable_values();
  values->SwapElements(0, 1);
  auto conflict = reopened_service.start_run(reordered_array);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::service::error_code::conflict);
}

TEST_CASE("start run canonical hashing separates scalar types and component boundaries",
          "[service][run][idempotency][canonical][collision]") {
  service_workspace workspace("canonical-collision-boundaries");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  const auto expect_conflict = [&service](centurion::service::start_run_request first,
                                          centurion::service::start_run_request different) {
    auto started = service.start_run(first, "centurion:test:canonical-collisions");
    REQUIRE(started.has_value());

    auto conflict = service.start_run(different, "centurion:test:canonical-collisions");
    REQUIRE_FALSE(conflict.has_value());
    CHECK(conflict.error().code() == centurion::service::error_code::conflict);
  };

  auto string_scalar = start_request("01980000-0000-7000-8000-000000001024");
  string_scalar.clear_input();
  (*string_scalar.mutable_input()->mutable_fields())["value"].set_string_value("t");
  auto boolean_scalar = string_scalar;
  (*boolean_scalar.mutable_input()->mutable_fields())["value"].set_bool_value(true);
  expect_conflict(std::move(string_scalar), std::move(boolean_scalar));

  auto object_scalar = start_request("01980000-0000-7000-8000-000000001027");
  object_scalar.clear_input();
  (*object_scalar.mutable_input()->mutable_fields())["value"].mutable_struct_value();
  auto array_scalar = object_scalar;
  (*array_scalar.mutable_input()->mutable_fields())["value"].mutable_list_value();
  expect_conflict(std::move(object_scalar), std::move(array_scalar));

  auto object_prefix = start_request("01980000-0000-7000-8000-000000001025");
  object_prefix.clear_input();
  (*object_prefix.mutable_input()->mutable_fields())["a"].set_string_value("bsc");
  auto object_boundary = object_prefix;
  object_boundary.clear_input();
  (*object_boundary.mutable_input()->mutable_fields())["asb"].set_string_value("c");
  expect_conflict(std::move(object_prefix), std::move(object_boundary));

  auto array_prefix = start_request("01980000-0000-7000-8000-000000001026");
  array_prefix.clear_input();
  auto* prefix_values = (*array_prefix.mutable_input()->mutable_fields())["values"].mutable_list_value();
  prefix_values->add_values()->set_string_value("a");
  prefix_values->add_values()->set_string_value("bsc");
  auto  array_boundary  = array_prefix;
  auto* boundary_values = (*array_boundary.mutable_input()->mutable_fields())["values"].mutable_list_value()->mutable_values();
  boundary_values->at(0).set_string_value("asb");
  boundary_values->at(1).set_string_value("c");
  expect_conflict(std::move(array_prefix), std::move(array_boundary));
}

TEST_CASE("non-finite StartRun input commits and durably replays canonical failures",
          "[service][run][ledger][failure][nonfinite]") {
  service_workspace workspace("nonfinite-input");
  const auto        database_path = workspace.path() / "centurion.db";
  const auto        cases         = std::array{
      std::pair{"01980000-0000-7000-8000-000000001021", std::numeric_limits<double>::quiet_NaN()},
      std::pair{"01980000-0000-7000-8000-000000001022", std::numeric_limits<double>::infinity()},
      std::pair{"01980000-0000-7000-8000-000000001023", -std::numeric_limits<double>::infinity()},
  };
  std::array<std::string, 3> first_details;

  {
    auto connection = open_database(database_path);
    prepare_database(connection);
    centurion::store::workflow_repository repository(connection);
    insert_definition(repository);
    centurion::service::run_service service(repository, fixed_time);

    for (std::size_t index = 0; index < cases.size(); ++index) {
      auto  request = start_request(cases[index].first);
      auto* nested  = (*request.mutable_input()->mutable_fields())["nested"].mutable_struct_value();
      (*nested->mutable_fields())["numbers"].mutable_list_value()->add_values()->set_number_value(cases[index].second);
      auto first = service.start_run(request, "centurion:test:nonfinite");
      REQUIRE_FALSE(first.has_value());
      CHECK(first.error().code() == centurion::service::error_code::invalid_argument);
      CHECK(first.error().message() == "input numbers must be finite");
      first_details[index] = first.error().detail().SerializeAsString();
    }
  }

  {
    auto                                  reopened = open_database(database_path, false);
    centurion::store::workflow_repository repository(reopened);
    centurion::service::run_service       service(repository, fixed_time);
    for (std::size_t index = 0; index < cases.size(); ++index) {
      auto  request = start_request(cases[index].first);
      auto* nested  = (*request.mutable_input()->mutable_fields())["nested"].mutable_struct_value();
      (*nested->mutable_fields())["numbers"].mutable_list_value()->add_values()->set_number_value(cases[index].second);
      auto replay = service.start_run(request, "centurion:test:nonfinite");
      REQUIRE_FALSE(replay.has_value());
      CHECK(replay.error().detail().SerializeAsString() == first_details[index]);
    }

    const auto changed_nonfinite = [](double number) {
      auto  request = start_request("01980000-0000-7000-8000-000000001022");
      auto* nested  = (*request.mutable_input()->mutable_fields())["nested"].mutable_struct_value();
      (*nested->mutable_fields())["numbers"].mutable_list_value()->add_values()->set_number_value(number);
      return request;
    };
    auto infinity_conflict =
        service.start_run(changed_nonfinite(-std::numeric_limits<double>::infinity()), "centurion:test:nonfinite");
    REQUIRE_FALSE(infinity_conflict.has_value());
    CHECK(infinity_conflict.error().code() == centurion::service::error_code::conflict);

    auto nan_conflict =
        service.start_run(changed_nonfinite(std::numeric_limits<double>::quiet_NaN()), "centurion:test:nonfinite");
    REQUIRE_FALSE(nan_conflict.has_value());
    CHECK(nan_conflict.error().code() == centurion::service::error_code::conflict);
  }

  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw, R"sql(
SELECT count(*), count(DISTINCT request_id), min(status), min(error_code), min(error_message),
       (SELECT count(*) FROM workflow_runs),
       (SELECT count(*) FROM workflow_events)
FROM rpc_requests
WHERE principal = 'centurion:test:nonfinite'
)sql",
                             -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(sqlite3_column_int(query, 0) == 3);
  CHECK(sqlite3_column_int(query, 1) == 3);
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 2))) == "failed");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 3))) == "invalid_argument");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 4))) == "input numbers must be finite");
  CHECK(sqlite3_column_int(query, 5) == 0);
  CHECK(sqlite3_column_int(query, 6) == 0);
  sqlite3_finalize(query);
  sqlite3_close(raw);
}

TEST_CASE("start run rejects invalid UTF-8, an embedded NUL byte, and an oversized input before effects",
          "[service][run][literal-data][SCN-2685]") {
  service_workspace workspace("literal-data-boundaries");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  const auto count_runs = [&] {
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open_v2((workspace.path() / "centurion.db").c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt* statement = nullptr;
    REQUIRE(sqlite3_prepare_v2(raw, "SELECT count(*) FROM workflow_runs;", -1, &statement, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
    const auto count = sqlite3_column_int64(statement, 0);
    REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
    REQUIRE(sqlite3_close(raw) == SQLITE_OK);
    return count;
  };

  SECTION("invalid UTF-8 is refused, and the offending bytes are not echoed into the refusal") {
    auto request = start_request("01980000-0000-7000-8000-000000001030");
    (*request.mutable_input()->mutable_fields())["secret"].set_string_value(std::string("\xC3\x28", 2));
    const auto before  = count_runs();
    auto       started = service.start_run(request);
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().code() == centurion::service::error_code::invalid_argument);
    CHECK(started.error().message() == "input must be valid UTF-8 with no embedded NUL bytes");
    // The assertion that fails if this mechanism is reverted: a message that
    // echoed the field or its content would contain "secret" or the raw bytes.
    CHECK(started.error().message().find("secret") == std::string_view::npos);
    CHECK(count_runs() == before);
  }

  SECTION("an embedded NUL byte is refused, even though it is technically valid UTF-8") {
    auto request = start_request("01980000-0000-7000-8000-000000001031");
    (*request.mutable_input()->mutable_fields())["credential"].set_string_value(std::string("token=\0-leaked", 14));
    const auto before  = count_runs();
    auto       started = service.start_run(request);
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().code() == centurion::service::error_code::invalid_argument);
    CHECK(started.error().message() == "input must be valid UTF-8 with no embedded NUL bytes");
    CHECK(started.error().message().find("credential") == std::string_view::npos);
    CHECK(started.error().message().find("leaked") == std::string_view::npos);
    CHECK(count_runs() == before);
  }

  SECTION("a NUL nested inside a list value is found by the same recursive check that finds a reserved key") {
    auto  request = start_request("01980000-0000-7000-8000-000000001032");
    auto* values  = (*request.mutable_input()->mutable_fields())["items"].mutable_list_value();
    values->add_values()->set_string_value("clean");
    values->add_values()->set_string_value(std::string("dirty\0tail", 10));
    const auto before  = count_runs();
    auto       started = service.start_run(request);
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().message() == "input must be valid UTF-8 with no embedded NUL bytes");
    CHECK(count_runs() == before);
  }

  SECTION("an input serialized beyond the admitted byte ceiling is refused as resource_exhausted before effects") {
    const std::array profile{centurion::runtime_policy::configuration_entry{"input_bytes", "64"}};
    const auto       configuration = centurion::runtime_policy::resolve_configuration(profile, {});
    REQUIRE(configuration.has_value());
    const auto                      policy = centurion::runtime_policy::policy_snapshot_json(*configuration);
    const auto                      budget = centurion::runtime_policy::budget_snapshot_json(*configuration);
    centurion::service::run_service bounded(repository, fixed_time, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {},
                                            policy, budget);

    auto oversized = start_request("01980000-0000-7000-8000-000000001033");
    (*oversized.mutable_input()->mutable_fields())["padding"].set_string_value(std::string(200, 'x'));
    const auto before  = count_runs();
    auto       refused = bounded.start_run(oversized);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == centurion::service::error_code::resource_exhausted);
    CHECK(refused.error().message() == "input exceeds the admitted input byte ceiling");
    CHECK(count_runs() == before);

    // Negative control: the same 64-byte ceiling admits input that fits under
    // it, so the refusal above is the ceiling and not an unconditional reject.
    auto fits = start_request("01980000-0000-7000-8000-000000001034");
    fits.mutable_input()->clear_fields();
    (*fits.mutable_input()->mutable_fields())["g"].set_string_value("ok");
    auto admitted = bounded.start_run(fits);
    INFO((admitted.has_value() ? std::string_view{} : admitted.error().message()));
    REQUIRE(admitted.has_value());
    CHECK(count_runs() == before + 1);
  }
}

TEST_CASE("a committed start replays across a shrunken input ceiling because the refusal is computed inside the same "
          "replay-first transaction",
          "[service][run][literal-data][positional][SCN-2685]") {
  // This is the F1 lesson (task 6472) applied to `start_run`'s own admission
  // path: `create_run` reads its existing ledger row before it ever consults
  // `deterministic_failure`, so a completed identity is safe to replay
  // regardless of what a newly configured host would decide about a *fresh*
  // start under the same identity. If a future change moved this decision
  // ahead of that replay, this test would start failing the moment the
  // ceiling shrinks.
  service_workspace workspace("literal-data-positional-safety");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);

  auto request = start_request("01980000-0000-7000-8000-000000001035");
  (*request.mutable_input()->mutable_fields())["payload"].set_string_value(std::string(48, 'y'));

  std::string run_id;
  {
    centurion::service::run_service generous(repository, fixed_time);
    auto                            started = generous.start_run(request);
    INFO((started.has_value() ? std::string_view{} : started.error().message()));
    REQUIRE(started.has_value());
    run_id = started->run().id();
  }

  // A host reconfigured with a ceiling too small for this same input would
  // refuse a *fresh* start with this identity and content.
  const std::array profile{centurion::runtime_policy::configuration_entry{"input_bytes", "16"}};
  const auto       configuration = centurion::runtime_policy::resolve_configuration(profile, {});
  REQUIRE(configuration.has_value());
  const auto policy = centurion::runtime_policy::policy_snapshot_json(*configuration);
  const auto budget = centurion::runtime_policy::budget_snapshot_json(*configuration);
  {
    centurion::service::run_service shrunken(repository, fixed_time, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr,
                                             {}, policy, budget);
    auto                            fresh_with_new_identity = start_request("01980000-0000-7000-8000-000000001036");
    (*fresh_with_new_identity.mutable_input()->mutable_fields())["payload"].set_string_value(std::string(48, 'y'));
    auto refused = shrunken.start_run(fresh_with_new_identity);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == centurion::service::error_code::resource_exhausted);

    // The already-committed identity above is unaffected: its replay reads the
    // durable ledger before this instance's tiny ceiling is ever consulted.
    auto replayed = shrunken.start_run(request);
    INFO((replayed.has_value() ? std::string_view{} : replayed.error().message()));
    REQUIRE(replayed.has_value());
    CHECK(replayed->run().id() == run_id);
  }
}

TEST_CASE("start run records one normalized durable authenticated ledger outcome", "[service][run][ledger]") {
  service_workspace workspace("durable-ledger");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              connection    = open_database(database_path);
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  auto started = service.start_run(start_request());
  REQUIRE(started.has_value());
  auto replayed = service.start_run(start_request());
  REQUIRE(replayed.has_value());

  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw, R"sql(
SELECT principal, api_version, service, method, length(request_sha256), status,
       response_type, response_ref, count(*) OVER ()
FROM rpc_requests
)sql",
                             -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 0))) ==
        centurion::service::run_service::embedded_principal);
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 1))) == "centurion.v1");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 2))) == "centurion.v1.RunService");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 3))) == "StartRun");
  CHECK(sqlite3_column_int(query, 4) == 64);
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 5))) == "completed");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 6))) == "centurion.v1.StartRunResponse");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 7))) == started->run().id());
  CHECK(sqlite3_column_int(query, 8) == 1);
  sqlite3_finalize(query);
  sqlite3_close(raw);
}

TEST_CASE("principal-scoped request ids create independent durable runs", "[service][run][ledger][principal]") {
  service_workspace workspace("principal-isolation");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              connection    = open_database(database_path);
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  const auto request = start_request("01980000-0000-7000-8000-000000001014");
  auto       first   = service.start_run(request, "centurion:test:alice");
  auto       second  = service.start_run(request, "centurion:test:bob");
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  CHECK(first->run().id() != second->run().id());
  CHECK(first->run().id() != request.request_id());
  CHECK(second->run().id() != request.request_id());

  auto first_events  = repository.events(first->run().id());
  auto second_events = repository.events(second->run().id());
  REQUIRE(first_events.has_value());
  REQUIRE(second_events.has_value());
  CHECK(first_events->size() == 1U);
  CHECK(second_events->size() == 1U);
  CHECK(first_events->front().id_ != second_events->front().id_);
  CHECK(first_events->front().correlation_id_ == first->run().id());
  CHECK(second_events->front().correlation_id_ == second->run().id());

  auto first_replay  = service.start_run(request, "centurion:test:alice");
  auto second_replay = service.start_run(request, "centurion:test:bob");
  REQUIRE(first_replay.has_value());
  REQUIRE(second_replay.has_value());
  CHECK(first_replay->run().id() == first->run().id());
  CHECK(second_replay->run().id() == second->run().id());

  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw, "SELECT count(*), count(DISTINCT response_ref) FROM rpc_requests WHERE request_id = ?1", -1,
                             &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(query, 1, request.request_id().c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(sqlite3_column_int(query, 0) == 2);
  CHECK(sqlite3_column_int(query, 1) == 2);
  sqlite3_finalize(query);
  sqlite3_close(raw);
}

TEST_CASE("request conflicts remain isolated to the authenticated principal", "[service][run][ledger][principal][conflict]") {
  service_workspace workspace("principal-conflict-isolation");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              connection    = open_database(database_path);
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  const auto request_id    = "01980000-0000-7000-8000-000000001016";
  auto       alice_request = start_request(request_id);
  auto       bob_request   = start_request(request_id);
  (*bob_request.mutable_input()->mutable_fields())["goal"].set_string_value("bob semantics");

  auto alice = service.start_run(alice_request, "centurion:test:alice");
  auto bob   = service.start_run(bob_request, "centurion:test:bob");
  REQUIRE(alice.has_value());
  REQUIRE(bob.has_value());
  CHECK(alice->run().id() != bob->run().id());

  (*alice_request.mutable_input()->mutable_fields())["goal"].set_string_value("conflicting alice semantics");
  auto alice_conflict = service.start_run(alice_request, "centurion:test:alice");
  REQUIRE_FALSE(alice_conflict.has_value());
  CHECK(alice_conflict.error().code() == centurion::service::error_code::conflict);

  auto bob_replay = service.start_run(bob_request, "centurion:test:bob");
  REQUIRE(bob_replay.has_value());
  CHECK(bob_replay->run().id() == bob->run().id());

  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw,
                             "SELECT count(*), count(DISTINCT principal), count(DISTINCT response_ref) "
                             "FROM rpc_requests WHERE request_id = ?1",
                             -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(query, 1, request_id, -1, SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(sqlite3_column_int(query, 0) == 2);
  CHECK(sqlite3_column_int(query, 1) == 2);
  CHECK(sqlite3_column_int(query, 2) == 2);
  sqlite3_finalize(query);
  sqlite3_close(raw);
}

TEST_CASE("invalid request UUID failures commit once and replay durably", "[service][run][ledger][failure][uuid]") {
  service_workspace workspace("invalid-request-uuid");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              connection    = open_database(database_path);
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  auto request = start_request("01980000-0000-7000-C000-000000001015");
  auto first   = service.start_run(request, "centurion:test:invalid-uuid");
  REQUIRE_FALSE(first.has_value());
  CHECK(first.error().code() == centurion::service::error_code::invalid_argument);
  CHECK(first.error().message() == "request_id must be a canonical UUIDv7");

  auto                                  replay_connection = open_database(database_path, false);
  centurion::store::workflow_repository replay_repository(replay_connection);
  centurion::service::run_service       replay_service(replay_repository, fixed_time);
  auto                                  replay = replay_service.start_run(request, "centurion:test:invalid-uuid");
  REQUIRE_FALSE(replay.has_value());
  CHECK(replay.error().code() == first.error().code());
  CHECK(replay.error().message() == first.error().message());
  auto runs = repository.non_terminal_runs();
  REQUIRE(runs.has_value());
  CHECK(runs->empty());

  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw, "SELECT status, error_code, error_message, count(*) OVER () FROM rpc_requests", -1, &query,
                             nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 0))) == "failed");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 1))) == "invalid_argument");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 2))) ==
        "request_id must be a canonical UUIDv7");
  CHECK(sqlite3_column_int(query, 3) == 1);
  sqlite3_finalize(query);
  sqlite3_close(raw);
}

TEST_CASE("malformed request UUID failure replays exactly after repository reopen", "[service][run][ledger][failure][uuid]") {
  service_workspace workspace("malformed-request-uuid");
  const auto        database_path = workspace.path() / "centurion.db";
  const auto        request       = start_request("not-a-uuid");

  {
    auto connection = open_database(database_path);
    prepare_database(connection);
    centurion::store::workflow_repository repository(connection);
    insert_definition(repository);
    centurion::service::run_service service(repository, fixed_time);

    auto first = service.start_run(request, "centurion:test:malformed-uuid");
    REQUIRE_FALSE(first.has_value());
    CHECK(first.error().code() == centurion::service::error_code::invalid_argument);
    CHECK(first.error().message() == "request_id must be a canonical UUIDv7");
  }

  {
    auto                                  reopened = open_database(database_path, false);
    centurion::store::workflow_repository repository(reopened);
    centurion::service::run_service       service(repository, fixed_time);

    auto replay = service.start_run(request, "centurion:test:malformed-uuid");
    REQUIRE_FALSE(replay.has_value());
    CHECK(replay.error().code() == centurion::service::error_code::invalid_argument);
    CHECK(replay.error().message() == "request_id must be a canonical UUIDv7");
  }

  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw,
                             "SELECT count(*), min(status), min(error_code), "
                             "(SELECT count(*) FROM workflow_runs) FROM rpc_requests WHERE request_id = ?1",
                             -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(query, 1, request.request_id().c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(sqlite3_column_int(query, 0) == 1);
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 1))) == "failed");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 2))) == "invalid_argument");
  CHECK(sqlite3_column_int(query, 3) == 0);
  sqlite3_finalize(query);
  sqlite3_close(raw);
}

TEST_CASE("empty request id commits one canonical failure and replays exactly after repository reopen",
          "[service][run][ledger][failure][empty]") {
  service_workspace                        workspace("empty-request-id");
  const auto                               database_path = workspace.path() / "centurion.db";
  const auto                               request       = start_request("");
  std::optional<centurion::service::error> first_failure;
  std::optional<std::string>               first_detail;

  {
    auto connection = open_database(database_path);
    prepare_database(connection);
    centurion::store::workflow_repository repository(connection);
    insert_definition(repository);
    centurion::service::run_service service(repository, fixed_time);

    auto first = service.start_run(request, "centurion:test:empty-request-id");
    REQUIRE_FALSE(first.has_value());
    CHECK(first.error().code() == centurion::service::error_code::invalid_argument);
    CHECK(first.error().message() == "request_id is required");
    first_failure.emplace(first.error());
    first_detail.emplace(first.error().detail().SerializeAsString());
  }

  {
    auto                                  reopened = open_database(database_path, false);
    centurion::store::workflow_repository repository(reopened);
    centurion::service::run_service       service(repository, fixed_time);

    auto replay = service.start_run(request, "centurion:test:empty-request-id");
    REQUIRE_FALSE(replay.has_value());
    REQUIRE(first_failure.has_value());
    REQUIRE(first_detail.has_value());
    CHECK(replay.error().code() == first_failure->code());
    CHECK(replay.error().message() == first_failure->message());
    CHECK(replay.error().detail().SerializeAsString() == *first_detail);
  }

  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw, R"sql(
SELECT count(*), min(status), min(error_code), min(error_message),
       (SELECT count(*) FROM workflow_runs),
       (SELECT count(*) FROM workflow_events)
FROM rpc_requests
WHERE principal = ?1 AND request_id = ''
)sql",
                             -1, &query, nullptr) == SQLITE_OK);
  constexpr std::string_view principal = "centurion:test:empty-request-id";
  REQUIRE(sqlite3_bind_text(query, 1, principal.data(), static_cast<int>(principal.size()), SQLITE_STATIC) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(sqlite3_column_int(query, 0) == 1);
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 1))) == "failed");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 2))) == "invalid_argument");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 3))) == "request_id is required");
  CHECK(sqlite3_column_int(query, 4) == 0);
  CHECK(sqlite3_column_int(query, 5) == 0);
  sqlite3_finalize(query);
  sqlite3_close(raw);
}

TEST_CASE("start run holds its sole writer transaction before definition lookup", "[service][run][ledger][transaction]") {
  service_workspace workspace("single-ledger-transaction");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              connection    = open_database(database_path);
  prepare_database(connection);
  centurion::store::workflow_repository setup_repository(connection);
  insert_definition(setup_repository);

  std::optional<int>                    writer_attempt;
  centurion::store::workflow_repository repository(connection, {}, [&] {
    if (writer_attempt) {
      return;
    }
    sqlite3* contender = nullptr;
    REQUIRE(sqlite3_open_v2(database_path.c_str(), &contender, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_busy_timeout(contender, 0) == SQLITE_OK);
    char* error_message = nullptr;
    writer_attempt      = sqlite3_exec(contender, "BEGIN IMMEDIATE", nullptr, nullptr, &error_message);
    sqlite3_free(error_message);
    if (*writer_attempt == SQLITE_OK) {
      REQUIRE(sqlite3_exec(contender, "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK);
    }
    sqlite3_close(contender);
  });
  centurion::service::run_service       service(repository, fixed_time);

  auto started = service.start_run(start_request());
  REQUIRE(started.has_value());
  REQUIRE(writer_attempt.has_value());
  CHECK(*writer_attempt == SQLITE_BUSY);
}

TEST_CASE("start run durably replays canonical validation and definition failures", "[service][run][ledger][failure]") {
  service_workspace workspace("failure-replay");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              connection    = open_database(database_path);
  prepare_database(connection);
  std::size_t                           definition_lookups = 0;
  centurion::store::workflow_repository repository(connection, {}, [&definition_lookups] { ++definition_lookups; });
  centurion::service::run_service       service(repository, fixed_time);

  auto request = start_request("01980000-0000-7000-8000-000000001012");
  auto first   = service.start_run(request);
  REQUIRE_FALSE(first.has_value());
  CHECK(first.error().code() == centurion::service::error_code::not_found);
  CHECK(definition_lookups == 1U);
  insert_definition(repository);
  auto replay = service.start_run(request);
  REQUIRE_FALSE(replay.has_value());
  CHECK(replay.error().code() == first.error().code());
  CHECK(replay.error().message() == first.error().message());
  CHECK(definition_lookups == 1U);

  request.set_workflow_definition_id("01980000-0000-7000-8000-000000001099");
  auto conflict = service.start_run(request);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::service::error_code::conflict);

  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw, "SELECT status, error_code, error_message FROM rpc_requests", -1, &query, nullptr) ==
          SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 0))) == "failed");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 1))) == "not_found");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 2))) == "workflow definition does not exist");
  sqlite3_finalize(query);
  sqlite3_close(raw);
}

TEST_CASE("start run durably replays missing-definition-id validation", "[service][run][ledger][failure]") {
  service_workspace workspace("validation-replay");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  centurion::service::run_service       service(repository, fixed_time);

  auto request = start_request("01980000-0000-7000-8000-000000001013");
  request.clear_workflow_definition_id();
  auto first = service.start_run(request);
  REQUIRE_FALSE(first.has_value());
  CHECK(first.error().code() == centurion::service::error_code::invalid_argument);
  CHECK(first.error().message() == "workflow_definition_id is required");

  auto replay = service.start_run(request);
  REQUIRE_FALSE(replay.has_value());
  CHECK(replay.error().code() == first.error().code());
  CHECK(replay.error().message() == first.error().message());
}

TEST_CASE("concurrent identical start requests create one durable run", "[service][run][concurrency]") {
  service_workspace workspace("concurrent-start");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              owner         = open_database(database_path);
  prepare_database(owner);
  centurion::store::workflow_repository owner_repository(owner);
  insert_definition(owner_repository);

  auto                                  first_connection  = open_database(database_path, false);
  auto                                  second_connection = open_database(database_path, false);
  centurion::store::workflow_repository first_repository(first_connection);
  centurion::store::workflow_repository second_repository(second_connection);
  centurion::service::run_service       first_service(first_repository, fixed_time);
  centurion::service::run_service       second_service(second_repository, fixed_time);
  const auto                            request = start_request();
  std::barrier                          gate(3);
  std::optional<std::expected<centurion::service::start_run_response, centurion::service::error>> first_result;
  std::optional<std::expected<centurion::service::start_run_response, centurion::service::error>> second_result;

  std::jthread first([&] {
    gate.arrive_and_wait();
    first_result = first_service.start_run(request);
  });
  std::jthread second([&] {
    gate.arrive_and_wait();
    second_result = second_service.start_run(request);
  });
  gate.arrive_and_wait();
  first.join();
  second.join();

  REQUIRE(first_result.has_value());
  REQUIRE(second_result.has_value());
  REQUIRE(first_result->has_value());
  REQUIRE(second_result->has_value());
  CHECK(first_result->value().run().id() == second_result->value().run().id());

  auto events = owner_repository.events(first_result->value().run().id());
  REQUIRE(events.has_value());
  CHECK(events->size() == 1U);
}

TEST_CASE("run event replay maps durable activity payloads", "[service][run][activity]") {
  service_workspace workspace("activity-replay");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  centurion::store::activity_repository activities(connection);
  insert_definition(repository);
  centurion::service::run_service service(repository, fixed_time);

  auto started = service.start_run(start_request());
  REQUIRE(started.has_value());
  const auto run_id         = started->run().id();
  const auto correlation_id = run_id;
  auto       runnable       = repository.transition_run(centurion::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::store::run_status::pending,
      .expected_sequence_  = 1,
      .target_status_      = centurion::store::run_status::runnable,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "01980000-0000-7000-8000-000000001020",
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = correlation_id,
      .payload_json_       = "{}",
      .created_at_         = fixed_time() + std::chrono::milliseconds(1),
  });
  REQUIRE(runnable.has_value());
  auto running = repository.transition_run(centurion::store::run_transition{
      .run_id_             = run_id,
      .expected_status_    = centurion::store::run_status::runnable,
      .expected_sequence_  = 2,
      .target_status_      = centurion::store::run_status::running,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = "01980000-0000-7000-8000-000000001021",
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = correlation_id,
      .payload_json_       = "{}",
      .created_at_         = fixed_time() + std::chrono::milliseconds(2),
  });
  REQUIRE(running.has_value());

  auto scheduled = activities.schedule(centurion::store::schedule_activity_request{
      .id_                         = "01980000-0000-7000-8000-000000001030",
      .run_id_                     = run_id,
      .command_key_                = "service-fake",
      .activity_type_              = "fake.activity",
      .effect_                     = centurion::store::activity_effect::pure,
      .idempotency_key_            = std::nullopt,
      .reconciliation_policy_json_ = "{}",
      .late_result_policy_json_    = "{}",
      .input_json_                 = R"json({"action":"succeed"})json",
      .input_sha256_               = std::string(64, '5'),
      .retry_policy_json_          = "{}",
      .timeout_at_                 = fixed_time() + std::chrono::seconds(10),
      .expected_run_status_        = centurion::store::run_status::running,
      .expected_run_sequence_      = 3,
      .event_id_                   = "01980000-0000-7000-8000-000000001031",
      .correlation_id_             = correlation_id,
      .event_payload_json_ =
          R"json({"schema_version":1,"activity_id":"01980000-0000-7000-8000-000000001030","activity_type":"fake.activity","effect":"ACTIVITY_EFFECT_PURE","command_key":"service-fake","input":{"action":"succeed"}})json",
      .created_at_ = fixed_time() + std::chrono::milliseconds(3),
  });
  REQUIRE(scheduled.has_value());
  auto claim = activities.claim_next(centurion::store::claim_activity_request{
      .worker_id_        = "service-worker",
      .attempt_id_       = "01980000-0000-7000-8000-000000001032",
      .now_              = fixed_time() + std::chrono::milliseconds(4),
      .lease_expires_at_ = fixed_time() + std::chrono::seconds(5),
  });
  REQUIRE(claim.has_value());
  REQUIRE(claim->has_value());
  auto completed = activities.complete(centurion::store::complete_activity_request{
      .activity_id_      = (**claim).activity_.id_,
      .attempt_id_       = (**claim).attempt_.id_,
      .worker_id_        = (**claim).attempt_.worker_id_,
      .lease_generation_ = (**claim).activity_.lease_generation_,
      .result_json_      = R"json({"value":"done"})json",
      .event_id_         = "01980000-0000-7000-8000-000000001033",
      .correlation_id_   = correlation_id,
      .event_payload_json_ =
          R"json({"schema_version":1,"activity_id":"01980000-0000-7000-8000-000000001030","attempt_id":"01980000-0000-7000-8000-000000001032","lease_generation":"1","result":{"value":"done"}})json",
      .completed_at_ = fixed_time() + std::chrono::seconds(1),
  });
  REQUIRE(completed.has_value());

  centurion::service::watch_run_request watch;
  watch.set_run_id(run_id);
  watch.set_replay_only(true);
  auto replay = service.watch_run(watch);
  INFO((replay.has_value() ? std::string_view{} : replay.error().message()));
  REQUIRE(replay.has_value());
  REQUIRE(replay->size() == 5U);
  CHECK((*replay)[3].event().payload_case() == ::centurion::v1::RunEvent::kActivityScheduled);
  CHECK((*replay)[3].event().activity_scheduled().command_key() == "service-fake");
  CHECK((*replay)[4].event().payload_case() == ::centurion::v1::RunEvent::kActivityCompleted);
  CHECK((*replay)[4].event().activity_completed().attempt_id() == (**claim).attempt_.id_);
}

TEST_CASE("run service rejects invalid and missing requests", "[service][run][validation]") {
  using centurion::service::error_code;

  service_workspace workspace("validation");
  auto              connection = open_database(workspace.path() / "centurion.db");
  prepare_database(connection);
  centurion::store::workflow_repository repository(connection);
  centurion::service::run_service       service(repository, fixed_time);

  auto missing_definition = service.start_run(start_request());
  REQUIRE_FALSE(missing_definition.has_value());
  CHECK(missing_definition.error().code() == error_code::not_found);

  insert_definition(repository);
  auto invalid_id = service.start_run(start_request("not-a-uuidv7"));
  REQUIRE_FALSE(invalid_id.has_value());
  CHECK(invalid_id.error().code() == error_code::invalid_argument);

  auto started = service.start_run(start_request("01980000-0000-7000-8000-000000001011"));
  REQUIRE(started.has_value());

  centurion::service::get_run_request missing;
  missing.set_run_id("01980000-0000-7000-8000-000000001099");
  auto absent = service.get_run(missing);
  REQUIRE_FALSE(absent.has_value());
  CHECK(absent.error().code() == error_code::not_found);
}

// ===========================================================================
// Scenario 1506 — follow_run on an unknown run id returns not_found before
// any sink delivery.
// ===========================================================================
TEST_CASE("WatchRun cannot reach a foreign console's run by omitting console_session_id",
          "[service][watch][authorization][lineage]") {
  service_workspace workspace("watch-lineage");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              db            = open_database(database_path);
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-0000000000a0");
  create_follow_run(repo, follow_run_id_2, "01981000-0000-7000-8000-0000000000b0");
  advance_to_terminal(repo, follow_run_id, 1, "01981000-0000-7000-8000-0000000000a");
  // Only the first run is claimed by a console session, and that session is
  // owned by `principal:operator`.
  link_control_console(database_path, follow_run_id);

  centurion::store::console_repository consoles(db);
  centurion::service::run_service      service(repo, fixed_time, nullptr, std::chrono::milliseconds(5), &consoles);
  constexpr std::string_view           owner    = "principal:operator";
  constexpr std::string_view           intruder = "principal:intruder";
  constexpr std::string_view           console  = "01980000-0000-7000-8000-000000001080";

  // The intruder is denied the console-named follow directive.
  centurion::service::prepare_run_follow_request prepare;
  prepare.set_console_session_id(std::string(console));
  prepare.set_run_id(std::string(follow_run_id));
  auto prepared = service.prepare_run_follow(prepare, intruder);
  REQUIRE_FALSE(prepared.has_value());
  CHECK(prepared.error().code() == centurion::service::error_code::not_found);

  // The same principal must not reach the same run's events by dropping the
  // field, and the rejection must be the same projection an absent run gives.
  auto replay = watch_request(follow_run_id);
  replay.set_replay_only(true);
  CHECK_FALSE(replay.has_console_session_id());
  auto denied = service.watch_run(replay, intruder);
  REQUIRE_FALSE(denied.has_value());
  CHECK(denied.error().code() == centurion::service::error_code::not_found);

  auto absent = watch_request("01981000-0000-7000-8000-000000009999");
  absent.set_replay_only(true);
  auto missing = service.watch_run(absent, intruder);
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == denied.error().code());
  CHECK(missing.error().message() == denied.error().message());

  // The streaming path enforces the same rule and never touches its sink.
  bool             sink_called = false;
  std::stop_source stop;
  auto             followed =
      service.follow_run(watch_request(follow_run_id), [&](const auto&) { sink_called = true; }, stop.get_token(), intruder);
  REQUIRE_FALSE(followed.has_value());
  CHECK(followed.error().code() == centurion::service::error_code::not_found);
  CHECK_FALSE(sink_called);

  // The owning principal still reaches the run with the field omitted.
  auto allowed = service.watch_run(replay, owner);
  INFO((allowed.has_value() ? std::string_view{} : allowed.error().message()));
  REQUIRE(allowed.has_value());
  CHECK(allowed->size() == 4U);

  // A run no console claims stays on the ungated baseline run surface.
  auto unclaimed = watch_request(follow_run_id_2);
  unclaimed.set_replay_only(true);
  auto bare = service.watch_run(unclaimed, intruder);
  INFO((bare.has_value() ? std::string_view{} : bare.error().message()));
  REQUIRE(bare.has_value());
  CHECK(bare->size() == 1U);
}

TEST_CASE("GetRun cannot read a foreign console's run and leaks no existence oracle", "[service][run][authorization][lineage]") {
  service_workspace workspace("get-run-lineage");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              db            = open_database(database_path);
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-0000000000a0");
  create_follow_run(repo, follow_run_id_2, "01981000-0000-7000-8000-0000000000b0");
  // Only the first run is claimed by a console session owned by the operator.
  link_control_console(database_path, follow_run_id);

  centurion::store::console_repository consoles(db);
  centurion::service::run_service      service(repo, fixed_time, nullptr, std::chrono::milliseconds(5), &consoles);
  constexpr std::string_view           owner    = "principal:operator";
  constexpr std::string_view           intruder = "principal:intruder";

  const auto get_request = [](std::string_view run_id) {
    centurion::service::get_run_request request;
    request.set_run_id(std::string(run_id));
    return request;
  };

  // The intruder is denied the claimed run, and the rejection must be the same
  // projection an absent run gives — no existence oracle.
  auto denied = service.get_run(get_request(follow_run_id), intruder);
  REQUIRE_FALSE(denied.has_value());
  CHECK(denied.error().code() == centurion::service::error_code::not_found);

  auto missing = service.get_run(get_request("01981000-0000-7000-8000-000000009999"), intruder);
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == denied.error().code());
  CHECK(missing.error().message() == denied.error().message());

  // The owning principal still reads the claimed run.
  auto allowed = service.get_run(get_request(follow_run_id), owner);
  INFO((allowed.has_value() ? std::string_view{} : allowed.error().message()));
  REQUIRE(allowed.has_value());
  CHECK(allowed->run().id() == follow_run_id);

  // A run no console claims stays on the ungated baseline run surface.
  auto bare = service.get_run(get_request(follow_run_id_2), intruder);
  INFO((bare.has_value() ? std::string_view{} : bare.error().message()));
  REQUIRE(bare.has_value());
  CHECK(bare->run().id() == follow_run_id_2);
}

namespace {

/** @brief Three launches of one run in the ledger: a finished provider agent, a finished command, one still running. */
auto seed_executions(const std::filesystem::path& path, std::string_view run_id) -> void {
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  const std::string sha(64, 'a');
  const auto        sql     = std::format(R"sql(
insert into activities (id, run_id, command_key, activity_type, effect_class, reconciliation_policy_json,
  late_result_policy_json, status, input_json, input_sha256, retry_policy_json, created_at)
values ('01980000-0000-7000-8000-000000002001', '{0}', 'agent-1', 'provider.agent.fixture@1', 'at_most_once', '{{}}', '{{}}',
        'pending', '{{}}', '{1}', '{{}}', 1);
insert into activity_attempts (id, activity_id, ordinal, worker_id, lease_generation, dispatch_state, status, started_at)
values ('01980000-0000-7000-8000-000000002002', '01980000-0000-7000-8000-000000002001', 1, 'w', 1, 'dispatched', 'running', 1);
insert into command_policies (id, entry_name, revision, digest, content_json, recorded_at)
values ('01980000-0000-7000-8000-000000002003', 'provider.agent.fixture', 1, '{1}', '{{}}', 1),
       ('01980000-0000-7000-8000-000000002004', 'command.exec', 1, '{1}', '{{}}', 1);
insert into command_executions (id, activity_id, attempt_id, kind, policy_entry_name, policy_digest, executable_path,
  argument_digest, intent_operation_key, terminal_class, exit_status, started_at, completed_at, model, usage_json,
  transcript_staged_key, standard_output_bytes)
values ('01980000-0000-7000-8000-000000002010', '01980000-0000-7000-8000-000000002001', '01980000-0000-7000-8000-000000002002',
        'provider_agent', 'provider.agent.fixture', '{1}', '/bin/fixture', '{1}', 'k1', 'completed', 0, 1000, 2500,
        'fixture-model', '{{"output_tokens":7}}', 'attempt.jsonl', 42),
       ('01980000-0000-7000-8000-000000002011', '01980000-0000-7000-8000-000000002001', '01980000-0000-7000-8000-000000002002',
        'command', 'command.exec', '{1}', '/bin/echo', '{1}', 'k2', 'failed', 3, 3000, 3100, null, null, null, 0);
insert into command_executions (id, activity_id, attempt_id, kind, policy_entry_name, policy_digest, executable_path,
  argument_digest, intent_operation_key, started_at)
values ('01980000-0000-7000-8000-000000002012', '01980000-0000-7000-8000-000000002001', '01980000-0000-7000-8000-000000002002',
        'command', 'command.exec', '{1}', '/bin/sleep', '{1}', 'k3', 4000);
)sql",
                                          run_id, sha);
  char*             failure = nullptr;
  const auto        status  = sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &failure);
  INFO((failure == nullptr ? std::string{} : std::string(failure)));
  sqlite3_free(failure);
  sqlite3_close(raw);
  REQUIRE(status == SQLITE_OK);
}

} // namespace

TEST_CASE("ListRunExecutions pages a run's launches and leaks no existence oracle", "[service][run][inspection][6605]") {
  // Decision 1157: the ledger, through the protocol, authorized exactly like GetRun.
  service_workspace workspace("list-executions");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              db            = open_database(database_path);
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-0000000000a0");
  link_control_console(database_path, follow_run_id);
  seed_executions(database_path, follow_run_id);

  centurion::store::console_repository consoles(db);
  centurion::service::run_service      service(repo, fixed_time, nullptr, std::chrono::milliseconds(5), &consoles);
  const auto                           request = [](std::string_view run_id, std::uint32_t size, std::string token = {}) {
    centurion::service::list_run_executions_request built;
    built.set_run_id(std::string(run_id));
    built.mutable_page()->set_page_size(size);
    built.mutable_page()->set_page_token(std::move(token));
    return built;
  };

  // The owner reads every launch, oldest first, across pages.
  auto first = service.list_executions(request(follow_run_id, 2), "principal:operator");
  INFO((first.has_value() ? std::string_view{} : first.error().message()));
  REQUIRE(first.has_value());
  REQUIRE(first->executions_size() == 2);
  const auto& agent = first->executions(0);
  CHECK(agent.kind() == "provider_agent");
  CHECK(agent.vendor() == "fixture");
  CHECK(agent.model() == "fixture-model");
  CHECK(agent.terminal_class() == "completed");
  CHECK(agent.exit_status() == 0);
  CHECK(agent.standard_output_bytes() == 42U);
  CHECK(agent.usage_json() == R"({"output_tokens":7})");
  CHECK(agent.transcript_staged_key() == "attempt.jsonl");
  CHECK_FALSE(agent.has_transcript_artifact_id());
  CHECK(agent.completed_at().seconds() * 1000 + agent.completed_at().nanos() / 1'000'000 == 2500);
  const auto& command = first->executions(1);
  CHECK(command.kind() == "command");
  CHECK_FALSE(command.has_vendor());
  CHECK(command.exit_status() == 3);
  REQUIRE_FALSE(first->page().next_page_token().empty());

  auto second = service.list_executions(request(follow_run_id, 2, first->page().next_page_token()), "principal:operator");
  REQUIRE(second.has_value());
  REQUIRE(second->executions_size() == 1);
  CHECK_FALSE(second->executions(0).has_terminal_class());
  CHECK_FALSE(second->executions(0).has_completed_at());
  CHECK(second->page().next_page_token().empty());

  // A foreign principal gets exactly what an absent run gives.
  auto denied  = service.list_executions(request(follow_run_id, 10), "principal:intruder");
  auto missing = service.list_executions(request("01981000-0000-7000-8000-000000009999", 10), "principal:intruder");
  REQUIRE_FALSE(denied.has_value());
  REQUIRE_FALSE(missing.has_value());
  CHECK(denied.error().code() == centurion::service::error_code::not_found);
  CHECK(missing.error().code() == denied.error().code());
  CHECK(missing.error().message() == denied.error().message());

  // Through the dispatch gate the same answer holds.
  const centurion::service::rpc_gate_context gate{.principal_ = "principal:intruder"};
  auto gated = centurion::service::dispatch_list_run_executions(service, request(follow_run_id, 10), gate);
  REQUIRE_FALSE(gated.has_value());
  CHECK(gated.error().code() == centurion::service::error_code::not_found);
}

TEST_CASE("shared run dispatch denies a foreign principal for each authorized method and target",
          "[service][rpc][dispatch][authorization][lineage]") {
  service_workspace workspace("dispatch-scope-denial");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              db            = open_database(database_path);
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-0000000000a0");
  link_control_console(database_path, follow_run_id);

  centurion::store::console_repository       consoles(db);
  centurion::service::run_service            service(repo, fixed_time, nullptr, std::chrono::milliseconds(5), &consoles);
  constexpr std::string_view                 intruder = "principal:intruder";
  const centurion::service::rpc_gate_context gate{.principal_ = intruder};

  // TLS maps only the authenticated principal into this shared boundary. These
  // checks prove method/target authorization still occurs after that mapping,
  // rather than being inferred from successful TLS authentication.
  centurion::service::get_run_request get;
  get.set_run_id(std::string(follow_run_id));
  auto denied_get = centurion::service::dispatch_get_run(service, get, gate);
  REQUIRE_FALSE(denied_get.has_value());
  CHECK(denied_get.error().code() == centurion::service::error_code::not_found);

  auto watch = watch_request(follow_run_id);
  watch.set_replay_only(true);
  auto denied_watch = centurion::service::dispatch_watch_run(service, watch, gate);
  REQUIRE_FALSE(denied_watch.has_value());
  CHECK(denied_watch.error().code() == centurion::service::error_code::not_found);
}

TEST_CASE("follow_run on unknown run id returns not_found before any sink delivery", "[service][follow][error]") {
  service_workspace workspace("follow-not-found");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  centurion::service::run_service       service(repo, fixed_time);

  bool             sink_called = false;
  std::stop_source stop;
  auto             result = service.follow_run(
      watch_request("01981000-0000-7000-8000-000000009999"), [&](const auto&) { sink_called = true; }, stop.get_token());

  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == centurion::service::error_code::not_found);
  CHECK_FALSE(sink_called);
}

TEST_CASE("follow_run validates its request and polling configuration before delivery", "[service][follow][validation]") {
  service_workspace workspace("follow-validation");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-000000009001");

  bool                                  sink_called = false;
  std::stop_source                      stop;
  centurion::service::watch_run_request empty_request;
  centurion::service::run_service       service(repo, fixed_time);
  auto empty = service.follow_run(empty_request, [&](const auto&) { sink_called = true; }, stop.get_token());
  REQUIRE_FALSE(empty.has_value());
  CHECK(empty.error().code() == centurion::service::error_code::invalid_argument);

  auto missing_sink = service.follow_run(watch_request(follow_run_id), {}, stop.get_token());
  REQUIRE_FALSE(missing_sink.has_value());
  CHECK(missing_sink.error().code() == centurion::service::error_code::invalid_argument);

  centurion::service::run_service invalid_poll(repo, fixed_time, nullptr, std::chrono::milliseconds::zero());
  auto                            invalid_interval =
      invalid_poll.follow_run(watch_request(follow_run_id), [&](const auto&) { sink_called = true; }, stop.get_token());
  REQUIRE_FALSE(invalid_interval.has_value());
  CHECK(invalid_interval.error().code() == centurion::service::error_code::invalid_argument);
  CHECK_FALSE(sink_called);
}

// ===========================================================================
// Scenario 1505 — run already terminal before follow starts: delivers full
// history including terminal event and returns immediately without waiting.
//
// Lifecycle (4 events): seq 1 (started), seq 2 (pending→runnable), seq 3
// (runnable→running), seq 4 (running→completed, terminal).
// ===========================================================================
TEST_CASE("follow_run on already-terminal run delivers full history and returns", "[service][follow][terminal]") {
  service_workspace workspace("follow-already-terminal");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-0000000000a1");
  // seq 2 (pending→runnable), seq 3 (runnable→running), seq 4 (running→completed)
  advance_to_terminal(repo, follow_run_id, 1, "01981000-0000-7000-8000-0000000000b");

  centurion::service::run_service service(repo, fixed_time);

  std::vector<std::uint64_t> seqs;
  std::stop_source           stop;
  auto                       result = service.follow_run(
      watch_request(follow_run_id), [&](const auto& r) { seqs.push_back(r.event().sequence()); }, stop.get_token());

  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  // 4 events: started + pending→runnable + runnable→running + running→completed
  REQUIRE(seqs.size() == 4U);
  CHECK(seqs[0] == 1U);
  CHECK(seqs[1] == 2U);
  CHECK(seqs[2] == 3U);
  CHECK(seqs[3] == 4U);
}

TEST_CASE("follow_run at a terminal head returns without waiting or delivery", "[service][follow][terminal][cursor]") {
  service_workspace workspace("follow-terminal-head");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-000000009101");
  advance_to_terminal(repo, follow_run_id, 1, "01981000-0000-7000-8000-00000000911");

  bool                            sink_called = false;
  std::stop_source                stop;
  centurion::service::run_service service(repo, fixed_time);
  auto result = service.follow_run(watch_request(follow_run_id, 4), [&](const auto&) { sink_called = true; }, stop.get_token());

  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  CHECK_FALSE(sink_called);
}

// ===========================================================================
// Notifier-path resume-at-terminal: with a notifier attached the follow runs on
// the bounded_replay_stream adapter (task 5328), whose only route out of an
// at-or-past-terminal resume is the completion_source terminal shortcut. If that
// shortcut were dropped the stream would idle to its multi-year horizon; a bound
// on the wait proves the shortcut fires. The "past terminal" cursor also proves
// the high-water clamp keeps a resume beyond the durable head off the adapter's
// invalid_cursor guard, preserving the pre-migration ungated run-surface behavior.
// ===========================================================================
TEST_CASE("follow_run on the notifier path resumes at or past a terminal cursor without a deadline hang",
          "[service][follow][terminal][notifier]") {
  service_workspace workspace("follow-notifier-terminal-resume");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  centurion::notify::run_notifier       notifier;
  auto hook = [&notifier](std::string_view run_id, std::uint64_t seq) { notifier.publish(run_id, seq); };
  centurion::store::workflow_repository writer(db, hook);
  insert_follow_definition(writer);
  create_follow_run(writer, follow_run_id, "01981000-0000-7000-8000-00000000c001");
  // seq 1 (started) + seq 2 (pending→runnable) + seq 3 (runnable→running) + seq 4 (running→completed, terminal).
  advance_to_terminal(writer, follow_run_id, 1, "01981000-0000-7000-8000-0000000000c");

  // Follower uses its own connection and the notifier, selecting the adapter path.
  auto                                  follower_db = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository follower_repo(follower_db);
  centurion::service::run_service       follower_service(follower_repo, fixed_time, &notifier);

  // Resume exactly at the terminal cursor (seq 4) and well past it (seq 99).
  // Both must return promptly with success and no delivery.
  for (const std::uint64_t cursor : {std::uint64_t{4}, std::uint64_t{99}}) {
    CAPTURE(cursor);
    bool             sink_called = false;
    std::stop_source stop;
    auto             pending = std::async(std::launch::async, [&] {
      return follower_service.follow_run(
          watch_request(follow_run_id, cursor), [&](const auto&) { sink_called = true; }, stop.get_token());
    });
    // A generous bound relative to the multi-year horizon: readiness proves the
    // completion shortcut fired rather than the stream idling to its deadline.
    REQUIRE(pending.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    auto result = pending.get();
    INFO((result.has_value() ? std::string_view{} : result.error().message()));
    REQUIRE(result.has_value());
    CHECK_FALSE(sink_called);
  }
}

TEST_CASE("follow_run exposes non-advancing keepalives without durable mutation", "[service][follow][keepalive][cursor]") {
  using namespace std::chrono_literals;
  service_workspace workspace("follow-keepalive");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::notify::run_notifier       notifier;
  centurion::store::workflow_repository writer(
      db, [&notifier](std::string_view run_id, std::uint64_t sequence) { notifier.publish(run_id, sequence); });
  insert_follow_definition(writer);
  create_follow_run(writer, follow_run_id, "01981000-0000-7000-8000-00000000c101");
  auto                                  follower_db = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository follower_repo(follower_db);
  // Keep the producer's durable recheck and the consumer's keepalive on a
  // realistic interval. A 20 ms interval makes their independent steady-clock
  // waits race under instrumentation instead of testing the wire contract.
  centurion::service::run_service                service(follower_repo, fixed_time, &notifier, 200ms);
  std::stop_source                               stop;
  std::vector<::centurion::v1::WatchRunResponse> delivered;
  auto                                           request = watch_request(follow_run_id);
  request.set_include_keepalives(true);
  auto pending = std::async(std::launch::async, [&] {
    return service.follow_run(
        request,
        [&](const ::centurion::v1::WatchRunResponse& response) {
          delivered.push_back(response);
          if (response.has_keepalive())
            stop.request_stop();
          return true;
        },
        stop.get_token());
  });
  REQUIRE(pending.wait_for(10s) == std::future_status::ready);
  auto result = pending.get();
  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  REQUIRE(delivered.size() >= 2U);
  REQUIRE(delivered.front().has_event());
  CHECK(delivered.front().event().sequence() == 1U);
  REQUIRE(delivered[1].has_keepalive());
  CHECK_FALSE(delivered[1].has_event());
  CHECK(delivered[1].keepalive().last_sequence() == 1U);
  auto events = writer.events(follow_run_id, 0);
  REQUIRE(events.has_value());
  CHECK(events->size() == 1U);
}

// ===========================================================================
// Scenario 1504 — follow_run returns after delivering the terminal event
// without requiring the stop token.
//
// Lifecycle: seq 1 (started) pre-seeded; then live: seq 2 (pending→runnable),
// seq 3 (runnable→running), seq 4 (running→completed, terminal).
// ===========================================================================
TEST_CASE("follow_run returns after delivering the terminal event", "[service][follow][terminal]") {
  service_workspace workspace("follow-terminal-exit");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  centurion::notify::run_notifier       notifier;
  auto hook = [&notifier](std::string_view run_id, std::uint64_t seq) { notifier.publish(run_id, seq); };
  centurion::store::workflow_repository writer(db, hook);
  insert_follow_definition(writer);
  create_follow_run(writer, follow_run_id, "01981000-0000-7000-8000-000000001001");

  // Reader connection for the follower.
  auto                                  follower_db = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository follower_repo(follower_db);
  centurion::service::run_service       follower_service(follower_repo, fixed_time, &notifier);

  std::vector<std::uint64_t>                                    seqs;
  std::stop_source                                              stop;
  std::latch                                                    started(1);
  std::optional<std::expected<void, centurion::service::error>> follow_result;

  std::jthread follow_thread([&](std::stop_token) {
    started.count_down();
    follow_result = follower_service.follow_run(
        watch_request(follow_run_id), [&](const auto& r) { seqs.push_back(r.event().sequence()); }, stop.get_token());
  });

  // Wait for the follower thread to start (initial replay will deliver seq 1).
  started.wait();
  // Give the follower a moment to subscribe and enter wait().
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  // Commit non-terminal and then terminal transitions.
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01981000-0000-7000-8000-000000001002");
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01981000-0000-7000-8000-000000001003");
  commit_terminal(writer, follow_run_id, centurion::store::run_status::completed, 3, "01981000-0000-7000-8000-000000001004");

  follow_thread.join();
  REQUIRE(follow_result.has_value());
  INFO((follow_result->has_value() ? std::string_view{} : follow_result->error().message()));
  REQUIRE(follow_result->has_value());

  // All four events must be delivered in sequence order.
  REQUIRE(seqs.size() == 4U);
  CHECK(seqs[0] == 1U);
  CHECK(seqs[1] == 2U);
  CHECK(seqs[2] == 3U);
  CHECK(seqs[3] == 4U);
}

// ===========================================================================
// Scenario 1501 — follow replays from cursor then streams live events in
// sequence order without gaps or duplicates across the handoff.
//
// Lifecycle: seq 1 pre-seeded; live after initial replay done: seq 2
// (pending→runnable), seq 3 (runnable→running), seq 4 (running→completed).
// ===========================================================================
TEST_CASE("follow_run delivers history then live events in sequence order", "[service][follow][ordering]") {
  service_workspace workspace("follow-replay-then-live");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  centurion::notify::run_notifier       notifier;
  auto hook = [&notifier](std::string_view run_id, std::uint64_t seq) { notifier.publish(run_id, seq); };
  centurion::store::workflow_repository writer(db, hook);
  insert_follow_definition(writer);
  create_follow_run(writer, follow_run_id, "01981000-0000-7000-8000-000000002001");
  // seq 1 (started) is pre-seeded before follow starts.

  // Follower uses its own connection.
  auto                                  follower_db = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository follower_repo(follower_db);
  centurion::service::run_service       follower_service(follower_repo, fixed_time, &notifier);

  std::vector<std::uint64_t>                                    seqs;
  std::mutex                                                    seqs_mutex;
  std::latch                                                    initial_replay_done(1);
  std::stop_source                                              stop;
  std::optional<std::expected<void, centurion::service::error>> follow_result;

  std::jthread follow_thread([&](std::stop_token) {
    follow_result = follower_service.follow_run(
        watch_request(follow_run_id),
        [&](const auto& r) {
          std::scoped_lock lock(seqs_mutex);
          seqs.push_back(r.event().sequence());
          if (seqs.size() == 1U) {
            // Initial replay of seq 1 complete; signal main thread to commit more.
            initial_replay_done.count_down();
          }
        },
        stop.get_token());
  });

  initial_replay_done.wait();
  // Commit live events after the initial replay: seq 2, seq 3, seq 4 (terminal).
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01981000-0000-7000-8000-000000002002");
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01981000-0000-7000-8000-000000002003");
  commit_terminal(writer, follow_run_id, centurion::store::run_status::completed, 3, "01981000-0000-7000-8000-000000002004");

  follow_thread.join();
  REQUIRE(follow_result.has_value());
  INFO((follow_result->has_value() ? std::string_view{} : follow_result->error().message()));
  REQUIRE(follow_result->has_value());

  std::scoped_lock lock(seqs_mutex);
  REQUIRE(seqs.size() == 4U);
  CHECK(seqs[0] == 1U);
  CHECK(seqs[1] == 2U);
  CHECK(seqs[2] == 3U);
  CHECK(seqs[3] == 4U);
}

// ===========================================================================
// Scenario 1502 — events committed during the replay phase are delivered
// exactly once (no gaps, no duplicates) across the subscribe/replay handoff.
//
// All transitions are pre-committed before follow_run is called so events
// may arrive during the initial replay.  Cursor arithmetic guarantees
// exactly-once delivery regardless of the replay/live boundary.
// ===========================================================================
TEST_CASE("follow_run delivers events exactly once across subscribe-replay handoff", "[service][follow][exactly-once]") {
  service_workspace workspace("follow-exactly-once");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  centurion::notify::run_notifier       notifier;
  auto hook = [&notifier](std::string_view run_id, std::uint64_t seq) { notifier.publish(run_id, seq); };
  centurion::store::workflow_repository writer(db, hook);
  insert_follow_definition(writer);
  create_follow_run(writer, follow_run_id, "01981000-0000-7000-8000-000000003001");

  // Follower uses its own read connection.
  auto                                  follower_db = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository follower_repo(follower_db);
  centurion::service::run_service       follower_service(follower_repo, fixed_time, &notifier);

  // Pre-commit all transitions before follow_run is called.
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01981000-0000-7000-8000-000000003002");
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01981000-0000-7000-8000-000000003003");
  commit_terminal(writer, follow_run_id, centurion::store::run_status::completed, 3, "01981000-0000-7000-8000-000000003004");

  std::vector<std::uint64_t> seqs;
  std::stop_source           stop;
  auto                       result = follower_service.follow_run(
      watch_request(follow_run_id), [&](const auto& r) { seqs.push_back(r.event().sequence()); }, stop.get_token());

  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  // All 4 events delivered: no gaps, no duplicates.
  REQUIRE(seqs.size() == 4U);
  CHECK(seqs[0] == 1U);
  CHECK(seqs[1] == 2U);
  CHECK(seqs[2] == 3U);
  CHECK(seqs[3] == 4U);
  // Verify strictly increasing (no duplicates).
  for (std::size_t i = 1; i < seqs.size(); ++i) {
    CHECK(seqs[i] > seqs[i - 1]);
  }
}

// ===========================================================================
// Scenario 1503 — in-process follower on its own connection is race-free
// against the executing supervisor (connection isolation).
//
// Lifecycle: seq 1 (started) pre-seeded; live: seq 2 (pending→runnable),
// seq 3 (runnable→running), seq 4 (running→completed, terminal).
// ===========================================================================
TEST_CASE("in-process follower on separate connection is race-free with concurrent writer", "[service][follow][concurrency]") {
  service_workspace workspace("follow-connection-isolation");
  auto              owner_db = open_database(workspace.path() / "centurion.db");
  prepare_database(owner_db);

  centurion::notify::run_notifier notifier;
  auto hook = [&notifier](std::string_view run_id, std::uint64_t seq) { notifier.publish(run_id, seq); };

  // Writer connection (simulates supervisor).
  centurion::store::workflow_repository writer(owner_db, hook);
  insert_follow_definition(writer);
  create_follow_run(writer, follow_run_id_2, "01981000-0000-7000-8000-000000004001");

  // Follower uses an independent connection to the same file (WAL allows
  // concurrent readers).
  auto                                  follower_db = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository follower_repo(follower_db);
  centurion::service::run_service       follower_service(follower_repo, fixed_time, &notifier);

  std::vector<std::uint64_t>                                    seqs;
  std::stop_source                                              stop;
  std::latch                                                    follow_started(1);
  std::optional<std::expected<void, centurion::service::error>> follow_result;

  // Follower thread.
  std::jthread follow_thread([&](std::stop_token) {
    follow_started.count_down();
    follow_result = follower_service.follow_run(
        watch_request(follow_run_id_2), [&](const auto& r) { seqs.push_back(r.event().sequence()); }, stop.get_token());
  });

  follow_started.wait();
  std::this_thread::sleep_for(std::chrono::milliseconds(10));

  // Writer: simulate supervisor committing transitions.
  commit_status_changed(writer, follow_run_id_2, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01981000-0000-7000-8000-000000004002");
  commit_status_changed(writer, follow_run_id_2, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01981000-0000-7000-8000-000000004003");
  commit_terminal(writer, follow_run_id_2, centurion::store::run_status::completed, 3, "01981000-0000-7000-8000-000000004004");

  follow_thread.join();
  REQUIRE(follow_result.has_value());
  INFO((follow_result->has_value() ? std::string_view{} : follow_result->error().message()));
  REQUIRE(follow_result->has_value());

  REQUIRE(seqs.size() == 4U);
  for (std::size_t i = 0; i < seqs.size(); ++i) {
    CHECK(seqs[i] == i + 1U);
  }
}

// ===========================================================================
// Scenario 1507 — stop at head delivers nothing and returns cleanly.
// ===========================================================================
TEST_CASE("follow_run stopped at head delivers nothing and returns cleanly", "[service][follow][empty]") {
  service_workspace workspace("follow-stop-at-head");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id_3, "01981000-0000-7000-8000-000000005001");
  // Run has seq 1 only; cursor set to 1 (already at head).
  centurion::service::run_service service(repo, fixed_time);

  bool             sink_called = false;
  std::stop_source stop;
  stop.request_stop(); // stop immediately — no new events will ever come

  auto result = service.follow_run(watch_request(follow_run_id_3, 1), [&](const auto&) { sink_called = true; }, stop.get_token());

  // Clean return, no error, no deliveries.
  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  CHECK_FALSE(sink_called);
}

TEST_CASE("follow_run stops between replayed events when its sink requests cancellation", "[service][follow][cancel]") {
  service_workspace workspace("follow-stop-during-replay");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-000000009201");
  advance_to_terminal(repo, follow_run_id, 1, "01981000-0000-7000-8000-00000000921");

  std::vector<std::uint64_t>      sequences;
  std::stop_source                stop;
  centurion::service::run_service service(repo, fixed_time);
  auto                            result = service.follow_run(
      watch_request(follow_run_id),
      [&](const auto& response) {
        sequences.push_back(response.event().sequence());
        stop.request_stop();
      },
      stop.get_token());

  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  REQUIRE(sequences.size() == 1U);
  CHECK(sequences.front() == 1U);
}

// ===========================================================================
// Scenario 1508 — poll-fallback follower observes another connection's
// commits within the configured interval.
//
// No notifier — the follower polls every 50 ms.  The writer commits three
// transitions after the first poll cycle; the follower sees all of them.
// Lifecycle: seq 1 pre-seeded; live: seq 2 (pending→runnable), seq 3
// (runnable→running), seq 4 (running→completed, terminal).
// ===========================================================================
TEST_CASE("poll-fallback follower observes commits from another connection within the interval", "[service][follow][poll]") {
  service_workspace workspace("follow-poll-fallback");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository writer(db);
  insert_follow_definition(writer);
  create_follow_run(writer, follow_run_id, "01981000-0000-7000-8000-000000006001");

  // Follower: separate connection, NO notifier — purely poll-based.
  auto                                  follower_db = open_database(workspace.path() / "centurion.db", false);
  centurion::store::workflow_repository follower_repo(follower_db);
  // Short poll interval (50 ms) so the test is fast.
  centurion::service::run_service follower_service(follower_repo, fixed_time, nullptr, std::chrono::milliseconds{50});

  std::vector<std::uint64_t>                                    seqs;
  std::stop_source                                              stop;
  std::latch                                                    follow_started(1);
  std::optional<std::expected<void, centurion::service::error>> follow_result;

  std::jthread follow_thread([&](std::stop_token) {
    follow_started.count_down();
    follow_result = follower_service.follow_run(
        watch_request(follow_run_id), [&](const auto& r) { seqs.push_back(r.event().sequence()); }, stop.get_token());
  });

  follow_started.wait();
  // Give the follower one poll cycle to deliver seq 1 and re-enter the wait.
  std::this_thread::sleep_for(std::chrono::milliseconds(80));

  // Commit three transitions from the writer connection.
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01981000-0000-7000-8000-000000006002");
  commit_status_changed(writer, follow_run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01981000-0000-7000-8000-000000006003");
  commit_terminal(writer, follow_run_id, centurion::store::run_status::completed, 3, "01981000-0000-7000-8000-000000006004");

  follow_thread.join();
  REQUIRE(follow_result.has_value());
  INFO((follow_result->has_value() ? std::string_view{} : follow_result->error().message()));
  REQUIRE(follow_result->has_value());

  REQUIRE(seqs.size() == 4U);
  CHECK(seqs[0] == 1U);
  CHECK(seqs[1] == 2U);
  CHECK(seqs[2] == 3U);
  CHECK(seqs[3] == 4U);
}

// ===========================================================================
// Scenario 1509 — watch_run live mode collects the follow stream instead of
// returning failed_precondition.
//
// The run is already terminal before watch_run is called so follow_run exits
// after the initial replay.  All 4 events are collected and the terminal
// event is a RunCompletedEvent, not an error.
// ===========================================================================
TEST_CASE("watch_run live mode collects the follow stream instead of failing", "[service][follow][watch]") {
  service_workspace workspace("watch-live-delegation");
  auto              db = open_database(workspace.path() / "centurion.db");
  prepare_database(db);
  centurion::store::workflow_repository repo(db);
  insert_follow_definition(repo);
  create_follow_run(repo, follow_run_id, "01981000-0000-7000-8000-000000007000");
  // seq 2 (pending→runnable), seq 3 (runnable→running), seq 4 (running→completed)
  advance_to_terminal(repo, follow_run_id, 1, "01981000-0000-7000-8000-00000000700");

  // Service without a notifier: watch_run(replay_only=false) uses poll
  // fallback, but since the run is already terminal the initial replay delivers
  // all events and follow_run returns immediately.
  centurion::service::run_service service(repo, fixed_time, nullptr, std::chrono::milliseconds{50});

  auto request = watch_request(follow_run_id);
  request.set_replay_only(false);

  auto result = service.watch_run(request);
  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
  REQUIRE(result->size() == 4U);
  CHECK((*result)[0].event().sequence() == 1U);
  CHECK((*result)[1].event().sequence() == 2U);
  CHECK((*result)[2].event().sequence() == 3U);
  CHECK((*result)[3].event().sequence() == 4U);
  // The terminal event payload is workflow.completed, not failed_precondition.
  CHECK((*result)[3].event().payload_case() == ::centurion::v1::RunEvent::kCompleted);
}

TEST_CASE("typed run control authorizes, replays, resumes, and cancels without duplicate signals", "[service][run][control]") {
  service_workspace workspace("typed-control");
  const auto        database_path = workspace.path() / "centurion.db";
  auto              database      = open_database(database_path);
  prepare_database(database);
  centurion::store::workflow_repository    workflow_repository(database);
  centurion::store::activity_repository    activity_repository(database);
  centurion::store::console_repository     console_repository(database);
  centurion::store::run_control_repository control_repository(database);
  insert_definition(workflow_repository);
  centurion::service::run_service starter(workflow_repository, fixed_time);
  auto                            started = starter.start_run(start_request());
  REQUIRE(started.has_value());
  const auto run_id = started->run().id();
  link_control_console(database_path, run_id);

  std::vector<centurion::service::run_control_action> signals;
  centurion::service::run_service                     service(
      workflow_repository, fixed_time, nullptr, std::chrono::milliseconds{50}, &console_repository, &control_repository,
      [&signals](std::string_view, centurion::service::run_control_action action) { signals.push_back(action); });

  centurion::service::pause_run_request pause;
  pause.set_request_id("01980000-0000-7000-8000-000000001090");
  pause.set_console_session_id("01980000-0000-7000-8000-000000001080");
  pause.set_run_id(run_id);
  pause.set_expected_event_sequence(1);
  auto paused = service.pause_run(pause, "principal:operator");
  INFO((paused ? std::string_view{} : paused.error().message()));
  REQUIRE(paused.has_value());
  CHECK(paused->result().intent() == ::centurion::v1::RUN_CONTROL_INTENT_PAUSE);
  CHECK_FALSE(paused->result().replayed());
  REQUIRE(signals.size() == 1U);
  CHECK(signals.front() == centurion::service::run_control_action::pause);

  auto replay = service.pause_run(pause, "principal:operator");
  REQUIRE(replay.has_value());
  CHECK(replay->result().replayed());
  CHECK(replay->result().run().id() == run_id);
  CHECK(signals.size() == 1U);

  auto unauthorized = pause;
  unauthorized.set_request_id("01980000-0000-7000-8000-000000001091");
  auto hidden = service.pause_run(unauthorized, "principal:other");
  REQUIRE_FALSE(hidden.has_value());
  CHECK(hidden.error().code() == centurion::service::error_code::not_found);

  auto quiesced = control_repository.quiesce(
      {.run_id_                    = run_id,
       .correlation_id_            = run_id,
       .quiesced_at_               = fixed_time() + std::chrono::milliseconds(1),
       .evaluator_drained_run_ids_ = {run_id},
       .event_factory_ = [](std::string_view, std::string_view, std::optional<std::string_view>, std::uint64_t generation,
                            std::uint64_t) -> std::expected<centurion::store::run_control_event_values, centurion::store::error> {
         return centurion::store::run_control_event_values{.id_ = "01980000-0000-7000-8000-000000001092",
                                                           .payload_json_ =
                                                               std::format(R"json({{"control_generation":{}}})json", generation)};
       }});
  REQUIRE(quiesced.has_value());
  CHECK(*quiesced == 1U);

  centurion::service::resume_run_request resume;
  resume.set_request_id("01980000-0000-7000-8000-000000001093");
  resume.set_console_session_id(pause.console_session_id());
  resume.set_run_id(run_id);
  resume.set_expected_event_sequence(3);
  auto resumed = service.resume_run(resume, "principal:operator");
  INFO((resumed ? std::string_view{} : resumed.error().message()));
  REQUIRE(resumed.has_value());
  CHECK(resumed->result().run().status() == ::centurion::v1::RUN_STATUS_RUNNABLE);
  REQUIRE(signals.size() == 2U);
  CHECK(signals.back() == centurion::service::run_control_action::resume);

  auto running = workflow_repository.transition_run({.run_id_             = run_id,
                                                     .expected_status_    = centurion::store::run_status::runnable,
                                                     .expected_sequence_  = 4,
                                                     .target_status_      = centurion::store::run_status::running,
                                                     .result_json_        = std::nullopt,
                                                     .error_json_         = std::nullopt,
                                                     .event_id_           = "01980000-0000-7000-8000-000000001095",
                                                     .event_type_         = "workflow.running",
                                                     .command_key_        = std::nullopt,
                                                     .activity_id_        = std::nullopt,
                                                     .causation_event_id_ = std::nullopt,
                                                     .correlation_id_     = run_id,
                                                     .payload_json_       = "{}",
                                                     .created_at_         = fixed_time() + std::chrono::milliseconds(2)});
  REQUIRE(running.has_value());
  auto scheduled = activity_repository.schedule({.id_                         = "01980000-0000-7000-8000-000000001096",
                                                 .run_id_                     = run_id,
                                                 .command_key_                = "cancel-with-timer",
                                                 .activity_type_              = "test.activity",
                                                 .effect_                     = centurion::store::activity_effect::pure,
                                                 .idempotency_key_            = std::nullopt,
                                                 .reconciliation_policy_json_ = "{}",
                                                 .late_result_policy_json_    = "{}",
                                                 .input_json_                 = "{}",
                                                 .input_sha256_               = std::string(64, 'c'),
                                                 .retry_policy_json_          = "{}",
                                                 .timeout_at_                 = std::nullopt,
                                                 .expected_run_status_        = centurion::store::run_status::running,
                                                 .expected_run_sequence_      = 5,
                                                 .event_id_                   = "01980000-0000-7000-8000-000000001097",
                                                 .correlation_id_             = run_id,
                                                 .event_payload_json_         = "{}",
                                                 .created_at_                 = fixed_time() + std::chrono::milliseconds(3)});
  REQUIRE(scheduled.has_value());
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  const auto timer_sql = R"sql(
insert into durable_timers (id, activity_id, timer_type, fire_at, status, created_at)
values ('01980000-0000-7000-8000-000000001098',
        '01980000-0000-7000-8000-000000001096', 'activity_retry', 999, 'pending', 4);
)sql";
  REQUIRE(sqlite3_exec(raw, timer_sql, nullptr, nullptr, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);

  centurion::service::cancel_run_request cancel;
  cancel.set_request_id("01980000-0000-7000-8000-000000001094");
  cancel.set_console_session_id(pause.console_session_id());
  cancel.set_run_id(run_id);
  cancel.set_expected_event_sequence(6);
  auto cancelled = service.cancel_run(cancel, "principal:operator");
  INFO((cancelled ? std::string_view{} : cancelled.error().message()));
  REQUIRE(cancelled.has_value());
  CHECK(cancelled->result().intent() == ::centurion::v1::RUN_CONTROL_INTENT_CANCEL);
  CHECK(cancelled->result().quiesced());
  REQUIRE(signals.size() == 3U);
  CHECK(signals.back() == centurion::service::run_control_action::cancel);

  // The run is claimed by `principal:operator`'s console, so replaying its
  // events requires that lineage even though the request names no console.
  auto cancellation_events = service.watch_run(watch_request(run_id, 6), "principal:operator");
  REQUIRE(cancellation_events.has_value());
  REQUIRE(cancellation_events->size() == 4U);
  CHECK((*cancellation_events)[0].event().payload_case() == ::centurion::v1::RunEvent::kCancelRequested);
  CHECK((*cancellation_events)[1].event().payload_case() == ::centurion::v1::RunEvent::kActivityCancelled);
  CHECK((*cancellation_events)[1].event().activity_cancelled().activity_id() == scheduled->id_);
  CHECK((*cancellation_events)[2].event().payload_case() == ::centurion::v1::RunEvent::kTimerCancelled);
  CHECK((*cancellation_events)[2].event().timer_cancelled().timer_id() == "01980000-0000-7000-8000-000000001098");
  CHECK((*cancellation_events)[3].event().payload_case() == ::centurion::v1::RunEvent::kCancelled);

  auto late_replay = service.pause_run(pause, "principal:operator");
  REQUIRE(late_replay.has_value());
  CHECK(late_replay->result().replayed());
  CHECK(late_replay->result().run().SerializeAsString() == paused->result().run().SerializeAsString());
  CHECK(late_replay->result().intent() == paused->result().intent());
  CHECK(late_replay->result().control_generation() == paused->result().control_generation());
  CHECK(late_replay->result().cancellation_generation() == paused->result().cancellation_generation());
  CHECK(late_replay->result().achieved_state() == paused->result().achieved_state());
  CHECK(late_replay->result().quiesced() == paused->result().quiesced());
}
