/**
 * @file
 * @brief Verifies fail-closed workspace capability advertisement across its configured and operational axes.
 *
 * The suite drives the advertisement decision over every combination of the two axes, proves the composed probe
 * memoizes and chains without ever synthesizing a key, and evaluates the operational axis against migrated and
 * unmigrated stores.
 */
#include "artifact_readiness.hpp"
#include "workspace_readiness.hpp"

#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import std;
import centurion.store;

namespace {

using centurion::service::advertise_workspace_capability;
using centurion::service::authorize_workspace_capability;
using centurion::service::capability_transport;
using centurion::service::evaluate_workspace_runtime_readiness;
using centurion::service::is_local_capability_transport;
using centurion::service::is_workspace_capability;
using centurion::service::is_workspace_tool_capability;
using centurion::service::workspace_capability_caller;
using centurion::service::workspace_capability_configuration;
using centurion::service::workspace_capability_probe;
using centurion::service::workspace_read_file_model_capability;
using centurion::service::workspace_read_file_tool_capability;
using centurion::service::workspace_registry_capability;
using centurion::service::workspace_runtime_readiness;
using centurion::service::workspace_selection_capability;
using centurion::service::workspace_write_file_model_capability;
using centurion::service::workspace_write_file_tool_capability;

class temp_store {
  std::filesystem::path _root;

public:
  explicit temp_store(std::string_view name)
      : _root(std::filesystem::temp_directory_path() / std::format("centurion-workspace-readiness-{}-{}", name,
                                                                   std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
  }
  ~temp_store() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  temp_store(const temp_store&)                    = delete;
  auto operator=(const temp_store&) -> temp_store& = delete;
  temp_store(temp_store&&)                         = delete;
  auto operator=(temp_store&&) -> temp_store&      = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _root / "centurion.db";
  }
};

constexpr auto now() -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'750'000'000'123));
}

// Every axis combination that can produce an advertised key, so a later change
// that quietly relaxes one conjunct is caught rather than absorbed.
constexpr workspace_runtime_readiness all_ready{
    .registry_ready_ = true, .selection_ready_ = true, .read_tool_ready_ = true, .write_tool_ready_ = true};

// Exactly the authorization axis the loopback listener composes for a frame that
// already passed `authenticate_frame`: the one-way digest principal every
// authenticated caller of that listener shares, on that listener's fixed
// transport. Cases about the configured and operational axes hold this fixed so
// each axis stays independently pinned; the authorization axis has its own cases.
auto authenticated_loopback() -> workspace_capability_caller {
  return {.principal_ = "centurion:loopback:token-sha256:"
                        "3f786850e387550fdab836ed7e6dc881de23001b8b7bd9b0dd8bcbbdd21fdb5b",
          .transport_ = capability_transport::loopback};
}

auto advertised_to_authenticated_loopback(std::string_view capability, const workspace_capability_configuration& configuration,
                                          const workspace_runtime_readiness& readiness) -> std::optional<std::uint32_t> {
  return advertise_workspace_capability(capability, configuration, readiness, authenticated_loopback());
}

// A well-formed 64-hex digest that is not the compiled mutation definition's. It
// stands for a definition row written by a binary whose mutation schemas, limits,
// or implementation version differ from this one's.
constexpr std::string_view drifted_digest = "00000000000000000000000000000000000000000000000000000000deadbeef";

