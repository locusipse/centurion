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

import std;
import centurion.store;

namespace {

using centurion::service::advertise_workspace_capability;
using centurion::service::evaluate_workspace_runtime_readiness;
using centurion::service::is_workspace_capability;
using centurion::service::is_workspace_tool_capability;
using centurion::service::workspace_capability_configuration;
using centurion::service::workspace_capability_probe;
using centurion::service::workspace_read_file_model_capability;
using centurion::service::workspace_read_file_tool_capability;
using centurion::service::workspace_registry_capability;
using centurion::service::workspace_runtime_readiness;
using centurion::service::workspace_selection_capability;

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
constexpr workspace_runtime_readiness all_ready{.registry_ready_ = true, .selection_ready_ = true, .read_tool_ready_ = true};

} // namespace

TEST_CASE("the four workspace keys are recognized and the two tool keys are distinguished", "[daemon][workspace][capability]") {
  for (const auto key : {workspace_registry_capability, workspace_selection_capability, workspace_read_file_tool_capability,
                         workspace_read_file_model_capability})
    CHECK(is_workspace_capability(key));
  CHECK(is_workspace_tool_capability(workspace_read_file_tool_capability));
  CHECK(is_workspace_tool_capability(workspace_read_file_model_capability));
  CHECK_FALSE(is_workspace_tool_capability(workspace_registry_capability));
  CHECK_FALSE(is_workspace_tool_capability(workspace_selection_capability));
  // A key this unit does not own — including an artifact key and a capability
  // that does not exist yet anywhere — is never claimed.
  CHECK_FALSE(is_workspace_capability("centurion.console"));
  CHECK_FALSE(is_workspace_capability(centurion::service::artifact_upload_capability));
  CHECK_FALSE(is_workspace_capability("filesystem.workspace.write"));
  CHECK_FALSE(is_workspace_capability("process.workspace.exec"));
}

TEST_CASE("registry and selection advertise on their own operational evidence and ignore the tool opt-in",
          "[daemon][workspace][capability]") {
  // The console-plane keys carry no configuration gate: an operator may register
  // and select a workspace on a daemon that offers the model no tool at all.
  const workspace_capability_configuration disabled{.tools_enabled_ = false};
  CHECK(advertise_workspace_capability(workspace_registry_capability, disabled, all_ready) == 1U);
  CHECK(advertise_workspace_capability(workspace_selection_capability, disabled, all_ready) == 1U);

  // Each layer answers only for itself: an unqueryable selection schema does not
  // pull the registry down, and vice versa.
  const workspace_runtime_readiness registry_only{.registry_ready_ = true, .selection_ready_ = false, .read_tool_ready_ = true};
  CHECK(advertise_workspace_capability(workspace_registry_capability, disabled, registry_only) == 1U);
  CHECK(advertise_workspace_capability(workspace_selection_capability, disabled, registry_only) == std::nullopt);

  const workspace_runtime_readiness selection_only{.registry_ready_ = false, .selection_ready_ = true, .read_tool_ready_ = true};
  CHECK(advertise_workspace_capability(workspace_registry_capability, disabled, selection_only) == std::nullopt);
  CHECK(advertise_workspace_capability(workspace_selection_capability, disabled, selection_only) == 1U);
}

TEST_CASE("a workspace tool key needs both the opt-in and an operational runtime", "[daemon][workspace][capability]") {
  const workspace_capability_configuration enabled{.tools_enabled_ = true};
  const workspace_capability_configuration disabled{.tools_enabled_ = false};
  const workspace_runtime_readiness tool_unready{.registry_ready_ = true, .selection_ready_ = true, .read_tool_ready_ = false};

  for (const auto key : {workspace_read_file_tool_capability, workspace_read_file_model_capability}) {
    // Configured and operational is the only combination that advertises.
    CHECK(advertise_workspace_capability(key, enabled, all_ready) == 1U);
    // Configured but not operational stays absent rather than degrading to `0`:
    // a zero is not a dispatch rejection at the RPC gate, so a zero here would
    // admit calls the runtime cannot serve.
    CHECK(advertise_workspace_capability(key, enabled, tool_unready) == std::nullopt);
    // Operational but not configured is the default daemon: the read runtime is
    // compiled in and deliberately not offered.
    CHECK(advertise_workspace_capability(key, disabled, all_ready) == std::nullopt);
    CHECK(advertise_workspace_capability(key, disabled, tool_unready) == std::nullopt);
  }

  // The tool key and its model capability are two names for one runtime slice,
  // so they can never disagree for any input.
  for (const auto& configuration : {enabled, disabled})
    for (const auto& readiness : {all_ready, tool_unready, workspace_runtime_readiness{}})
      CHECK(advertise_workspace_capability(workspace_read_file_tool_capability, configuration, readiness) ==
            advertise_workspace_capability(workspace_read_file_model_capability, configuration, readiness));
}