auto migrated_store(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open({.path_ = path});
  REQUIRE(database.has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  REQUIRE(migrations->run(*database).has_value());
  return std::move(*database);
}

// Registers the compiled mutation definition at @p digest by raw SQL. Reconciling it
// is not usable here: the registry refuses to hold any definition beside the one
// being reconciled, and every case below needs the read definition present or a
// digest the compiled definition would never carry.
auto seed_mutation_definition(const std::filesystem::path& path, std::string_view digest) -> void {
  const auto compiled = centurion::store::compiled_workspace_write_file_definition(now());
  // The canonical limits rendering the store itself writes. It is spelled out rather
  // than derived because no public surface exposes it; a drift in that rendering
  // surfaces here as a definition this suite cannot read back, which is loud.
  constexpr std::string_view limits =
      R"json({"blocking_queue_admission_ms":1000,"maximum_continuations_per_turn":8,"maximum_path_bytes":4096,)json"
      R"json("maximum_read_bytes":262144,"maximum_result_bytes":393216,"maximum_sequential_calls_per_turn":8,)json"
      R"json("read_deadline_ms":10000})json";
  const auto sql = std::string{"insert into tool_definitions (id, name, version, effect_class, capability, "
                               "arguments_schema_json, result_schema_json, implementation_version, definition_sha256, "
                               "limits_json, created_at) values ('"} +
                   compiled.id_ + "', '" + compiled.name_ + "', 1, 'conditional_mutation', '" + compiled.capability_ + "', '" +
                   compiled.arguments_schema_json_ + "', '" + compiled.result_schema_json_ + "', '" +
                   compiled.implementation_version_ + "', '" + std::string{digest} + "', '" + std::string{limits} + "', 1);";
  sqlite3*   connection = nullptr;
  REQUIRE(sqlite3_open(path.string().c_str(), &connection) == SQLITE_OK);
  char*      message = nullptr;
  const auto status  = sqlite3_exec(connection, sql.c_str(), nullptr, nullptr, &message);
  const auto reason  = message ? std::string{message} : std::string{};
  sqlite3_free(message);
  sqlite3_close(connection);
  INFO(reason);
  REQUIRE(status == SQLITE_OK);
}

// Every caller shape the policy can be handed, paired with whether the
// authorization axis admits it for a model-facing tool key.
const std::vector<std::pair<workspace_capability_caller, bool>> caller_matrix{
    {workspace_capability_caller{}, false},
    {{.principal_ = {}, .transport_ = capability_transport::loopback}, false},
    {{.principal_ = "centurion:embedded:local", .transport_ = capability_transport::unspecified}, false},
    {{.principal_ = "remote-builder", .transport_ = capability_transport::mutual_tls}, false},
    {{.principal_ = "centurion:embedded:local", .transport_ = capability_transport::in_process}, true},
    {{.principal_ = "local-owner", .transport_ = capability_transport::unix_socket}, true},
    {authenticated_loopback(), true},
};

} // namespace

TEST_CASE("the six workspace keys are recognized and the four tool keys are distinguished", "[daemon][workspace][capability]") {
  for (const auto key :
       {workspace_registry_capability, workspace_selection_capability, workspace_read_file_tool_capability,
        workspace_read_file_model_capability, workspace_write_file_tool_capability, workspace_write_file_model_capability})
    CHECK(is_workspace_capability(key));
  CHECK(centurion::service::workspace_capability_keys.size() == 6);
  for (const auto key : {workspace_read_file_tool_capability, workspace_read_file_model_capability,
                         workspace_write_file_tool_capability, workspace_write_file_model_capability})
    CHECK(is_workspace_tool_capability(key));
  CHECK_FALSE(is_workspace_tool_capability(workspace_registry_capability));
  CHECK_FALSE(is_workspace_tool_capability(workspace_selection_capability));
  // The mutation keys are the exact strings ADR-0040 and the grant vocabulary use,
  // not a respelling: a grant carries `filesystem.workspace.write`, and the tool key
  // follows the read tool's `workspace.<verb>_file.v1` shape.
  CHECK(workspace_write_file_model_capability == "filesystem.workspace.write");
  CHECK(workspace_write_file_tool_capability == "workspace.write_file.v1");
  // A key this unit does not own — including an artifact key and a capability
  // that does not exist yet anywhere — is never claimed.
  CHECK_FALSE(is_workspace_capability("centurion.console"));
  CHECK_FALSE(is_workspace_capability(centurion::service::artifact_upload_capability));
  CHECK_FALSE(is_workspace_capability("process.build"));
  CHECK_FALSE(is_workspace_capability("git.local.read"));
}

TEST_CASE("registry and selection advertise on their own operational evidence and ignore the tool opt-in",
          "[daemon][workspace][capability]") {
  // The console-plane keys carry no configuration gate: an operator may register
  // and select a workspace on a daemon that offers the model no tool at all.
  const workspace_capability_configuration disabled{.tools_enabled_ = false};
  CHECK(advertised_to_authenticated_loopback(workspace_registry_capability, disabled, all_ready) == 1U);
  CHECK(advertised_to_authenticated_loopback(workspace_selection_capability, disabled, all_ready) == 1U);

  // Each layer answers only for itself: an unqueryable selection schema does not
  // pull the registry down, and vice versa.
  const workspace_runtime_readiness registry_only{
      .registry_ready_ = true, .selection_ready_ = false, .read_tool_ready_ = true, .write_tool_ready_ = true};
  CHECK(advertised_to_authenticated_loopback(workspace_registry_capability, disabled, registry_only) == 1U);
  CHECK(advertised_to_authenticated_loopback(workspace_selection_capability, disabled, registry_only) == std::nullopt);

  const workspace_runtime_readiness selection_only{
      .registry_ready_ = false, .selection_ready_ = true, .read_tool_ready_ = true, .write_tool_ready_ = true};
  CHECK(advertised_to_authenticated_loopback(workspace_registry_capability, disabled, selection_only) == std::nullopt);
  CHECK(advertised_to_authenticated_loopback(workspace_selection_capability, disabled, selection_only) == 1U);
}

TEST_CASE("a workspace read-tool key needs both the opt-in and an operational runtime", "[daemon][workspace][capability]") {
  const workspace_capability_configuration enabled{.tools_enabled_ = true};
  const workspace_capability_configuration disabled{.tools_enabled_ = false};
  const workspace_runtime_readiness        tool_unready{
      .registry_ready_ = true, .selection_ready_ = true, .read_tool_ready_ = false, .write_tool_ready_ = false};

  for (const auto key : {workspace_read_file_tool_capability, workspace_read_file_model_capability}) {
    // Configured and operational is the only combination that advertises.
    CHECK(advertised_to_authenticated_loopback(key, enabled, all_ready) == 1U);
    // Configured but not operational stays absent rather than degrading to `0`:
    // a zero is not a dispatch rejection at the RPC gate, so a zero here would
    // admit calls the runtime cannot serve.
    CHECK(advertised_to_authenticated_loopback(key, enabled, tool_unready) == std::nullopt);
    // Operational but not configured is the default daemon: the read runtime is
    // compiled in and deliberately not offered.
    CHECK(advertised_to_authenticated_loopback(key, disabled, all_ready) == std::nullopt);
    CHECK(advertised_to_authenticated_loopback(key, disabled, tool_unready) == std::nullopt);
  }

  // The tool key and its model capability are two names for one runtime slice,
  // so they can never disagree for any input.
  for (const auto& configuration : {enabled, disabled})
    for (const auto& readiness : {all_ready, tool_unready, workspace_runtime_readiness{}})
      CHECK(advertised_to_authenticated_loopback(workspace_read_file_tool_capability, configuration, readiness) ==
            advertised_to_authenticated_loopback(workspace_read_file_model_capability, configuration, readiness));
}