// The tool keys are gated on the opt-in and `read_tool_ready_` only, and
// `read_tool_ready_` is derived from the registry schema plus the definition's
// three frozen fields — the selection schema is probed for its own key and is
// never consulted for the tool keys. Both cases above hold `selection_ready_`
// and `read_tool_ready_` in agreement, so neither isolates that. Pinning it
// here keeps the documented gate and the implemented gate from drifting apart
// in either direction. Whether selection *should* be a precondition is open
// task 5850; this case asserts today's rule, not a preference about it.
TEST_CASE("an unqueryable selection schema does not withhold the workspace tool keys", "[daemon][workspace][capability]") {
  const workspace_capability_configuration enabled{.tools_enabled_ = true};
  const workspace_runtime_readiness selection_unready{
      .registry_ready_ = true, .selection_ready_ = false, .read_tool_ready_ = true};

  for (const auto key : {workspace_read_file_tool_capability, workspace_read_file_model_capability})
    CHECK(advertise_workspace_capability(key, enabled, selection_unready) == 1U);
  // The selection key itself still reports its own unreadiness by absence, so
  // this is an independence property and not a hole in the selection gate.
  CHECK(advertise_workspace_capability(workspace_selection_capability, enabled, selection_unready) == std::nullopt);
  CHECK(advertise_workspace_capability(workspace_registry_capability, enabled, selection_unready) == 1U);
}

TEST_CASE("no workspace key is advertised when nothing is operational", "[daemon][workspace][capability]") {
  const workspace_capability_configuration enabled{.tools_enabled_ = true};
  for (const auto key : {workspace_registry_capability, workspace_selection_capability, workspace_read_file_tool_capability,
                         workspace_read_file_model_capability})
    CHECK(advertise_workspace_capability(key, enabled, workspace_runtime_readiness{}) == std::nullopt);
  // A capability that does not exist in this daemon is refused even when
  // everything it might depend on is ready, so no future mutation, process, or
  // Git key can be advertised by accident.
  for (const auto key : {"filesystem.workspace.write", "process.workspace.exec", "git.local.read"})
    CHECK(advertise_workspace_capability(key, enabled, all_ready) == std::nullopt);
}

TEST_CASE("the composed probe evaluates readiness at most once and only when a workspace key is asked for",
          "[daemon][workspace][capability]") {
  std::size_t evaluations = 0;
  const auto  probe       = workspace_capability_probe({.tools_enabled_ = true}, [&evaluations] {
    ++evaluations;
    return all_ready;
  });

  // A non-workspace key never touches the store-backed evaluation.
  CHECK(probe("centurion.console.chat") == std::nullopt);
  CHECK(evaluations == 0);

  // A health call asks for all four keys and pays for exactly one evaluation.
  CHECK(probe(workspace_registry_capability) == 1U);
  CHECK(probe(workspace_selection_capability) == 1U);
  CHECK(probe(workspace_read_file_tool_capability) == 1U);
  CHECK(probe(workspace_read_file_model_capability) == 1U);
  CHECK(evaluations == 1);
}

TEST_CASE("the composed probe chains to its successor and fails an unowned key closed", "[daemon][workspace][capability]") {
  const auto artifact = [](std::string_view capability) -> std::optional<std::uint32_t> {
    return capability == centurion::service::artifact_metadata_capability ? std::optional<std::uint32_t>{1U} : std::nullopt;
  };
  const auto chained = workspace_capability_probe({.tools_enabled_ = false}, [] { return all_ready; }, artifact);
  CHECK(chained(centurion::service::artifact_metadata_capability) == 1U);
  // The workspace link answers its own keys and never delegates them, so a
  // successor cannot resurrect a key the workspace policy refused.
  CHECK(chained(workspace_read_file_tool_capability) == std::nullopt);
  // Nothing in the chain owns this key, so it fails closed rather than defaulting.
  CHECK(chained("centurion.console.models_catalog") == std::nullopt);

  // An empty successor is a terminal fail-closed link, never an allow-all.
  const auto terminal = workspace_capability_probe({.tools_enabled_ = true}, [] { return all_ready; });
  CHECK(terminal(centurion::service::artifact_metadata_capability) == std::nullopt);

  // An absent readiness source is the fail-closed default too: a composition
  // root that supplies no evaluation advertises nothing rather than everything.
  const auto unevaluated = workspace_capability_probe({.tools_enabled_ = true}, {});
  CHECK(unevaluated(workspace_registry_capability) == std::nullopt);
  CHECK(unevaluated(workspace_read_file_tool_capability) == std::nullopt);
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

    REQUIRE(tools.reconcile(centurion::store::compiled_workspace_read_file_definition(now())).has_value());
    readiness = evaluate_workspace_runtime_readiness(workspaces, tools);
    CHECK(readiness.read_tool_ready_);
  }
}