TEST_CASE("the mutation keys carry their own configuration opt-in and their own operational flag",
          "[daemon][workspace][capability][mutation]") {
  const workspace_capability_configuration both{.tools_enabled_ = true, .write_enabled_ = true};
  const workspace_capability_configuration surface_only{.tools_enabled_ = true, .write_enabled_ = false};
  const workspace_capability_configuration write_only{.tools_enabled_ = false, .write_enabled_ = true};
  const workspace_capability_configuration neither{};

  for (const auto key : {workspace_write_file_tool_capability, workspace_write_file_model_capability}) {
    CHECK(advertised_to_authenticated_loopback(key, both, all_ready) == 1U);
    // The whole of decision 926: an operator who enabled the read surface and never
    // named write is offered nothing. This is the assertion that fails if write is
    // ever folded back onto `workspace.tools.enabled`.
    CHECK(advertised_to_authenticated_loopback(key, surface_only, all_ready) == std::nullopt);
    // ...and the converse misconfiguration advertises nothing rather than offering
    // mutation on a daemon whose tool surface is off. It is not rejected at startup;
    // it is simply not advertised, which is the same answer every unmet conjunct gives.
    CHECK(advertised_to_authenticated_loopback(key, write_only, all_ready) == std::nullopt);
    CHECK(advertised_to_authenticated_loopback(key, neither, all_ready) == std::nullopt);
  }

  // The read keys are untouched by the new key in either direction: enabling write
  // cannot raise them and disabling it cannot lower them.
  for (const auto key : {workspace_read_file_tool_capability, workspace_read_file_model_capability}) {
    CHECK(advertised_to_authenticated_loopback(key, both, all_ready) == 1U);
    CHECK(advertised_to_authenticated_loopback(key, surface_only, all_ready) == 1U);
    CHECK(advertised_to_authenticated_loopback(key, write_only, all_ready) == std::nullopt);
  }

  // The operational axis separates the same way. These two readiness values are the
  // reachable states a daemon whose two definitions drifted independently can be in,
  // and each must advertise exactly one tool pair. Collapsing `write_tool_ready_`
  // into `read_tool_ready_` makes both lines below fail.
  const workspace_runtime_readiness read_current{
      .registry_ready_ = true, .selection_ready_ = true, .read_tool_ready_ = true, .write_tool_ready_ = false};
  const workspace_runtime_readiness write_current{
      .registry_ready_ = true, .selection_ready_ = true, .read_tool_ready_ = false, .write_tool_ready_ = true};
  CHECK(advertised_to_authenticated_loopback(workspace_read_file_tool_capability, both, read_current) == 1U);
  CHECK(advertised_to_authenticated_loopback(workspace_write_file_tool_capability, both, read_current) == std::nullopt);
  CHECK(advertised_to_authenticated_loopback(workspace_read_file_tool_capability, both, write_current) == std::nullopt);
  CHECK(advertised_to_authenticated_loopback(workspace_write_file_tool_capability, both, write_current) == 1U);

  // Each pair still agrees with itself for every input, so the tool name and the
  // authority name can never disagree about the same runtime slice.
  for (const auto& configuration : {both, surface_only, write_only, neither})
    for (const auto& readiness : {all_ready, read_current, write_current, workspace_runtime_readiness{}}) {
      CHECK(advertised_to_authenticated_loopback(workspace_write_file_tool_capability, configuration, readiness) ==
            advertised_to_authenticated_loopback(workspace_write_file_model_capability, configuration, readiness));
      CHECK(advertised_to_authenticated_loopback(workspace_read_file_tool_capability, configuration, readiness) ==
            advertised_to_authenticated_loopback(workspace_read_file_model_capability, configuration, readiness));
    }
}

// The tool keys are gated on the opt-in and `read_tool_ready_` only, and
// `read_tool_ready_` is derived from the registry schema plus the definition's
// three frozen fields — the selection schema is probed for its own key and is
// never consulted for the tool keys. Both cases above hold `selection_ready_`
// and `read_tool_ready_` in agreement, so neither isolates that. Pinning it
// here keeps the documented gate and the implemented gate from drifting apart
// in either direction. Whether selection *should* be a precondition was
// settled: it should not. The advertised meaning was narrowed in
// `protos/README.md` to what this probe actually checks, and the gate was left
// alone — a selected workspace is a per-turn condition the tool's own
// authorization resolves, not a precondition for advertising the tool.
TEST_CASE("an unqueryable selection schema does not withhold the workspace tool keys", "[daemon][workspace][capability]") {
  const workspace_capability_configuration enabled{.tools_enabled_ = true, .write_enabled_ = true};
  const workspace_runtime_readiness        selection_unready{
      .registry_ready_ = true, .selection_ready_ = false, .read_tool_ready_ = true, .write_tool_ready_ = true};

  for (const auto key : {workspace_read_file_tool_capability, workspace_read_file_model_capability})
    CHECK(advertised_to_authenticated_loopback(key, enabled, selection_unready) == 1U);
  // The selection key itself still reports its own unreadiness by absence, so
  // this is an independence property and not a hole in the selection gate.
  CHECK(advertised_to_authenticated_loopback(workspace_selection_capability, enabled, selection_unready) == std::nullopt);
  CHECK(advertised_to_authenticated_loopback(workspace_registry_capability, enabled, selection_unready) == 1U);
}

TEST_CASE("no workspace key is advertised when nothing is operational", "[daemon][workspace][capability]") {
  const workspace_capability_configuration enabled{.tools_enabled_ = true, .write_enabled_ = true};
  for (const auto key : centurion::service::workspace_capability_keys)
    CHECK(advertised_to_authenticated_loopback(key, enabled, workspace_runtime_readiness{}) == std::nullopt);
  // A capability that does not exist in this daemon is refused even when
  // everything it might depend on is ready, so no future process or Git key can
  // be advertised by accident.
  for (const auto key : {"process.build", "process.test", "process.project_script", "git.local.read"})
    CHECK(advertised_to_authenticated_loopback(key, enabled, all_ready) == std::nullopt);
}

TEST_CASE("the authorization axis admits only an authenticated caller on a same-host owner transport",
          "[daemon][workspace][capability][authorization]") {
  // The local/remote split this axis rests on. `unspecified` is the struct's
  // default, so the first assertion is also the "a composition root that names no
  // transport gets nothing" guarantee.
  CHECK_FALSE(is_local_capability_transport(capability_transport::unspecified));
  CHECK_FALSE(is_local_capability_transport(capability_transport::mutual_tls));
  CHECK(is_local_capability_transport(capability_transport::in_process));
  CHECK(is_local_capability_transport(capability_transport::loopback));
  CHECK(is_local_capability_transport(capability_transport::unix_socket));

  for (const auto& [caller, admitted] : caller_matrix) {
    for (const auto key : {workspace_read_file_tool_capability, workspace_read_file_model_capability,
                           workspace_write_file_tool_capability, workspace_write_file_model_capability})
      CHECK(authorize_workspace_capability(key, caller) == admitted);
    // The two operator-facing console keys are outside this axis entirely: they
    // govern whether an *operator* may register or select a workspace, and
    // withholding them would deny Register/Unregister/List/Show/Select on every
    // deployment that has always had them. Their per-request authorization is the
    // console-lineage check inside `workspace_service`, not this one.
    CHECK(authorize_workspace_capability(workspace_registry_capability, caller));
    CHECK(authorize_workspace_capability(workspace_selection_capability, caller));
    // The axis never invents authority for a key this daemon does not implement.
    CHECK_FALSE(authorize_workspace_capability("process.build", caller));
    CHECK_FALSE(authorize_workspace_capability("centurion.console", caller));
  }
}

TEST_CASE("an unauthorized caller withholds the workspace tool keys even when configured and operational",
          "[daemon][workspace][capability][authorization]") {
  const workspace_capability_configuration enabled{.tools_enabled_ = true, .write_enabled_ = true};
  for (const auto& [caller, admitted] : caller_matrix) {
    for (const auto key : {workspace_read_file_tool_capability, workspace_read_file_model_capability,
                           workspace_write_file_tool_capability, workspace_write_file_model_capability}) {
      // Both other axes are fully satisfied here, so the authorization axis is
      // the only thing that can decide — this is the case that fails if the
      // conjunct is dropped from `advertise_workspace_capability`.
      const auto expected = admitted ? std::optional<std::uint32_t>{1U} : std::nullopt;
      CHECK(advertise_workspace_capability(key, enabled, all_ready, caller) == expected);
    }
    // ...and the console keys keep advertising off their own operational evidence
    // for every caller, so the new axis cannot regress the operator plane.
    CHECK(advertise_workspace_capability(workspace_registry_capability, enabled, all_ready, caller) == 1U);
    CHECK(advertise_workspace_capability(workspace_selection_capability, enabled, all_ready, caller) == 1U);
  }
}

// The milestone constraint, asserted rather than argued: adding an axis may only
// ever remove keys from the advertised set. Over the complete cross product of
// keys, configurations, readiness states, and caller shapes, a key advertised to
// *some* caller is always also advertised to the fully authorized one — so no
// input exists for which the three-axis decision advertises something the
// two-axis decision (equivalently: the fully authorized caller) did not.
TEST_CASE("no caller can widen advertisement beyond what a fully authorized caller sees",
          "[daemon][workspace][capability][authorization]") {
  const workspace_runtime_readiness tool_unready{
      .registry_ready_ = true, .selection_ready_ = true, .read_tool_ready_ = false, .write_tool_ready_ = false};
  const workspace_runtime_readiness registry_only{
      .registry_ready_ = true, .selection_ready_ = false, .read_tool_ready_ = true, .write_tool_ready_ = true};
  std::size_t narrowed = 0;
  for (const auto key : centurion::service::workspace_capability_keys)
    for (const auto& configuration : {workspace_capability_configuration{.tools_enabled_ = true, .write_enabled_ = true},
                                      workspace_capability_configuration{.tools_enabled_ = true, .write_enabled_ = false},
                                      workspace_capability_configuration{.tools_enabled_ = false, .write_enabled_ = true},
                                      workspace_capability_configuration{.tools_enabled_ = false, .write_enabled_ = false}})
      for (const auto& readiness : {all_ready, tool_unready, registry_only, workspace_runtime_readiness{}}) {
        const auto authorized_ceiling = advertise_workspace_capability(key, configuration, readiness, authenticated_loopback());
        for (const auto& [caller, admitted] : caller_matrix) {
          const auto actual = advertise_workspace_capability(key, configuration, readiness, caller);
          if (actual.has_value())
            CHECK(actual == authorized_ceiling);
          else if (authorized_ceiling.has_value())
            ++narrowed;
        }
      }
  // Guard the guard: the property above is vacuous unless some combination
  // actually narrows, which is exactly the unauthorized-caller/tool-key corner.
  CHECK(narrowed > 0);
}

TEST_CASE("the composed probe evaluates readiness at most once and only when a workspace key is asked for",
          "[daemon][workspace][capability]") {
  std::size_t evaluations = 0;
  const auto  probe =
      workspace_capability_probe({.tools_enabled_ = true, .write_enabled_ = true}, authenticated_loopback(), [&evaluations] {
        ++evaluations;
        return all_ready;
      });

  // A non-workspace key never touches the store-backed evaluation.
  CHECK(probe("centurion.console.chat") == std::nullopt);
  CHECK(evaluations == 0);

  // A health call asks for all six keys and pays for exactly one evaluation.
  for (const auto key : centurion::service::workspace_capability_keys)
    CHECK(probe(key) == 1U);
  CHECK(evaluations == 1);
}

TEST_CASE("the composed probe chains to its successor and fails an unowned key closed", "[daemon][workspace][capability]") {
  const auto artifact = [](std::string_view capability) -> std::optional<std::uint32_t> {
    return capability == centurion::service::artifact_metadata_capability ? std::optional<std::uint32_t>{1U} : std::nullopt;
  };
  const auto chained =
      workspace_capability_probe({.tools_enabled_ = false}, authenticated_loopback(), [] { return all_ready; }, artifact);
  CHECK(chained(centurion::service::artifact_metadata_capability) == 1U);
  // The workspace link answers its own keys and never delegates them, so a
  // successor cannot resurrect a key the workspace policy refused.
  CHECK(chained(workspace_read_file_tool_capability) == std::nullopt);
  // Nothing in the chain owns this key, so it fails closed rather than defaulting.
  CHECK(chained("centurion.console.models_catalog") == std::nullopt);

  // An empty successor is a terminal fail-closed link, never an allow-all.
  const auto terminal = workspace_capability_probe({.tools_enabled_ = true}, authenticated_loopback(), [] { return all_ready; });
  CHECK(terminal(centurion::service::artifact_metadata_capability) == std::nullopt);

  // An absent readiness source is the fail-closed default too: a composition
  // root that supplies no evaluation advertises nothing rather than everything.
  const auto unevaluated = workspace_capability_probe({.tools_enabled_ = true}, authenticated_loopback(), {});
  CHECK(unevaluated(workspace_registry_capability) == std::nullopt);
  CHECK(unevaluated(workspace_read_file_tool_capability) == std::nullopt);

  // A default-constructed caller is the third fail-closed default: a composition
  // root that installs the probe without threading a caller advertises the
  // operator plane it always did and no model-facing tool.
  const auto uncalled = workspace_capability_probe({.tools_enabled_ = true}, {}, [] { return all_ready; });
  CHECK(uncalled(workspace_registry_capability) == 1U);
  CHECK(uncalled(workspace_selection_capability) == 1U);
  CHECK(uncalled(workspace_read_file_tool_capability) == std::nullopt);
  CHECK(uncalled(workspace_read_file_model_capability) == std::nullopt);

  // The probe owns its caller by value, so a caller buffer that dies before the
  // probe does cannot make the answer change or read freed memory.
  auto       borrowed = workspace_capability_probe({.tools_enabled_ = true}, authenticated_loopback(), [] { return all_ready; });
  const auto copied   = borrowed;
  borrowed            = {};
  CHECK(copied(workspace_read_file_tool_capability) == 1U);
}

TEST_CASE("the operational axis is evaluated against the live store", "[daemon][workspace][capability][store]") {
  SECTION("an unmigrated store makes every layer unready") {
    const temp_store target("unmigrated");
    auto             database = centurion::store::database::open({.path_ = target.database_path()});
    REQUIRE(database.has_value());
    centurion::store::workspace_repository     workspaces(*database);
    centurion::store::tool_registry_repository tools(*database);
    const auto                                 readiness = evaluate_workspace_runtime_readiness(workspaces, tools);
    CHECK_FALSE(readiness.registry_ready_);
    CHECK_FALSE(readiness.selection_ready_);
    CHECK_FALSE(readiness.read_tool_ready_);
    CHECK_FALSE(readiness.write_tool_ready_);
  }

  SECTION("a migrated store serves the registry and selection layers but advertises no tool until it is reconciled") {
    const temp_store target("migrated");
    auto             database = centurion::store::database::open({.path_ = target.database_path()});
    REQUIRE(database.has_value());
    auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
    REQUIRE(migrations.has_value());
    REQUIRE(migrations->run(*database).has_value());

    centurion::store::workspace_repository     workspaces(*database);
    centurion::store::tool_registry_repository tools(*database);
    auto                                       readiness = evaluate_workspace_runtime_readiness(workspaces, tools);
    CHECK(readiness.registry_ready_);
    CHECK(readiness.selection_ready_);
    // The compiled definition is reconciled by daemon startup, not by migration,
    // so a freshly migrated store has an executable registry and no executable
    // tool. That is the honest answer and the reason the tool key carries its own
    // evidence rather than inheriting the registry's.
    CHECK_FALSE(readiness.read_tool_ready_);
    CHECK_FALSE(readiness.write_tool_ready_);

    REQUIRE(tools.reconcile(centurion::store::compiled_workspace_read_file_definition(now())).has_value());
    readiness = evaluate_workspace_runtime_readiness(workspaces, tools);
    CHECK(readiness.read_tool_ready_);
    // Reconciling the read definition says nothing about the mutation definition,
    // which is still absent. A daemon as shipped stops exactly here: nothing
    // registers the mutation definition yet, so write is never operational and
    // therefore never advertised.
    CHECK_FALSE(readiness.write_tool_ready_);
  }
}

// The separation the whole axis exists for, driven from the store rather than from
// a hand-built readiness value. The three sections are the three reachable shapes:
// only read current, only the mutation definition current, and both current.
//
// Why this discriminates. If `write_tool_ready_` were hardwired false, or derived
// from `read_tool_ready_` by conjunction, the drift section would still pass — so
// the "both current" section is mandatory and asserts write actually advertises.
// If the two flags were collapsed into one, the drift section fails, because read
// would be withheld alongside write. Neither section is sufficient alone.
TEST_CASE("a drifted mutation definition withholds write while read keeps advertising",
          "[daemon][workspace][capability][store][mutation]") {
  const workspace_capability_configuration engaged{.tools_enabled_ = true, .write_enabled_ = true};

  const auto advertised = [&engaged](const workspace_runtime_readiness& readiness) {
    return std::array{advertised_to_authenticated_loopback(workspace_read_file_tool_capability, engaged, readiness),
                      advertised_to_authenticated_loopback(workspace_read_file_model_capability, engaged, readiness),
                      advertised_to_authenticated_loopback(workspace_write_file_tool_capability, engaged, readiness),
                      advertised_to_authenticated_loopback(workspace_write_file_model_capability, engaged, readiness)};
  };
  constexpr std::optional<std::uint32_t> present;
  constexpr auto                         one = std::optional<std::uint32_t>{1U};

  SECTION("the mutation definition drifted from the compiled digest") {
    const temp_store                           target("write-drift");
    auto                                       database = migrated_store(target.database_path());
    centurion::store::workspace_repository     workspaces(database);
    centurion::store::tool_registry_repository tools(database);
    REQUIRE(tools.reconcile(centurion::store::compiled_workspace_read_file_definition(now())).has_value());
    // Everything about the row is the compiled mutation definition's except the
    // digest, which is what a definition rebuilt by a different binary looks like.
    seed_mutation_definition(target.database_path(), drifted_digest);

    const auto readiness = evaluate_workspace_runtime_readiness(workspaces, tools);
    CHECK(readiness.read_tool_ready_);
    CHECK_FALSE(readiness.write_tool_ready_);
    CHECK(advertised(readiness) == std::array{one, one, present, present});
  }

  SECTION("the mutation definition is current and the read definition is absent") {
    const temp_store                           target("read-absent");
    auto                                       database = migrated_store(target.database_path());
    centurion::store::workspace_repository     workspaces(database);
    centurion::store::tool_registry_repository tools(database);
    seed_mutation_definition(target.database_path(), centurion::store::workspace_write_file_definition_sha256);

    // The mirror image, and the reason neither flag may be derived from the other:
    // an executable mutation definition is advertised even though the read tool this
    // daemon also compiles is not reconciled.
    const auto readiness = evaluate_workspace_runtime_readiness(workspaces, tools);
    CHECK_FALSE(readiness.read_tool_ready_);
    CHECK(readiness.write_tool_ready_);
    CHECK(advertised(readiness) == std::array{present, present, one, one});
  }

  SECTION("both definitions are current") {
    const temp_store                           target("both-current");
    auto                                       database = migrated_store(target.database_path());
    centurion::store::workspace_repository     workspaces(database);
    centurion::store::tool_registry_repository tools(database);
    REQUIRE(tools.reconcile(centurion::store::compiled_workspace_read_file_definition(now())).has_value());
    seed_mutation_definition(target.database_path(), centurion::store::workspace_write_file_definition_sha256);

    const auto readiness = evaluate_workspace_runtime_readiness(workspaces, tools);
    CHECK(readiness.read_tool_ready_);
    CHECK(readiness.write_tool_ready_);
    CHECK(advertised(readiness) == std::array{one, one, one, one});
    // ...and the configuration axis is still a separate conjunct on top of it: the
    // same fully operational store advertises no mutation key to a daemon whose
    // operator never named write.
    const workspace_capability_configuration surface_only{.tools_enabled_ = true, .write_enabled_ = false};
    CHECK(advertise_workspace_capability(workspace_write_file_tool_capability, surface_only, readiness,
                                         authenticated_loopback()) == std::nullopt);
    CHECK(advertise_workspace_capability(workspace_read_file_tool_capability, surface_only, readiness,
                                         authenticated_loopback()) == 1U);
  }
}
