/**
 * @file
 * @brief Verifies durable console, health, model, workspace, and watch operations.
 *
 * The suite composes ConsoleService with its engine and repositories to exercise authorization, command routing, chat
 * admission, snapshots, reconnection, model selection, and capability publication.
 */
#include "artifact_readiness.hpp"
#include "console_engine.hpp"
#include "console_service.hpp"
#include "rpc_semantics.hpp"
#include "run_control_console_bridge.hpp"
#include "workspace_readiness.hpp"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <centurion/v1/console.pb.h>
#include <centurion/v1/run.pb.h>
#include <chrono>
#include <filesystem>
#include <format>
#include <future>
#include <google/protobuf/util/json_util.h>
#include <numeric>
#include <set>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

import centurion.store;
import centurion.daemon.model;

namespace {

// The authorization axis the loopback listener composes for an authenticated
// frame. Health cases that are about the configured or operational axes hold it
// fixed and authorized; the unauthorized emission shape has its own case.
auto loopback_caller() -> centurion::service::workspace_capability_caller {
  return {.principal_ = "centurion:loopback:token-sha256:"
                        "3f786850e387550fdab836ed7e6dc881de23001b8b7bd9b0dd8bcbbdd21fdb5b",
          .transport_ = centurion::service::capability_transport::loopback};
}

class workspace {
  std::filesystem::path _root;

public:
  explicit workspace(std::string_view name)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-console-service-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
  }
  ~workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _root / "centurion.db";
  }
};

constexpr auto now() -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'750'000'000'123));
}

auto prepare(const workspace& target) -> void {
  auto database = centurion::store::database::open({.path_ = target.database_path()});
  REQUIRE(database.has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(*database);
  REQUIRE(applied.has_value());
  centurion::store::workflow_repository workflows(*database);
  REQUIRE(centurion::store::ensure_builtin_workflow_definition(workflows, now()).has_value());
  REQUIRE(centurion::store::ensure_interactive_chat_workflow_definition(workflows, now()).has_value());
  centurion::store::model_registry_repository models(*database);
  REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(models, now()).has_value());
  auto entries = models.registry_entries(centurion::daemon::interactive_chat_registry_generation());
  REQUIRE(entries.has_value());
  auto qualified =
      centurion::daemon::qualify_model_catalog(R"json({"data":[{"id":"gpt-5.4-mini","owned_by":"openai"}]})json", *entries,
                                               {.snapshot_id_   = "01990000-0000-7000-8000-0000000050a1",
                                                .generation_id_ = "01990000-0000-7000-8000-0000000050a2",
                                                .started_at_    = now(),
                                                .completed_at_  = now()});
  REQUIRE(qualified.has_value());
  REQUIRE(models.activate_refresh(*qualified).has_value());
}

auto row_count(const workspace& target, std::string_view table) -> std::int64_t {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(target.database_path().c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement{};
  const auto    sql = std::format("SELECT count(*) FROM {}", table);
  REQUIRE(sqlite3_prepare_v2(connection, sql.c_str(), -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto result = sqlite3_column_int64(statement, 0);
  sqlite3_finalize(statement);
  sqlite3_close(connection);
  return result;
}

constexpr std::string_view alice = "principal:alice";
constexpr std::string_view bob   = "principal:bob";

TEST_CASE("checked console store factory erasure rejects an incompatible payload", "[daemon][console][store-injection]") {
  centurion::service::console_engine operations(centurion::service::database_factory_handle{std::make_shared<int>(7)},
                                                std::make_shared<centurion::service::chat_prerequisite_gate>(),
                                                centurion::service::model_refresh_operation{},
                                                centurion::service::model_refresh_authorizer{}, now);

  auto ready = operations.prompt_compilation_ready();
  REQUIRE_FALSE(ready.has_value());
  CHECK(ready.error().code() == centurion::service::console_error_code::internal);
  CHECK(ready.error().message() == "console store factory is unavailable");
}

constexpr auto chat_prerequisites = std::array{
    centurion::service::chat_prerequisite::deterministic_lua_activities,
    centurion::service::chat_prerequisite::durable_model_routing,
    centurion::service::chat_prerequisite::agent_sessions,
    centurion::service::chat_prerequisite::prompt_compilation,
    centurion::service::chat_prerequisite::model_tool_loop,
    centurion::service::chat_prerequisite::builtin_chat_workflow,
    centurion::service::chat_prerequisite::console_response_activity,
};

auto register_ready_probes(centurion::service::chat_prerequisite_gate&          gate,
                           std::optional<centurion::service::chat_prerequisite> omitted = std::nullopt) -> void {
  REQUIRE(gate.install_runtime_evidence({.profile_            = "interactive.chat.default",
                                         .routes_             = {{.qualified_generation_id_      = "generation-test",
                                                                  .qualified_route_ordinal_      = 1U,
                                                                  .registry_entry_id_            = "entry-test",
                                                                  .provider_                     = "openai",
                                                                  .model_                        = "gpt-5.4-mini",
                                                                  .endpoint_adapter_             = "openai-chat-completions-v1",
                                                                  .registry_entry_version_       = "1",
                                                                  .registry_generation_          = "centurion-interactive-chat-v1",
                                                                  .discovery_snapshot_id_        = "snapshot-test",
                                                                  .qualification_version_        = "exact-intersection-v1",
                                                                  .qualification_hash_           = std::string(64U, 'a'),
                                                                  .qualification_set_digest_     = std::string(64U, 'b'),
                                                                  .turn_routing_snapshot_id_     = std::nullopt,
                                                                  .turn_route_candidate_ordinal_ = std::nullopt}},
                                         .maximum_tool_calls_ = 8U})
              .has_value());
  for (const auto capability : chat_prerequisites) {
    if (omitted == capability)
      continue;
    REQUIRE(gate.register_probe(capability, [] -> std::expected<void, std::string> { return {}; }).has_value());
  }
}

} // namespace

TEST_CASE("conversational prerequisite gate executes every probe and fails closed across restart",
          "[daemon][console][chat][readiness]") {
  for (const auto omitted : chat_prerequisites) {
    centurion::service::chat_prerequisite_gate gate;
    register_ready_probes(gate, omitted);
    const auto report = gate.inspect();
    CHECK_FALSE(report.ready());
    CHECK(report.unavailable_summary() == centurion::service::chat_prerequisite_key(omitted));
    for (const auto& status : report.capabilities_)
      CHECK(status.ready_ == (status.capability_ != omitted));
  }

  centurion::service::chat_prerequisite_gate first_start;
  register_ready_probes(first_start);
  CHECK(first_start.inspect().ready());

  centurion::service::chat_prerequisite_gate restarted;
  CHECK_FALSE(restarted.inspect().ready());
  register_ready_probes(restarted);
  CHECK(restarted.inspect().ready());

  bool                                       live{};
  centurion::service::chat_prerequisite_gate executable;
  REQUIRE(executable
              .register_probe(centurion::service::chat_prerequisite::deterministic_lua_activities,
                              [&live]() -> std::expected<void, std::string> {
                                if (!live)
                                  return std::unexpected("runtime component stopped");
                                return {};
                              })
              .has_value());
  CHECK_FALSE(executable.inspect().capabilities_.front().ready_);
  live = true;
  CHECK(executable.inspect().capabilities_.front().ready_);
  live = false;
  CHECK_FALSE(executable.inspect().capabilities_.front().ready_);

  centurion::service::chat_prerequisite_gate throwing;
  REQUIRE(throwing
              .register_probe(centurion::service::chat_prerequisite::deterministic_lua_activities,
                              []() -> std::expected<void, std::string> { throw std::runtime_error("probe failure"); })
              .has_value());
  const auto thrown = throwing.inspect().capabilities_.front();
  CHECK_FALSE(thrown.ready_);
  CHECK(thrown.detail_ == "probe threw an exception");
}

TEST_CASE("console response activity rejects partial and intermediate model effects before persistence",
          "[daemon][console][chat][response]") {
  workspace target("partial-response-activity");
  prepare(target);
  centurion::service::console_engine engine(target.database_path(), [] { return now(); });
  for (const auto status : {"streaming", "response_partial", "tool_results_recorded", "response_ambiguous"}) {
    const auto input = std::format(
        R"json({{"agent_activity_id":"01990000-0000-7000-8000-000000005301","console_session_id":"01990000-0000-7000-8000-000000005302","model_effect":{{"content":{{"text":"not final"}},"final":false,"record_id":"01990000-0000-7000-8000-000000005303","status":"{}"}},"response_commit_key":"response:partial","run_id":"01990000-0000-7000-8000-000000005304","schema_version":1,"turn_id":"01990000-0000-7000-8000-000000005305"}})json",
        status);
    auto rejected = engine.commit_console_response_activity({
        .activity_id_       = "01990000-0000-7000-8000-000000005306",
        .run_id_            = "01990000-0000-7000-8000-000000005304",
        .agent_result_json_ = input,
        .response_entry_id_ = "01990000-0000-7000-8000-000000005307",
    });
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == centurion::service::console_error_code::failed_precondition);
  }
  CHECK(row_count(target, "console_entries") == 0);
}

TEST_CASE("console lifecycle operations authorize the transport principal without an existence oracle",
          "[daemon][console][authorization][security-gate]") {
  workspace target("authorization");
  prepare(target);
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005154");
  create.set_title("operator console");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());
  CHECK(created->session().title() == "operator console");
  CHECK(created->session().status() == ::centurion::v1::CONSOLE_SESSION_STATUS_OPEN);

  auto replayed = adapter.create(create, alice);
  REQUIRE(replayed.has_value());
  CHECK(replayed->session().id() == created->session().id());

  ::centurion::v1::GetConsoleSessionRequest get;
  get.set_console_session_id(created->session().id());
  auto owner_get = adapter.get(get, alice);
  REQUIRE(owner_get.has_value());
  CHECK(owner_get->session().id() == created->session().id());

  auto foreign_get = adapter.get(get, bob);
  REQUIRE_FALSE(foreign_get.has_value());
  CHECK(foreign_get.error().code() == centurion::service::error_code::not_found);
  CHECK(foreign_get.error().message() == "console session does not exist");

  ::centurion::v1::ListConsoleSessionsRequest list;
  auto                                        foreign_list = adapter.list(list, bob);
  REQUIRE(foreign_list.has_value());
  CHECK(foreign_list->sessions().empty());

  ::centurion::v1::CloseConsoleSessionRequest close;
  close.set_request_id("01990000-0000-7000-8000-000000005155");
  close.set_console_session_id(created->session().id());
  auto foreign_close = adapter.close(close, bob);
  REQUIRE_FALSE(foreign_close.has_value());
  CHECK(foreign_close.error().code() == centurion::service::error_code::not_found);
  CHECK(foreign_close.error().message() == foreign_get.error().message());

  auto still_open = adapter.get(get, alice);
  REQUIRE(still_open.has_value());
  CHECK(still_open->session().status() == ::centurion::v1::CONSOLE_SESSION_STATUS_OPEN);

  ::centurion::v1::SubmitConsoleInputRequest foreign_submit;
  foreign_submit.set_request_id("01990000-0000-7000-8000-000000005157");
  foreign_submit.set_console_session_id(created->session().id());
  foreign_submit.set_input("/help");
  auto denied_submit = adapter.submit(foreign_submit, bob);
  REQUIRE_FALSE(denied_submit.has_value());
  CHECK(denied_submit.error().code() == centurion::service::error_code::not_found);
  CHECK(denied_submit.error().message() == foreign_get.error().message());
  CHECK(row_count(target, "console_entries") == 0);
  CHECK(row_count(target, "workflow_runs") == 0);

  close.set_request_id("01990000-0000-7000-8000-000000005156");
  auto closed = adapter.close(close, alice);
  REQUIRE(closed.has_value());
  CHECK(closed->session().status() == ::centurion::v1::CONSOLE_SESSION_STATUS_CLOSED);
  auto close_replay = adapter.close(close, alice);
  REQUIRE(close_replay.has_value());
  CHECK(close_replay->session().closed_at().seconds() == closed->session().closed_at().seconds());
  CHECK(close_replay->session().closed_at().nanos() == closed->session().closed_at().nanos());
}

TEST_CASE("console adapter validates UUIDv7 fields, UTF-8, status enums, and page bounds", "[daemon][console][validation]") {
  workspace target("validation");
  prepare(target);
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("not-a-uuid");
  auto invalid_id = adapter.create(create, alice);
  REQUIRE_FALSE(invalid_id.has_value());
  CHECK(invalid_id.error().code() == centurion::service::error_code::invalid_argument);

  create.set_request_id("01990000-0000-7000-8000-000000005157");
  create.set_title(std::string(257, 'x'));
  auto oversized = adapter.create(create, alice);
  REQUIRE_FALSE(oversized.has_value());
  CHECK(oversized.error().code() == centurion::service::error_code::resource_exhausted);

  ::centurion::v1::ListConsoleSessionsRequest list;
  list.mutable_page()->set_page_size(101);
  auto oversized_page = adapter.list(list, alice);
  REQUIRE_FALSE(oversized_page.has_value());
  CHECK(oversized_page.error().code() == centurion::service::error_code::resource_exhausted);

  list.mutable_page()->set_page_size(1);
  list.add_statuses(::centurion::v1::CONSOLE_SESSION_STATUS_UNSPECIFIED);
  auto unspecified = adapter.list(list, alice);
  REQUIRE_FALSE(unspecified.has_value());
  CHECK(unspecified.error().code() == centurion::service::error_code::invalid_argument);
}

TEST_CASE("console list pagination is stable and health advertises versioned console capabilities",
          "[daemon][console][pagination][health]") {
  workspace target("pagination");
  prepare(target);
  centurion::service::console_engine operations(target.database_path(), now);
  // Health is asserted against the production probe chain. The console adapter
  // owns no workspace key any more: an adapter composed without the workspace
  // capability probe advertises the registry and selection keys as `0` and no
  // tool key at all, which is the fail-closed default and not what a loopback or
  // service-plane client sees. Composing the probe here keeps this case a test
  // of advertisement policy rather than of a composition the daemon never uses.
  auto probe_database =
      centurion::store::database::open(centurion::store::options{.path_ = target.database_path(), .create_ = false});
  REQUIRE(probe_database.has_value());
  centurion::store::workspace_repository     probe_workspaces(*probe_database);
  centurion::store::tool_registry_repository probe_tools(*probe_database);
  // Reconcile the compiled definition so the operational axis is *satisfied*
  // here. Without it `read_tool_ready_` is false and the tool keys would be
  // absent on the operational axis alone, over-determining the negative below
  // and leaving the configuration axis carrying no weight at this site.
  REQUIRE(probe_tools.reconcile(centurion::store::compiled_workspace_read_file_definition(now())).has_value());
  // `workspace.tools.enabled` is left at its `false` default, which is what an
  // unconfigured daemon resolves and what the two negative tool assertions below
  // depend on. The object is named so those assertions can pin *this*
  // configuration rather than the struct's default member initializer.
  const centurion::service::workspace_capability_configuration configuration{};
  const auto                                                   workspace_probe =
      centurion::service::workspace_capability_probe(configuration, loopback_caller(), [&probe_workspaces, &probe_tools] {
        return centurion::service::evaluate_workspace_runtime_readiness(probe_workspaces, probe_tools);
      });
  centurion::service::console_service adapter(operations, workspace_probe);

  for (const auto request_id : {"01990000-0000-7000-8000-000000005160", "01990000-0000-7000-8000-000000005161"}) {
    ::centurion::v1::CreateConsoleSessionRequest create;
    create.set_request_id(request_id);
    REQUIRE(adapter.create(create, alice).has_value());
  }
  ::centurion::v1::ListConsoleSessionsRequest first;
  first.mutable_page()->set_page_size(1);
  auto first_page = adapter.list(first, alice);
  REQUIRE(first_page.has_value());
  REQUIRE(first_page->sessions_size() == 1);
  REQUIRE_FALSE(first_page->page().next_page_token().empty());

  ::centurion::v1::ListConsoleSessionsRequest second;
  second.mutable_page()->set_page_size(1);
  second.mutable_page()->set_page_token(first_page->page().next_page_token());
  auto second_page = adapter.list(second, alice);
  REQUIRE(second_page.has_value());
  REQUIRE(second_page->sessions_size() == 1);
  CHECK(second_page->sessions(0).id() != first_page->sessions(0).id());
  CHECK(second_page->page().next_page_token().empty());

  const auto health = adapter.health();
  CHECK(health.status() == ::centurion::v1::HEALTH_STATUS_SERVING);
  REQUIRE(health.capabilities().contains("centurion.console"));
  CHECK(health.capabilities().at("centurion.console") == 1U);
  REQUIRE(health.capabilities().contains("centurion.console.command_catalog"));
  CHECK(health.capabilities().at("centurion.console.command_catalog") == 9U);
  CHECK(health.capabilities().at("centurion.console.models_refresh") == 0U);
  CHECK(health.capabilities().at("centurion.console.workflow_list") == 1U);
  CHECK(health.capabilities().at("centurion.console.run_query") == 1U);
  CHECK(health.capabilities().at("centurion.console.run_control") == 0U);
  CHECK(health.capabilities().at("centurion.interactions") == 0U);
  // Guaranteed presence: these two carry readiness in the value and are not
  // gated on the model-facing opt-in, because they govern operator registration
  // and selection rather than what a model may call.
  CHECK(health.capabilities().at("centurion.workspace.registry") == 1U);
  CHECK(health.capabilities().at("centurion.workspace.selection") == 1U);
  // The two tool keys are absent *because the `workspace.tools.enabled` opt-in
  // is clear in this composition* — not because the daemon has no compiled read
  // tool: the definition was reconciled above, so the operational axis is
  // satisfied and the opt-in is the only conjunct still false. The assertion is
  // on the very object handed to `workspace_capability_probe`, so it constrains
  // this composition rather than the struct's default. The enabled side is
  // pinned by "health advertises the workspace tool keys once the opt-in is set
  // and the definition is reconciled" below in this file.
  REQUIRE_FALSE(configuration.tools_enabled_);
  CHECK_FALSE(health.capabilities().contains("workspace.read_file.v1"));
  CHECK_FALSE(health.capabilities().contains("filesystem.workspace.read"));
  REQUIRE(health.capabilities().contains("centurion.console.chat"));
  CHECK(health.capabilities().at("centurion.console.chat") == 0U);
  CHECK(health.capabilities().at("centurion.agent.generalized_turns") == 0U);
  for (const auto capability : chat_prerequisites) {
    const auto key = std::string("centurion.console.chat.") + std::string(centurion::service::chat_prerequisite_key(capability));
    REQUIRE(health.capabilities().contains(key));
    CHECK(health.capabilities().at(key) == 0U);
  }

  ::centurion::v1::GetConsoleCommandCatalogRequest catalog_request;
  auto                                             catalog = adapter.command_catalog(catalog_request);
  REQUIRE(catalog.has_value());
  CHECK(catalog->catalog().version() == 9U);
  REQUIRE(catalog->catalog().commands_size() == 20);
  CHECK(catalog->catalog().commands(0).key() == "help");
  const auto refresh =
      std::ranges::find(catalog->catalog().commands(), std::string{"models.refresh"}, &::centurion::v1::ConsoleCommand::key);
  REQUIRE(refresh != catalog->catalog().commands().end());
  CHECK_FALSE(refresh->available());
  CHECK(refresh->required_capability() == "centurion.console.models_refresh");
  const auto workflow_list =
      std::ranges::find(catalog->catalog().commands(), std::string{"workflow.list"}, &::centurion::v1::ConsoleCommand::key);
  REQUIRE(workflow_list != catalog->catalog().commands().end());
  CHECK(workflow_list->available());
  CHECK(workflow_list->required_capability().empty());
  const auto run_list =
      std::ranges::find(catalog->catalog().commands(), std::string{"run.list"}, &::centurion::v1::ConsoleCommand::key);
  const auto run_show =
      std::ranges::find(catalog->catalog().commands(), std::string{"run.show"}, &::centurion::v1::ConsoleCommand::key);
  const auto run_follow =
      std::ranges::find(catalog->catalog().commands(), std::string{"run.follow"}, &::centurion::v1::ConsoleCommand::key);
  REQUIRE(run_list != catalog->catalog().commands().end());
  REQUIRE(run_show != catalog->catalog().commands().end());
  REQUIRE(run_follow != catalog->catalog().commands().end());
  CHECK(run_list->available());
  CHECK(run_show->available());
  CHECK(run_follow->available());
  CHECK(run_list->required_capability().empty());
  CHECK(run_show->required_capability().empty());
  CHECK(run_follow->required_capability().empty());

  ::centurion::v1::RefreshModelsRequest unavailable;
  unavailable.set_request_id("01990000-0000-7000-8000-000000005162");
  auto typed = adapter.refresh_models(unavailable, alice);
  REQUIRE_FALSE(typed.has_value());
  CHECK(typed.error().code() == centurion::service::error_code::unavailable);

  ::centurion::v1::SubmitConsoleInputRequest slash;
  slash.set_request_id("01990000-0000-7000-8000-000000005163");
  slash.set_console_session_id(first_page->sessions(0).id());
  slash.set_input("/models refresh");
  auto unavailable_command = adapter.submit(slash, alice);
  REQUIRE(unavailable_command.has_value());
  REQUIRE(unavailable_command->result().has_result_entry());
  CHECK(unavailable_command->result().result_entry().content().DebugString().contains("unavailable"));
}

// The companion to the default-configuration health case above: with the
// `workspace.tools.enabled` opt-in set and the compiled definition reconciled,
// the two model-facing tool keys become present at version 1. This asserts the
// emission path itself — that `health()` publishes an advertised tool key rather
// than only that the policy would advertise it. It changes no model authority:
// what a turn may call is still gated by the durable grant and frozen snapshot.
TEST_CASE("health advertises the workspace tool keys once the opt-in is set and the definition is reconciled",
          "[daemon][console][workspace][capability][health]") {
  workspace target("workspace-tool-advertised");
  prepare(target);
  auto probe_database =
      centurion::store::database::open(centurion::store::options{.path_ = target.database_path(), .create_ = false});
  REQUIRE(probe_database.has_value());
  centurion::store::workspace_repository     probe_workspaces(*probe_database);
  centurion::store::tool_registry_repository probe_tools(*probe_database);
  REQUIRE(probe_tools.reconcile(centurion::store::compiled_workspace_read_file_definition(now())).has_value());

  centurion::service::console_engine operations(target.database_path(), now);
  const auto                         probe =
      centurion::service::workspace_capability_probe({.tools_enabled_ = true}, loopback_caller(), [&probe_workspaces, &probe_tools] {
        return centurion::service::evaluate_workspace_runtime_readiness(probe_workspaces, probe_tools);
      });
  centurion::service::console_service adapter(operations, probe);

  const auto health = adapter.health();
  CHECK(health.capabilities().at("centurion.workspace.registry") == 1U);
  CHECK(health.capabilities().at("centurion.workspace.selection") == 1U);
  REQUIRE(health.capabilities().contains("workspace.read_file.v1"));
  CHECK(health.capabilities().at("workspace.read_file.v1") == 1U);
  REQUIRE(health.capabilities().contains("filesystem.workspace.read"));
  CHECK(health.capabilities().at("filesystem.workspace.read") == 1U);

  // The same daemon with the opt-in cleared advertises neither tool key, so the
  // configuration axis — not the reconciled definition — is what makes them
  // appear.
  const auto opted_out =
      centurion::service::workspace_capability_probe({.tools_enabled_ = false}, loopback_caller(), [&probe_workspaces, &probe_tools] {
        return centurion::service::evaluate_workspace_runtime_readiness(probe_workspaces, probe_tools);
      });
  centurion::service::console_service unconfigured(operations, opted_out);
  const auto                          without_opt_in = unconfigured.health();
  CHECK(without_opt_in.capabilities().at("centurion.workspace.registry") == 1U);
  CHECK_FALSE(without_opt_in.capabilities().contains("workspace.read_file.v1"));
  CHECK_FALSE(without_opt_in.capabilities().contains("filesystem.workspace.read"));

  // Task 5770: with the opt-in set and the definition reconciled — both other
  // axes satisfied, exactly as in the positive case above — a caller the
  // authorization axis refuses gets no tool key *emitted at all*. That is the
  // load-bearing shape: the dispatch gate rejects only on an absent value, so an
  // unauthorized tool key must be missing from the map rather than present as
  // `0`. The operator-facing keys are untouched, so the axis cannot deny an
  // operator the registry and selection RPCs they have always had.
  const auto unauthorized = centurion::service::workspace_capability_probe(
      {.tools_enabled_ = true},
      {.principal_ = "remote-builder", .transport_ = centurion::service::capability_transport::mutual_tls},
      [&probe_workspaces, &probe_tools] {
        return centurion::service::evaluate_workspace_runtime_readiness(probe_workspaces, probe_tools);
      });
  centurion::service::console_service remote(operations, unauthorized);
  const auto                          to_remote = remote.health();
  CHECK(to_remote.capabilities().at("centurion.workspace.registry") == 1U);
  CHECK(to_remote.capabilities().at("centurion.workspace.selection") == 1U);
  CHECK_FALSE(to_remote.capabilities().contains("workspace.read_file.v1"));
  CHECK_FALSE(to_remote.capabilities().contains("filesystem.workspace.read"));
  // Absent, not zero — asserted against the gate's own rule rather than restated.
  CHECK(remote.advertised_capability("workspace.read_file.v1") == std::nullopt);
  CHECK(remote.advertised_capability("filesystem.workspace.read") == std::nullopt);

  // The mutation keys are absent from every map above. This daemon has the read
  // surface enabled and its read definition reconciled, and it still offers no
  // write capability: `workspace.tools.write.enabled` is unset and no mutation
  // definition is registered, so both conjuncts are unmet.
  for (const auto& emitted : {health, without_opt_in, to_remote})
    for (const auto key : {"workspace.write_file.v1", "filesystem.workspace.write"})
      CHECK_FALSE(emitted.capabilities().contains(key));
}

// The emission half of the mutation axis. The readiness source is stubbed rather
// than driven from the store because what is under test here is `health()`'s
// emission loop — that an advertised mutation key is actually published, and an
// unadvertised one is absent rather than zero. Whether the store makes it ready is
// pinned in the readiness suite against real definitions.
TEST_CASE("health advertises the workspace mutation keys only when both opt-ins and the mutation runtime are engaged",
          "[daemon][console][workspace][capability][health][mutation]") {
  workspace target("workspace-mutation-advertised");
  prepare(target);
  centurion::service::console_engine operations(target.database_path(), now);

  constexpr centurion::service::workspace_runtime_readiness everything_ready{
      .registry_ready_ = true, .selection_ready_ = true, .read_tool_ready_ = true, .write_tool_ready_ = true};
  const auto emitted = [&operations](centurion::service::workspace_capability_configuration configuration,
                                     centurion::service::workspace_runtime_readiness       readiness) {
    const auto probe =
        centurion::service::workspace_capability_probe(configuration, loopback_caller(), [readiness] { return readiness; });
    centurion::service::console_service adapter(operations, probe);
    return adapter.health();
  };

  const auto engaged = emitted({.tools_enabled_ = true, .write_enabled_ = true}, everything_ready);
  REQUIRE(engaged.capabilities().contains("workspace.write_file.v1"));
  CHECK(engaged.capabilities().at("workspace.write_file.v1") == 1U);
  REQUIRE(engaged.capabilities().contains("filesystem.workspace.write"));
  CHECK(engaged.capabilities().at("filesystem.workspace.write") == 1U);
  CHECK(engaged.capabilities().at("workspace.read_file.v1") == 1U);

  // Each conjunct removed on its own removes the mutation keys and leaves the read
  // keys alone. Without the read assertions these would pass against a daemon that
  // had stopped advertising the workspace tool surface altogether.
  constexpr centurion::service::workspace_runtime_readiness write_drifted{
      .registry_ready_ = true, .selection_ready_ = true, .read_tool_ready_ = true, .write_tool_ready_ = false};
  for (const auto& withheld : {emitted({.tools_enabled_ = true, .write_enabled_ = false}, everything_ready),
                               emitted({.tools_enabled_ = true, .write_enabled_ = true}, write_drifted)}) {
    CHECK(withheld.capabilities().at("workspace.read_file.v1") == 1U);
    CHECK(withheld.capabilities().at("filesystem.workspace.read") == 1U);
    // Absent rather than `0`: a zero is not a dispatch rejection at the RPC gate,
    // so a zero here would offer a mutation surface this daemon cannot serve.
    CHECK_FALSE(withheld.capabilities().contains("workspace.write_file.v1"));
    CHECK_FALSE(withheld.capabilities().contains("filesystem.workspace.write"));
  }
}

// Task 5303: the pre-dispatch capability gate consults advertised_capability,
// which is derived from three probes (model catalog, chat readiness, command
// catalog) that each open a fresh SQLite connection. The engine must memoize
// that projection behind a short TTL so the gate does not re-query the store on
// every gated call — otherwise every mutating RPC (which runs on the serialized
// writer executor) pays a multi-open_database projection before its own work.
// Pointer identity across two calls proves the second was served from cache
// without recomputing; a new pointer after the TTL proves the bound is enforced,
// so a since-revoked capability is never advertised beyond one TTL window.
TEST_CASE("capability-gate readiness is memoized within its TTL and re-derived after it",
          "[daemon][console][capability][cache]") {
  workspace                          target("capability-cache");
  prepare(target);
  centurion::service::console_engine operations(target.database_path(), now);

  const auto first  = operations.advertised_capability_readiness();
  const auto cached = operations.advertised_capability_readiness();
  REQUIRE(first != nullptr);
  // Same instance: the cached call did not re-run the underlying probes, so it
  // opened no fresh SQLite connection for the gate.
  CHECK(cached.get() == first.get());
  // The projection carries the same facts the direct probes would, so serving the
  // gate from it does not change what is advertised.
  const auto direct = operations.effective_command_catalog();
  CHECK(first->command_catalog_.version_ == direct.version_);
  CHECK(first->models_catalog_ready_ == operations.list_models({.id_ = "capability-probe"}, {}).has_value());

  std::this_thread::sleep_for(centurion::service::console_engine::capability_readiness_ttl + std::chrono::milliseconds(50));
  const auto refreshed = operations.advertised_capability_readiness();
  // A distinct instance after the TTL: the projection was re-derived from the
  // store rather than served stale indefinitely.
  CHECK(refreshed.get() != first.get());
}

TEST_CASE("workflow list capability remains unavailable without its migrated repository",
          "[daemon][console][workflow-list][capability]") {
  workspace                           target("workflow-list-unmigrated");
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);
  const auto                          health = adapter.health();
  CHECK(health.capabilities().at("centurion.console.workflow_list") == 0U);
  ::centurion::v1::GetConsoleCommandCatalogRequest request;
  auto                                             catalog = adapter.command_catalog(request);
  REQUIRE(catalog.has_value());
  const auto command =
      std::ranges::find(catalog->catalog().commands(), std::string{"workflow.list"}, &::centurion::v1::ConsoleCommand::key);
  REQUIRE(command != catalog->catalog().commands().end());
  CHECK_FALSE(command->available());
  CHECK(command->required_capability() == "centurion.console.workflow_list");
  CHECK(health.capabilities().at("centurion.console.run_query") == 0U);
  const auto run_list =
      std::ranges::find(catalog->catalog().commands(), std::string{"run.list"}, &::centurion::v1::ConsoleCommand::key);
  const auto run_show =
      std::ranges::find(catalog->catalog().commands(), std::string{"run.show"}, &::centurion::v1::ConsoleCommand::key);
  const auto run_follow =
      std::ranges::find(catalog->catalog().commands(), std::string{"run.follow"}, &::centurion::v1::ConsoleCommand::key);
  REQUIRE(run_list != catalog->catalog().commands().end());
  REQUIRE(run_show != catalog->catalog().commands().end());
  REQUIRE(run_follow != catalog->catalog().commands().end());
  CHECK_FALSE(run_list->available());
  CHECK_FALSE(run_show->available());
  CHECK_FALSE(run_follow->available());
}

TEST_CASE("typed and catalog model refresh surfaces preserve replay conflict redaction and authorization",
          "[daemon][console][models][refresh][authorization][replay]") {
  workspace target("models-refresh");
  prepare(target);
  auto                                                  gate = std::make_shared<centurion::service::chat_prerequisite_gate>();
  std::optional<centurion::service::model_refresh_call> first_call;
  std::size_t                                           discoveries{};
  auto                                                  operation = [&](const centurion::service::model_refresh_call& call)
      -> std::expected<centurion::service::model_refresh_value, centurion::service::console_error> {
    if (first_call && (first_call->request_id_ != call.request_id_ || first_call->semantic_sha256_ != call.semantic_sha256_)) {
      return std::unexpected(centurion::service::console_error(centurion::service::console_error_code::conflict,
                                                               "request_id was already used for a different operation"));
    }
    const auto replayed = first_call.has_value();
    if (!first_call) {
      first_call = call;
      ++discoveries;
    }
    return centurion::service::model_refresh_value{.snapshot_id_             = "01990000-0000-7000-8000-0000000051f0",
                                                   .generation_id_           = "01990000-0000-7000-8000-0000000051ef",
                                                   .succeeded_               = true,
                                                   .discovered_count_        = 3,
                                                   .qualified_count_         = 2,
                                                   .unqualified_count_       = 1,
                                                   .completed_at_            = now(),
                                                   .replayed_                = replayed,
                                                   .admission_ready_         = true,
                                                   .readiness_detail_        = "qualified routes are executable",
                                                   .error_category_          = std::nullopt,
                                                   .error_detail_            = std::nullopt,
                                                   .catalog_revision_        = 42U,
                                                   .catalog_revision_source_ = "refresh_succeeded",
                                                   .availability_stale_      = false,
                                                   .readiness_state_         = "executable_generation",
                                                   .readiness_reason_        = "refresh_succeeded"};
  };
  centurion::service::console_engine operations(
      target.database_path(), gate, operation, [](std::string_view principal) { return principal == alice; }, now);
  centurion::service::console_service adapter(operations);

  const auto health = adapter.health();
  CHECK(health.capabilities().at("centurion.console.models_refresh") == 1U);
  ::centurion::v1::GetConsoleCommandCatalogRequest catalog_request;
  auto                                             catalog = adapter.command_catalog(catalog_request);
  REQUIRE(catalog.has_value());
  const auto refresh =
      std::ranges::find(catalog->catalog().commands(), std::string{"models.refresh"}, &::centurion::v1::ConsoleCommand::key);
  REQUIRE(refresh != catalog->catalog().commands().end());
  CHECK(refresh->available());
  CHECK(refresh->required_capability().empty());

  ::centurion::v1::RefreshModelsRequest typed;
  typed.set_request_id("01990000-0000-7000-8000-0000000051f1");
  auto refreshed = adapter.refresh_models(typed, alice);
  REQUIRE(refreshed.has_value());
  CHECK(refreshed->result().status() == ::centurion::v1::MODEL_REFRESH_STATUS_SUCCEEDED);
  CHECK(refreshed->result().discovered_count() == 3U);
  CHECK(refreshed->result().qualified_count() == 2U);
  CHECK(refreshed->result().unqualified_count() == 1U);
  CHECK(refreshed->result().generation_id() == "01990000-0000-7000-8000-0000000051ef");
  CHECK(refreshed->result().admission_ready());
  CHECK(refreshed->result().catalog_revision() == 42U);
  CHECK(refreshed->result().catalog_revision_source() == ::centurion::v1::MODEL_CATALOG_REVISION_SOURCE_REFRESH_SUCCEEDED);
  CHECK(refreshed->result().availability_evidence() == ::centurion::v1::MODEL_AVAILABILITY_EVIDENCE_CURRENT);
  CHECK(refreshed->result().readiness_state() == "executable_generation");
  CHECK(refreshed->result().readiness_reason() == "refresh_succeeded");
  CHECK_FALSE(refreshed->result().replayed());
  auto replayed = adapter.refresh_models(typed, alice);
  REQUIRE(replayed.has_value());
  CHECK(replayed->result().replayed());
  CHECK(replayed->result().snapshot_id() == refreshed->result().snapshot_id());
  CHECK(replayed->result().catalog_revision() == refreshed->result().catalog_revision());
  CHECK(replayed->result().catalog_revision_source() == refreshed->result().catalog_revision_source());
  CHECK(replayed->result().availability_evidence() == refreshed->result().availability_evidence());
  CHECK(replayed->result().readiness_state() == refreshed->result().readiness_state());
  CHECK(replayed->result().readiness_reason() == refreshed->result().readiness_reason());
  CHECK(discoveries == 1U);

  auto conflict = operations.refresh_models({.id_ = std::string(alice)}, typed.request_id(), std::string(64U, 'a'));
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::service::console_error_code::conflict);
  auto unauthorized = adapter.refresh_models(typed, bob);
  REQUIRE_FALSE(unauthorized.has_value());
  CHECK(unauthorized.error().code() == centurion::service::error_code::not_found);
}

TEST_CASE("models refresh command renders a stable bounded redacted result and replays its original transcript",
          "[daemon][console][models][refresh][command][redaction]") {
  workspace target("models-refresh-command");
  prepare(target);
  auto                               gate = std::make_shared<centurion::service::chat_prerequisite_gate>();
  std::size_t                        calls{};
  centurion::service::console_engine operations(
      target.database_path(), gate,
      [&](const centurion::service::model_refresh_call&) {
        ++calls;
        return std::expected<centurion::service::model_refresh_value, centurion::service::console_error>{
            centurion::service::model_refresh_value{.snapshot_id_             = "01990000-0000-7000-8000-0000000051f2",
                                                    .generation_id_           = std::nullopt,
                                                    .succeeded_               = false,
                                                    .discovered_count_        = 0,
                                                    .qualified_count_         = 0,
                                                    .unqualified_count_       = 0,
                                                    .completed_at_            = now(),
                                                    .replayed_                = calls > 1U,
                                                    .admission_ready_         = false,
                                                    .readiness_detail_        = "model discovery transport failed",
                                                    .error_category_          = "transport_failure",
                                                    .error_detail_            = "redacted provider outage",
                                                    .catalog_revision_        = 43U,
                                                    .catalog_revision_source_ = "refresh_failed",
                                                    .availability_stale_      = true,
                                                    .readiness_state_         = "refresh_failed",
                                                    .readiness_reason_        = "transport_failure"}};
      },
      [](std::string_view) { return true; }, now);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-0000000051f3");
  auto session = adapter.create(create, alice);
  REQUIRE(session.has_value());
  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01990000-0000-7000-8000-0000000051f4");
  submit.set_console_session_id(session->session().id());
  submit.set_input("/models refresh");
  auto result = adapter.submit(submit, alice);
  REQUIRE(result.has_value());
  REQUIRE(result->result().has_result_entry());
  const auto first_json = result->result().result_entry().content().DebugString();
  CHECK(first_json.contains("transport_failure"));
  CHECK(first_json.contains("redacted provider outage"));
  CHECK(first_json.contains("catalog_revision"));
  CHECK(first_json.contains("refresh_failed"));
  CHECK(first_json.contains("availability_evidence"));
  CHECK(first_json.contains("stale"));
  CHECK(first_json.contains("readiness_state"));
  CHECK(first_json.contains("readiness_reason"));
  CHECK_FALSE(first_json.contains("Bearer secret"));
  auto replay = adapter.submit(submit, alice);
  REQUIRE(replay.has_value());
  CHECK(replay->result().result_entry().content().DebugString() == first_json);
}

TEST_CASE("models commands persist renderer-neutral catalog selection and explanation transcripts",
          "[daemon][console][models][command]") {
  workspace target("models-command-catalog");
  prepare(target);
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-0000000051f5");
  auto session = adapter.create(create, alice);
  REQUIRE(session.has_value());

  const auto submit = [&](std::string_view request_id, std::string_view input) {
    ::centurion::v1::SubmitConsoleInputRequest request;
    request.set_request_id(std::string(request_id));
    request.set_console_session_id(session->session().id());
    request.set_input(std::string(input));
    auto result = adapter.submit(request, alice);
    REQUIRE(result.has_value());
    REQUIRE(result->result().has_result_entry());
    return *result;
  };

  auto        listed      = submit("01990000-0000-7000-8000-0000000051f6", "/models list");
  const auto& list_fields = listed.result().result_entry().content().fields();
  CHECK(list_fields.at("command_key").string_value() == "models.list");
  CHECK(list_fields.at("status").string_value() == "ok");
  CHECK_FALSE(list_fields.at("models").list_value().values().empty());
  CHECK(list_fields.at("snapshot").struct_value().fields().contains("catalog_revision"));

  auto        explained      = submit("01990000-0000-7000-8000-0000000051f7", "/models explain openai/gpt-5.4-mini");
  const auto& explain_fields = explained.result().result_entry().content().fields();
  CHECK(explain_fields.at("command_key").string_value() == "models.explain");
  CHECK(explain_fields.at("model").struct_value().fields().at("provider").string_value() == "openai");
  CHECK(explain_fields.at("model").struct_value().fields().at("model").string_value() == "gpt-5.4-mini");

  auto        selected  = submit("01990000-0000-7000-8000-0000000051f8", "/models select openai/gpt-5.4-mini");
  const auto& selection = selected.result().result_entry().content().fields().at("selection").struct_value().fields();
  CHECK(selection.at("mode").string_value() == "pinned");
  CHECK(selection.at("revision").number_value() == 2.0);
  CHECK(selection.at("provider").string_value() == "openai");
  CHECK(selection.at("model").string_value() == "gpt-5.4-mini");
}

TEST_CASE("typed console model selection reports exact replay without appending another revision",
          "[daemon][console][models][selection][replay]") {
  workspace target("typed-model-selection-replay");
  prepare(target);
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-0000000051f9");
  auto session = adapter.create(create, alice);
  REQUIRE(session.has_value());

  ::centurion::v1::GetConsoleModelSelectionRequest current;
  current.set_console_session_id(session->session().id());
  auto initial = adapter.current_model_selection(current, alice);
  REQUIRE(initial.has_value());
  CHECK(initial->selection().revision() == 1U);
  CHECK(initial->selection().mode() == ::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_AUTO);
  CHECK_FALSE(initial->selection().has_provider());
  CHECK_FALSE(initial->selection().has_model());

  ::centurion::v1::SelectConsoleModelRequest select;
  select.set_request_id("01990000-0000-7000-8000-0000000051fa");
  select.set_console_session_id(session->session().id());
  select.set_expected_revision(1U);
  select.set_mode(::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_PINNED);
  select.set_provider("openai");
  select.set_model("gpt-5.4-mini");

  auto selected = adapter.select_model(select, alice);
  REQUIRE(selected.has_value());
  CHECK_FALSE(selected->replayed());
  CHECK(selected->selection().revision() == 2U);
  CHECK(selected->selection().provider() == "openai");
  CHECK(selected->selection().model() == "gpt-5.4-mini");
  CHECK(row_count(target, "console_model_selections") == 2);

  auto replayed = adapter.select_model(select, alice);
  REQUIRE(replayed.has_value());
  CHECK(replayed->replayed());
  CHECK(replayed->selection().SerializeAsString() == selected->selection().SerializeAsString());
  CHECK(row_count(target, "console_model_selections") == 2);
}

TEST_CASE("each missing conversational prerequisite rejects before durable admission",
          "[daemon][console][chat][readiness][submit]") {
  workspace target("chat-prerequisites");
  prepare(target);

  for (std::size_t index = 0; index < chat_prerequisites.size(); ++index) {
    auto gate = std::make_shared<centurion::service::chat_prerequisite_gate>();
    register_ready_probes(*gate, chat_prerequisites[index]);
    centurion::service::console_engine  operations(target.database_path(), gate, now);
    centurion::service::console_service adapter(operations);

    ::centurion::v1::CreateConsoleSessionRequest create;
    create.set_request_id(std::format("01990000-0000-7000-8000-{:012x}", 0x530U + index * 2U));
    auto created = adapter.create(create, alice);
    REQUIRE(created.has_value());

    ::centurion::v1::SubmitConsoleInputRequest submit;
    submit.set_request_id(std::format("01990000-0000-7000-8000-{:012x}", 0x531U + index * 2U));
    submit.set_console_session_id(created->session().id());
    submit.set_input("hello");
    auto rejected = adapter.submit(submit, alice);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == centurion::service::error_code::unavailable);
    CHECK(rejected.error().message().find(centurion::service::chat_prerequisite_key(chat_prerequisites[index])) !=
          std::string_view::npos);
  }

  CHECK(row_count(target, "console_entries") == 0);
  CHECK(row_count(target, "console_turns") == 0);
  CHECK(row_count(target, "console_run_links") == 0);
  CHECK(row_count(target, "workflow_runs") == 0);
  CHECK(row_count(target, "rpc_requests") == static_cast<std::int64_t>(chat_prerequisites.size()));
}

TEST_CASE("all-ready test seam admits one durable conversational run", "[daemon][console][chat][readiness][health]") {
  workspace target("chat-all-ready");
  prepare(target);
  auto gate = std::make_shared<centurion::service::chat_prerequisite_gate>();
  register_ready_probes(*gate);
  centurion::service::console_engine  operations(target.database_path(), gate, now);
  centurion::service::console_service adapter(operations);

  CHECK(operations.chat_readiness().ready());
  const auto health = adapter.health();
  CHECK(health.capabilities().at("centurion.console.chat") == 1U);
  CHECK(health.capabilities().at("centurion.agent.generalized_turns") == 1U);
  CHECK(health.message().find("submission path is executable") != std::string::npos);
  for (const auto capability : chat_prerequisites) {
    const auto key = std::string("centurion.console.chat.") + std::string(centurion::service::chat_prerequisite_key(capability));
    CHECK(health.capabilities().at(key) == 1U);
  }

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-0000000053f0");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());
  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01990000-0000-7000-8000-0000000053f1");
  submit.set_console_session_id(created->session().id());
  submit.set_input("hello");
  auto       accepted        = adapter.submit(submit, alice);
  const auto admission_error = accepted.has_value() ? std::string{} : std::string(accepted.error().message());
  INFO(admission_error);
  REQUIRE(accepted.has_value());
  CHECK(accepted->result().disposition() == ::centurion::v1::CONSOLE_INPUT_DISPOSITION_CONVERSATIONAL);
  CHECK(accepted->result().has_input_entry());
  CHECK(accepted->result().input_entry().has_turn());
  REQUIRE(accepted->result().input_entry().run_links_size() == 1);
  CHECK(accepted->result().input_entry().run_links(0).run_id() == accepted->result().input_entry().turn().run_id());
  CHECK(row_count(target, "rpc_requests") == 2);
  CHECK(row_count(target, "console_entries") == 1);
  CHECK(row_count(target, "workflow_runs") == 1);
  CHECK(row_count(target, "console_turn_routing_snapshots") == 1);
  CHECK(row_count(target, "console_turn_route_candidates") == 1);
  auto database = centurion::store::database::open({.path_ = target.database_path(), .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::workflow_repository workflows(*database);
  auto                                  admitted_run = workflows.run(accepted->result().input_entry().turn().run_id());
  REQUIRE(admitted_run.has_value());
  REQUIRE(admitted_run->has_value());
  CHECK((**admitted_run).definition_id_ == centurion::store::interactive_chat_workflow_definition_id);
  CHECK((**admitted_run).policy_snapshot_json_ == centurion::store::interactive_chat_workflow_default_policy);
}

TEST_CASE("selection committed during an active turn applies only to the next admitted turn",
          "[daemon][console][chat][models][selection][active-turn][integration]") {
  workspace target("active-turn-model-selection");
  prepare(target);
  auto gate = std::make_shared<centurion::service::chat_prerequisite_gate>();
  register_ready_probes(*gate);
  centurion::service::console_engine  operations(target.database_path(), gate, now);
  centurion::service::console_service adapter(operations);

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005401");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());

  ::centurion::v1::SubmitConsoleInputRequest first;
  first.set_request_id("01990000-0000-7000-8000-000000005402");
  first.set_console_session_id(created->session().id());
  first.set_input("first turn");
  auto first_admission = adapter.submit(first, alice);
  REQUIRE(first_admission.has_value());
  REQUIRE(first_admission->result().input_entry().has_turn());
  const auto first_turn = first_admission->result().input_entry().turn();

  auto database = centurion::store::database::open({.path_ = target.database_path(), .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::model_registry_repository models(*database);
  auto                                        first_snapshot = models.turn_routing_snapshot(first_turn.id());
  REQUIRE(first_snapshot.has_value());
  REQUIRE(first_snapshot->has_value());
  CHECK((**first_snapshot).selection_revision_ == 1U);
  CHECK((**first_snapshot).selection_mode_ == centurion::store::console_model_selection_mode::automatic);

  ::centurion::v1::SelectConsoleModelRequest select;
  select.set_request_id("01990000-0000-7000-8000-000000005403");
  select.set_console_session_id(created->session().id());
  select.set_expected_revision(1U);
  select.set_mode(::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_PINNED);
  select.set_provider("openai");
  select.set_model("gpt-5.4-mini");
  auto selected = adapter.select_model(select, alice);
  REQUIRE(selected.has_value());
  CHECK(selected->selection().revision() == 2U);

  auto frozen_active = models.turn_routing_snapshot(first_turn.id());
  REQUIRE(frozen_active.has_value());
  REQUIRE(frozen_active->has_value());
  CHECK((**frozen_active).selection_revision_ == 1U);
  CHECK((**frozen_active).selection_mode_ == centurion::store::console_model_selection_mode::automatic);

  centurion::store::console_repository consoles(*database);
  const auto                           completed_at = now() + std::chrono::milliseconds(1);
  REQUIRE(consoles
              .commit_response({.turn_id_      = first_turn.id(),
                                .run_id_       = first_turn.run_id(),
                                .response_     = {.id_                 = "01990000-0000-7000-8000-000000005404",
                                                  .console_session_id_ = created->session().id(),
                                                  .kind_               = centurion::store::console_entry_kind::assistant_output,
                                                  .commit_key_         = std::format("chat-response:{}", first_turn.id()),
                                                  .content_json_       = R"json({"text":"first answer"})json",
                                                  .created_at_         = completed_at},
                                .completed_at_ = completed_at})
              .has_value());

  ::centurion::v1::SubmitConsoleInputRequest second;
  second.set_request_id("01990000-0000-7000-8000-000000005405");
  second.set_console_session_id(created->session().id());
  second.set_input("second turn");
  auto second_admission = adapter.submit(second, alice);
  REQUIRE(second_admission.has_value());
  REQUIRE(second_admission->result().input_entry().has_turn());
  auto second_snapshot = models.turn_routing_snapshot(second_admission->result().input_entry().turn().id());
  REQUIRE(second_snapshot.has_value());
  REQUIRE(second_snapshot->has_value());
  CHECK((**second_snapshot).selection_revision_ == 2U);
  CHECK((**second_snapshot).selection_mode_ == centurion::store::console_model_selection_mode::pinned);
  REQUIRE((**second_snapshot).candidates_.size() == 1U);
  CHECK((**second_snapshot).candidates_.front().provider_ == "openai");
  CHECK((**second_snapshot).candidates_.front().model_ == "gpt-5.4-mini");
}

TEST_CASE("plain console input fails capability gating without durable admission",
          "[daemon][console][submit][capability][authorization]") {
  workspace target("submit");
  prepare(target);
  centurion::service::console_engine           operations(target.database_path(), now);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005170");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());

  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01990000-0000-7000-8000-000000005171");
  submit.set_console_session_id(created->session().id());
  submit.set_input("hello console");
  auto admitted = adapter.submit(submit, alice);
  REQUIRE_FALSE(admitted.has_value());
  CHECK(admitted.error().code() == centurion::service::error_code::unavailable);

  submit.set_request_id("01990000-0000-7000-8000-000000005173");
  auto forbidden = adapter.submit(submit, bob);
  REQUIRE_FALSE(forbidden.has_value());
  CHECK(forbidden.error().code() == centurion::service::error_code::unavailable);

  auto database = centurion::store::database::open({.path_ = target.database_path(), .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::console_repository consoles(*database);
  auto                                 page = consoles.watch_page(alice, created->session().id(), 0, 10);
  REQUIRE(page.has_value());
  CHECK(page->entries_.empty());
  CHECK(row_count(target, "console_turns") == 0);
  CHECK(row_count(target, "console_run_links") == 0);
  CHECK(row_count(target, "workflow_runs") == 0);
  CHECK(row_count(target, "rpc_requests") == 1); // session creation only
}

TEST_CASE("console submission validates blank, malformed, oversized, closed, and workflow-start input",
          "[daemon][console][submit][validation][command][security-gate]") {
  workspace target("submit-validation");
  prepare(target);
  centurion::service::console_engine           operations(target.database_path(), now);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005180");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());

  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01990000-0000-7000-8000-000000005181");
  submit.set_console_session_id(created->session().id());
  submit.set_input(" \t\r\n");
  auto blank = adapter.submit(submit, alice);
  REQUIRE(blank.has_value());
  CHECK(blank->result().disposition() == ::centurion::v1::CONSOLE_INPUT_DISPOSITION_NO_OP);
  CHECK_FALSE(blank->result().has_input_entry());

  submit.set_request_id("01990000-0000-7000-8000-000000005182");
  submit.set_input("/workflow nope");
  auto malformed = adapter.submit(submit, alice);
  REQUIRE_FALSE(malformed.has_value());
  CHECK(malformed.error().code() == centurion::service::error_code::invalid_argument);

  submit.set_request_id("01990000-0000-7000-8000-000000005183");
  submit.set_input(std::string(centurion::service::console_engine::maximum_input_bytes + 1U, 'x'));
  auto oversized = adapter.submit(submit, alice);
  REQUIRE_FALSE(oversized.has_value());
  CHECK(oversized.error().code() == centurion::service::error_code::resource_exhausted);

  submit.set_request_id("01990000-0000-7000-8000-000000005187");
  submit.set_input(std::string{"\xc3\x28", 2});
  auto invalid_utf8 = adapter.submit(submit, alice);
  REQUIRE_FALSE(invalid_utf8.has_value());
  CHECK(invalid_utf8.error().code() == centurion::service::error_code::invalid_argument);
  CHECK(row_count(target, "console_entries") == 0);
  CHECK(row_count(target, "console_turns") == 0);
  CHECK(row_count(target, "console_run_links") == 0);
  CHECK(row_count(target, "workflow_runs") == 0);
  CHECK(row_count(target, "rpc_requests") == 3); // create, blank no-op, and durable malformed-command failure only

  submit.set_request_id("01990000-0000-7000-8000-000000005184");
  submit.set_input(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id));
  auto command = adapter.submit(submit, alice);
  REQUIRE(command.has_value());
  CHECK(command->result().disposition() == ::centurion::v1::CONSOLE_INPUT_DISPOSITION_COMMAND);
  REQUIRE(command->result().has_input_entry());
  REQUIRE(command->result().has_result_entry());
  CHECK(command->result().input_entry().sequence() == 1);
  CHECK(command->result().result_entry().sequence() == 2);
  REQUIRE(command->result().input_entry().run_links_size() == 1);
  CHECK(command->result().input_entry().run_links(0).relationship() ==
        ::centurion::v1::CONSOLE_RUN_RELATIONSHIP_WORKFLOW_COMMAND);
  auto replayed = adapter.submit(submit, alice);
  REQUIRE(replayed.has_value());
  CHECK(replayed->result().input_entry().id() == command->result().input_entry().id());
  CHECK(replayed->result().result_entry().id() == command->result().result_entry().id());
  CHECK(replayed->result().input_entry().run_links(0).run_id() == command->result().input_entry().run_links(0).run_id());

  ::centurion::v1::CloseConsoleSessionRequest close;
  close.set_request_id("01990000-0000-7000-8000-000000005185");
  close.set_console_session_id(created->session().id());
  REQUIRE(adapter.close(close, alice).has_value());
  submit.set_request_id("01990000-0000-7000-8000-000000005186");
  submit.set_input("new text");
  auto closed = adapter.submit(submit, alice);
  REQUIRE_FALSE(closed.has_value());
  CHECK(closed.error().code() == centurion::service::error_code::unavailable);
}

TEST_CASE("console run control authorizes selected lineage and invokes the shared typed boundary",
          "[daemon][console][command][run-control][authorization]") {
  workspace target("run-control-command");
  prepare(target);
  std::vector<centurion::service::console_run_control_call> calls;
  auto control = [&calls](const centurion::service::console_run_control_call& call)
      -> std::expected<centurion::service::console_run_control_value, centurion::service::console_error> {
    calls.push_back(call);
    const auto intent = call.action_ == centurion::service::console_run_control_action::pause    ? "pause"
                        : call.action_ == centurion::service::console_run_control_action::cancel ? "cancel"
                                                                                                 : "none";
    return centurion::service::console_run_control_value{.run_id_                  = call.run_id_,
                                                         .run_status_              = "paused",
                                                         .event_sequence_          = call.expected_event_sequence_ + 1U,
                                                         .intent_                  = intent,
                                                         .control_generation_      = 4U,
                                                         .cancellation_generation_ = 2U,
                                                         .replayed_                = false,
                                                         .achieved_state_          = true,
                                                         .quiesced_                = true};
  };
  centurion::service::console_engine operations(
      target.database_path(), std::make_shared<centurion::service::chat_prerequisite_gate>(),
      centurion::service::model_refresh_operation{}, centurion::service::model_refresh_authorizer{}, now, control);
  centurion::service::console_service adapter(operations);

  CHECK(adapter.health().capabilities().at("centurion.console.run_control") == 1U);
  ::centurion::v1::GetConsoleCommandCatalogRequest catalog_request;
  auto                                             catalog = adapter.command_catalog(catalog_request);
  REQUIRE(catalog.has_value());
  for (const auto key : {"run.pause", "run.resume", "run.cancel"}) {
    const auto command =
        std::ranges::find(catalog->catalog().commands(), std::string{key}, &::centurion::v1::ConsoleCommand::key);
    REQUIRE(command != catalog->catalog().commands().end());
    CHECK(command->available());
    CHECK(command->required_capability().empty());
  }

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005212");
  auto session = adapter.create(create, alice);
  REQUIRE(session.has_value());
  ::centurion::v1::SubmitConsoleInputRequest start;
  start.set_request_id("01990000-0000-7000-8000-000000005213");
  start.set_console_session_id(session->session().id());
  start.set_input(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id));
  auto started = adapter.submit(start, alice);
  REQUIRE(started.has_value());
  const auto run_id = started->result().input_entry().run_links(0).run_id();

  std::uint64_t suffix = 0x5214U;
  for (const auto action : {"pause", "resume", "cancel"}) {
    ::centurion::v1::SubmitConsoleInputRequest submit;
    submit.set_request_id(std::format("01990000-0000-7000-8000-{:012x}", suffix++));
    submit.set_console_session_id(session->session().id());
    submit.set_input(std::format("/run {} {}", action, run_id));
    auto result = adapter.submit(submit, alice);
    REQUIRE(result.has_value());
    const auto& fields = result->result().result_entry().content().fields();
    CHECK(fields.at("catalog_version").number_value() == 9.0);
    CHECK(fields.at("command_key").string_value() == std::format("run.{}", action));
    const auto& controlled = fields.at("control").struct_value().fields();
    CHECK(controlled.at("run_id").string_value() == run_id);
    CHECK(controlled.at("achieved_state").bool_value());
    CHECK(controlled.at("quiesced").bool_value());
  }
  REQUIRE(calls.size() == 3U);
  CHECK(calls.front().principal_ == alice);
  CHECK(calls.front().console_session_id_ == session->session().id());
  CHECK(calls.front().run_id_ == run_id);
  CHECK(calls.front().expected_event_sequence_ == 1U);
  CHECK(calls.front().request_id_.size() == 36U);
  CHECK(calls.front().request_id_[14] == '7');

  ::centurion::v1::SubmitConsoleInputRequest hidden;
  hidden.set_request_id("01990000-0000-7000-8000-000000005217");
  hidden.set_console_session_id(session->session().id());
  hidden.set_input(std::format("/run pause {}", run_id));
  auto foreign = adapter.submit(hidden, bob);
  REQUIRE_FALSE(foreign.has_value());
  CHECK(foreign.error().code() == centurion::service::error_code::not_found);
  CHECK(calls.size() == 3U);
}

TEST_CASE("console interaction commands cross the shared typed boundary with strict stable rendering",
          "[daemon][console][command][interaction]") {
  workspace target("interaction-command");
  prepare(target);
  std::vector<centurion::service::console_interaction_list_call>   list_calls;
  std::vector<centurion::service::console_interaction_answer_call> answer_calls;
  const auto interaction_id = std::string{"01990000-0000-7000-8000-000000005301"};
  auto       list           = [&list_calls, &interaction_id](const centurion::service::console_interaction_list_call& call)
      -> std::expected<centurion::service::console_interaction_page, centurion::service::console_error> {
    list_calls.push_back(call);
    return centurion::service::console_interaction_page{
        .interactions_    = {{.id_                       = interaction_id,
                              .run_id_                   = "01990000-0000-7000-8000-000000005302",
                              .interaction_version_      = 1U,
                              .type_                     = "INTERACTION_TYPE_CHOICE",
                              .status_                   = centurion::service::console_interaction_status::pending,
                              .prompt_                   = "Choose safely",
                              .options_                  = {"alpha", "beta"},
                              .response_                 = std::nullopt,
                              .requested_event_sequence_ = 4U,
                              .terminal_event_sequence_  = std::nullopt,
                              .requested_at_ms_          = 1'750'000'000'123,
                              .resolved_at_ms_           = std::nullopt,
                              .expires_at_ms_            = 1'750'000'010'123}},
        .next_page_token_ = "interaction-token"};
  };
  auto answer = [&answer_calls](const centurion::service::console_interaction_answer_call& call)
      -> std::expected<centurion::service::console_interaction_answer_value, centurion::service::console_error> {
    answer_calls.push_back(call);
    return centurion::service::console_interaction_answer_value{
        .interaction_        = {.id_                       = call.interaction_id_,
                                .run_id_                   = "01990000-0000-7000-8000-000000005302",
                                .interaction_version_      = 1U,
                                .type_                     = "INTERACTION_TYPE_CHOICE",
                                .status_                   = centurion::service::console_interaction_status::answered,
                                .prompt_                   = "Choose safely",
                                .options_                  = {"alpha", "beta"},
                                .response_                 = call.answer_,
                                .requested_event_sequence_ = 4U,
                                .terminal_event_sequence_  = 5U,
                                .requested_at_ms_          = 1'750'000'000'123,
                                .resolved_at_ms_           = 1'750'000'001'123,
                                .expires_at_ms_            = 1'750'000'010'123},
        .run_event_sequence_ = 5U,
        .run_released_       = true,
        .replayed_           = false,
        .achieved_state_     = false};
  };
  centurion::service::console_engine operations(
      target.database_path(), std::make_shared<centurion::service::chat_prerequisite_gate>(),
      centurion::service::model_refresh_operation{}, centurion::service::model_refresh_authorizer{}, now, {}, list, answer);
  centurion::service::console_service adapter(operations);
  CHECK(adapter.health().capabilities().at("centurion.interactions") == 1U);

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005303");
  auto session = adapter.create(create, alice);
  REQUIRE(session.has_value());
  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01990000-0000-7000-8000-000000005306");
  submit.set_console_session_id(session->session().id());
  submit.set_input("/interaction list unknown");
  auto invalid = adapter.submit(submit, alice);
  REQUIRE_FALSE(invalid.has_value());
  CHECK(invalid.error().code() == centurion::service::error_code::invalid_argument);
  CHECK(list_calls.empty());
  submit.set_request_id("01990000-0000-7000-8000-000000005304");
  submit.set_input("/interaction list pending page-token");
  auto listed = adapter.submit(submit, alice);
  REQUIRE(listed.has_value());
  const auto& listed_fields = listed->result().result_entry().content().fields();
  CHECK(listed_fields.at("interaction_status").string_value() == "pending");
  CHECK(listed_fields.at("pending_page_mode").string_value() == "merge");
  CHECK(listed_fields.at("next_page_token").string_value() == "interaction-token");
  REQUIRE(listed_fields.at("interactions").list_value().values_size() == 1);
  CHECK(listed_fields.at("interactions").list_value().values(0).struct_value().fields().at("prompt").string_value() ==
        "Choose safely");
  REQUIRE(list_calls.size() == 1U);
  CHECK(list_calls.front().principal_ == alice);
  CHECK(list_calls.front().page_size_ == 1U);
  CHECK(list_calls.front().page_token_ == "page-token");

  submit.set_request_id("01990000-0000-7000-8000-000000005305");
  submit.set_input(std::format("/interaction answer {} beta because safe", interaction_id));
  auto answered = adapter.submit(submit, alice);
  REQUIRE(answered.has_value());
  const auto& answered_fields = answered->result().result_entry().content().fields();
  CHECK(answered_fields.at("resolved_interaction_id").string_value() == interaction_id);
  CHECK(answered_fields.at("run_released").bool_value());
  REQUIRE(answer_calls.size() == 1U);
  CHECK(answer_calls.front().answer_ == "beta because safe");
  CHECK(answer_calls.front().request_id_.size() == 36U);
  auto replayed = adapter.submit(submit, alice);
  REQUIRE(replayed.has_value());
  CHECK(replayed->result().result_entry().id() == answered->result().result_entry().id());
  CHECK(answer_calls.size() == 1U);
}

TEST_CASE("console run control preserves stable durable service failures across retries",
          "[daemon][console][command][run-control][conflict][replay]") {
  workspace target("run-control-command-failure");
  prepare(target);
  std::vector<std::string> request_ids;
  auto                     control = [&request_ids](const centurion::service::console_run_control_call& call)
      -> std::expected<centurion::service::console_run_control_value, centurion::service::console_error> {
    request_ids.push_back(call.request_id_);
    return std::unexpected(
        centurion::service::console_error(centurion::service::console_error_code::conflict, "run event cursor has advanced"));
  };
  centurion::service::console_engine operations(
      target.database_path(), std::make_shared<centurion::service::chat_prerequisite_gate>(),
      centurion::service::model_refresh_operation{}, centurion::service::model_refresh_authorizer{}, now, control);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005218");
  auto session = adapter.create(create, alice);
  REQUIRE(session.has_value());
  ::centurion::v1::SubmitConsoleInputRequest start;
  start.set_request_id("01990000-0000-7000-8000-000000005219");
  start.set_console_session_id(session->session().id());
  start.set_input(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id));
  auto started = adapter.submit(start, alice);
  REQUIRE(started.has_value());

  ::centurion::v1::SubmitConsoleInputRequest pause;
  pause.set_request_id("01990000-0000-7000-8000-00000000521a");
  pause.set_console_session_id(session->session().id());
  pause.set_input(std::format("/run pause {}", started->result().input_entry().run_links(0).run_id()));
  auto failed = adapter.submit(pause, alice);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == centurion::service::error_code::conflict);
  CHECK(failed.error().message() == "run event cursor has advanced");
  auto replayed = adapter.submit(pause, alice);
  REQUIRE_FALSE(replayed.has_value());
  CHECK(replayed.error().code() == failed.error().code());
  CHECK(replayed.error().message() == failed.error().message());
  CHECK(request_ids.size() == 1U);
}

TEST_CASE("console pause crosses the real typed RunService boundary with idempotent worker signaling",
          "[daemon][console][command][run-control][service][integration]") {
  workspace target("run-control-typed-bridge");
  prepare(target);
  std::vector<std::pair<std::string, bool>> signals;
  auto                                      control = centurion::service::make_console_run_control_operation(
      target.database_path(), std::chrono::milliseconds{10}, {},
      [&signals](std::string_view run_id, bool stop_activities) { signals.emplace_back(run_id, stop_activities); });
  centurion::service::console_engine operations(
      target.database_path(), std::make_shared<centurion::service::chat_prerequisite_gate>(),
      centurion::service::model_refresh_operation{}, centurion::service::model_refresh_authorizer{}, now, std::move(control));
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005220");
  auto session = adapter.create(create, alice);
  REQUIRE(session.has_value());
  ::centurion::v1::SubmitConsoleInputRequest start;
  start.set_request_id("01990000-0000-7000-8000-000000005221");
  start.set_console_session_id(session->session().id());
  start.set_input(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id));
  auto started = adapter.submit(start, alice);
  REQUIRE(started.has_value());
  const auto run_id = started->result().input_entry().run_links(0).run_id();

  ::centurion::v1::SubmitConsoleInputRequest pause;
  pause.set_request_id("01990000-0000-7000-8000-000000005222");
  pause.set_console_session_id(session->session().id());
  pause.set_input(std::format("/run pause {}", run_id));
  auto paused = adapter.submit(pause, alice);
  REQUIRE(paused.has_value());
  const auto& control_fields = paused->result().result_entry().content().fields().at("control").struct_value().fields();
  CHECK(control_fields.at("intent").string_value() == "pause");
  CHECK(control_fields.at("event_sequence").number_value() == 2.0);
  CHECK_FALSE(control_fields.at("replayed").bool_value());
  REQUIRE(signals.size() == 1U);
  CHECK(signals.front().first == run_id);
  CHECK_FALSE(signals.front().second);

  auto replayed = adapter.submit(pause, alice);
  REQUIRE(replayed.has_value());
  CHECK(replayed->result().result_entry().id() == paused->result().result_entry().id());
  CHECK(signals.size() == 1U);
}

TEST_CASE("session list command persists one bounded page with a stable continuation token",
          "[daemon][console][command][session-list][pagination][bounds]") {
  workspace target("session-list-command-bounds");
  prepare(target);
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005190");
  auto target_session = adapter.create(create, alice);
  REQUIRE(target_session.has_value());

  auto database = centurion::store::database::open({.path_ = target.database_path(), .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::console_repository repository(*database);
  for (std::uint64_t index = 0; index < 101U; ++index) {
    REQUIRE(repository
                .create_session({.id_              = std::format("01990000-0000-7000-8000-{:012x}", 0x600U + index),
                                 .owner_principal_ = std::string(alice),
                                 .title_           = std::string(centurion::service::console_engine::maximum_title_bytes, 'x'),
                                 .created_at_      = now()})
                .has_value());
  }

  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01990000-0000-7000-8000-000000005191");
  submit.set_console_session_id(target_session->session().id());
  submit.set_input("/session list");
  auto result = adapter.submit(submit, alice);
  REQUIRE(result.has_value());
  REQUIRE(result->result().has_result_entry());
  const auto& content = result->result().result_entry().content();
  CHECK(content.ByteSizeLong() <= centurion::service::console_engine::maximum_entry_bytes);
  REQUIRE(content.fields().contains("sessions"));
  CHECK(content.fields().at("sessions").list_value().values_size() ==
        static_cast<int>(centurion::service::console_engine::maximum_page_size));
  REQUIRE(content.fields().contains("next_page_token"));
  CHECK(content.fields().at("next_page_token").string_value() == "100");
}

TEST_CASE("workflow list returns bounded ordered summary pages under workflow show authorization",
          "[daemon][console][command][workflow-list][pagination][authorization]") {
  workspace target("workflow-list-command");
  prepare(target);
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-0000000051a0");
  auto session = adapter.create(create, alice);
  REQUIRE(session.has_value());

  auto database = centurion::store::database::open({.path_ = target.database_path(), .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::workflow_repository workflows(*database);
  for (std::uint64_t index = 0; index < 101U; ++index) {
    REQUIRE(workflows
                .insert_definition({.id_                    = std::format("01990000-0000-7000-8000-{:012x}", 0x900U + index),
                                    .name_                  = std::format("zz.workflow.{:03}", index),
                                    .version_               = 1U,
                                    .source_                = "return workflow.complete({})",
                                    .source_sha256_         = std::string(64U, 'a'),
                                    .lua_version_           = "5.5",
                                    .engine_version_        = "lua-test",
                                    .capabilities_json_     = "{}",
                                    .default_policy_json_   = "{}",
                                    .origin_                = centurion::store::workflow_origin::file,
                                    .created_by_session_id_ = std::nullopt,
                                    .created_at_            = now()})
                .has_value());
  }

  ::centurion::v1::SubmitConsoleInputRequest first;
  first.set_request_id("01990000-0000-7000-8000-0000000051a1");
  first.set_console_session_id(session->session().id());
  first.set_input("/workflow list");
  auto first_page = adapter.submit(first, alice);
  REQUIRE(first_page.has_value());
  REQUIRE(first_page->result().has_result_entry());
  const auto& first_content = first_page->result().result_entry().content();
  REQUIRE(first_content.fields().contains("workflows"));
  const auto& first_items = first_content.fields().at("workflows").list_value().values();
  REQUIRE(first_items.size() == static_cast<int>(centurion::service::console_engine::maximum_page_size));
  REQUIRE(first_items.Get(0).struct_value().fields().contains("engine_version"));
  REQUIRE(first_items.Get(0).struct_value().fields().contains("origin"));
  CHECK_FALSE(first_items.Get(0).struct_value().fields().contains("source"));
  REQUIRE(first_content.fields().contains("next_page_token"));
  const auto token = first_content.fields().at("next_page_token").string_value();
  CHECK(token.starts_with("wf1."));

  ::centurion::v1::SubmitConsoleInputRequest second;
  second.set_request_id("01990000-0000-7000-8000-0000000051a2");
  second.set_console_session_id(session->session().id());
  second.set_input(std::format("/workflow list {}", token));
  auto second_page = adapter.submit(second, alice);
  REQUIRE(second_page.has_value());
  const auto& second_content = second_page->result().result_entry().content();
  REQUIRE(second_content.fields().at("workflows").list_value().values_size() == 5);
  CHECK(second_content.fields().at("next_page_token").kind_case() == google::protobuf::Value::kNullValue);
  const auto& second_items = second_content.fields().at("workflows").list_value().values();
  const auto  last_id      = second_items.Get(second_items.size() - 1).struct_value().fields().at("id").string_value();

  ::centurion::v1::SubmitConsoleInputRequest show;
  show.set_request_id("01990000-0000-7000-8000-0000000051a3");
  show.set_console_session_id(session->session().id());
  show.set_input(std::format("/workflow show {}", last_id));
  REQUIRE(adapter.submit(show, alice).has_value());
  show.set_request_id("01990000-0000-7000-8000-0000000051a4");
  auto foreign_show = adapter.submit(show, bob);
  REQUIRE_FALSE(foreign_show.has_value());
  CHECK(foreign_show.error().code() == centurion::service::error_code::not_found);

  ::centurion::v1::SubmitConsoleInputRequest foreign_list;
  foreign_list.set_request_id("01990000-0000-7000-8000-0000000051a5");
  foreign_list.set_console_session_id(session->session().id());
  foreign_list.set_input("/workflow list");
  auto denied = adapter.submit(foreign_list, bob);
  REQUIRE_FALSE(denied.has_value());
  CHECK(denied.error().code() == centurion::service::error_code::not_found);

  ::centurion::v1::SubmitConsoleInputRequest beyond;
  beyond.set_request_id("01990000-0000-7000-8000-0000000051a6");
  beyond.set_console_session_id(session->session().id());
  beyond.set_input(std::format("/workflow list wf1.{}", last_id));
  auto exhausted = adapter.submit(beyond, alice);
  REQUIRE_FALSE(exhausted.has_value());
  CHECK(exhausted.error().code() == centurion::service::error_code::invalid_argument);

  beyond.set_request_id("01990000-0000-7000-8000-0000000051a7");
  beyond.set_input("/workflow list malformed");
  auto malformed = adapter.submit(beyond, alice);
  REQUIRE_FALSE(malformed.has_value());
  CHECK(malformed.error().code() == centurion::service::error_code::invalid_argument);
}

TEST_CASE("workflow list returns an empty successful page for an authorized console",
          "[daemon][console][command][workflow-list][empty]") {
  workspace target("workflow-list-empty");
  auto      database = centurion::store::database::open({.path_ = target.database_path()});
  REQUIRE(database.has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  REQUIRE(migrations->run(*database).has_value());

  centurion::service::console_engine           operations(target.database_path(), now);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-0000000051b0");
  auto session = adapter.create(create, alice);
  REQUIRE(session.has_value());
  ::centurion::v1::SubmitConsoleInputRequest list;
  list.set_request_id("01990000-0000-7000-8000-0000000051b1");
  list.set_console_session_id(session->session().id());
  list.set_input("/workflow list");
  auto result = adapter.submit(list, alice);
  REQUIRE(result.has_value());
  const auto& content = result->result().result_entry().content();
  CHECK(content.fields().at("workflows").list_value().values().empty());
  CHECK(content.fields().at("next_page_token").kind_case() == google::protobuf::Value::kNullValue);
}

TEST_CASE("run list and show expose bounded safe projections only through selected-console lineage",
          "[daemon][console][command][run-query][pagination][authorization]") {
  workspace target("run-query-commands");
  prepare(target);
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-0000000051c0");
  auto selected = adapter.create(create, alice);
  REQUIRE(selected.has_value());
  create.set_request_id("01990000-0000-7000-8000-0000000051c1");
  auto other = adapter.create(create, alice);
  REQUIRE(other.has_value());

  ::centurion::v1::SubmitConsoleInputRequest empty;
  empty.set_request_id("01990000-0000-7000-8000-0000000051c2");
  empty.set_console_session_id(selected->session().id());
  empty.set_input("/run list");
  auto empty_page = adapter.submit(empty, alice);
  REQUIRE(empty_page.has_value());
  CHECK(empty_page->result().result_entry().content().fields().at("runs").list_value().values().empty());
  CHECK(empty_page->result().result_entry().content().fields().at("next_page_token").kind_case() ==
        google::protobuf::Value::kNullValue);

  std::string first_run_id;
  for (std::uint64_t index = 0; index < 101U; ++index) {
    ::centurion::v1::SubmitConsoleInputRequest start;
    start.set_request_id(std::format("01990000-0000-7000-8000-{:012x}", 0x1'000U + index));
    start.set_console_session_id(selected->session().id());
    start.set_input(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id));
    auto started = adapter.submit(start, alice);
    REQUIRE(started.has_value());
    REQUIRE(started->result().input_entry().run_links_size() == 1);
    if (index == 0U)
      first_run_id = started->result().input_entry().run_links(0).run_id();
  }

  ::centurion::v1::SubmitConsoleInputRequest list;
  list.set_request_id("01990000-0000-7000-8000-0000000051c3");
  list.set_console_session_id(selected->session().id());
  list.set_input("/run list");
  auto first_page = adapter.submit(list, alice);
  REQUIRE(first_page.has_value());
  const auto& first_content = first_page->result().result_entry().content();
  REQUIRE(first_content.fields().at("runs").list_value().values_size() ==
          static_cast<int>(centurion::service::console_engine::maximum_page_size));
  const auto& projection = first_content.fields().at("runs").list_value().values(0).struct_value().fields();
  CHECK(projection.contains("run_status"));
  CHECK(projection.contains("last_event_sequence"));
  CHECK_FALSE(projection.contains("input_json"));
  CHECK_FALSE(projection.contains("result_json"));
  CHECK_FALSE(projection.contains("error_json"));
  CHECK_FALSE(projection.contains("policy_snapshot_json"));
  const auto token = first_content.fields().at("next_page_token").string_value();
  CHECK(token.starts_with("run1."));

  list.set_request_id("01990000-0000-7000-8000-0000000051c4");
  list.set_input(std::format("/run list {}", token));
  auto second_page = adapter.submit(list, alice);
  REQUIRE(second_page.has_value());
  CHECK(second_page->result().result_entry().content().fields().at("runs").list_value().values_size() == 1);
  CHECK(second_page->result().result_entry().content().fields().at("next_page_token").kind_case() ==
        google::protobuf::Value::kNullValue);

  ::centurion::v1::SubmitConsoleInputRequest show;
  show.set_request_id("01990000-0000-7000-8000-0000000051c5");
  show.set_console_session_id(selected->session().id());
  show.set_input(std::format("/run show {}", first_run_id));
  auto shown = adapter.submit(show, alice);
  REQUIRE(shown.has_value());
  CHECK(shown->result().result_entry().content().fields().at("run").struct_value().fields().at("id").string_value() ==
        first_run_id);

  ::centurion::v1::SubmitConsoleInputRequest follow;
  follow.set_console_session_id(selected->session().id());
  follow.set_request_id("01990000-0000-7000-8000-0000000051cb");
  follow.set_input(std::format("/run follow {} 0", first_run_id));
  auto authorized_follow = adapter.submit(follow, alice);
  REQUIRE(authorized_follow.has_value());
  const auto& follow_fields = authorized_follow->result().result_entry().content().fields().at("follow").struct_value().fields();
  CHECK(follow_fields.at("run_id").string_value() == first_run_id);
  CHECK(follow_fields.at("after_sequence").string_value() == "0");
  CHECK(follow_fields.at("current_sequence").string_value() == "1");

  for (const auto& [suffix, input] : std::array{
           std::pair{std::string_view{"51cc"}, std::format("/run follow {}", first_run_id)},
           std::pair{std::string_view{"51cd"}, std::format("/run follow {} -1", first_run_id)},
           std::pair{std::string_view{"51ce"}, std::format("/run follow {} 18446744073709551616", first_run_id)},
           std::pair{std::string_view{"51cf"}, std::format("/run follow {} 2", first_run_id)},
       }) {
    follow.set_request_id(std::format("01990000-0000-7000-8000-00000000{}", suffix));
    follow.set_input(input);
    auto rejected = adapter.submit(follow, alice);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == centurion::service::error_code::invalid_argument);
  }

  ::centurion::v1::SubmitConsoleInputRequest start_other;
  start_other.set_request_id("01990000-0000-7000-8000-0000000051c6");
  start_other.set_console_session_id(other->session().id());
  start_other.set_input(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id));
  auto other_started = adapter.submit(start_other, alice);
  REQUIRE(other_started.has_value());
  const auto other_run_id = other_started->result().input_entry().run_links(0).run_id();

  show.set_request_id("01990000-0000-7000-8000-0000000051c7");
  show.set_input(std::format("/run show {}", other_run_id));
  auto hidden = adapter.submit(show, alice);
  REQUIRE_FALSE(hidden.has_value());
  CHECK(hidden.error().code() == centurion::service::error_code::not_found);
  const auto hidden_message = std::string(hidden.error().message());
  show.set_request_id("01990000-0000-7000-8000-0000000051c8");
  show.set_input("/run show 01990000-0000-7000-8000-000000009999");
  auto missing = adapter.submit(show, alice);
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == centurion::service::error_code::not_found);
  CHECK(missing.error().message() == hidden_message);

  list.set_request_id("01990000-0000-7000-8000-0000000051c9");
  list.set_input("/run list malformed");
  auto malformed = adapter.submit(list, alice);
  REQUIRE_FALSE(malformed.has_value());
  CHECK(malformed.error().code() == centurion::service::error_code::invalid_argument);
  list.set_request_id("01990000-0000-7000-8000-0000000051ca");
  list.set_input(std::format("/run list run1.{}", other_run_id));
  auto foreign_cursor = adapter.submit(list, alice);
  REQUIRE_FALSE(foreign_cursor.has_value());
  CHECK(foreign_cursor.error().code() == centurion::service::error_code::invalid_argument);
}

TEST_CASE("deterministic console failures replay after state changes and remain principal scoped",
          "[daemon][console][submit][ledger][failure][authorization]") {
  workspace target("failure-replay");
  prepare(target);
  centurion::service::console_engine           operations(target.database_path(), now);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005188");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());

  constexpr std::string_view                 missing_definition = "01990000-0000-7000-8000-000000005189";
  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01990000-0000-7000-8000-00000000518a");
  submit.set_console_session_id(created->session().id());
  submit.set_input(std::format("/workflow run {}", missing_definition));
  auto failed = adapter.submit(submit, alice);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == centurion::service::error_code::not_found);
  const auto original_message = std::string(failed.error().message());

  auto database = centurion::store::database::open({.path_ = target.database_path(), .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::workflow_repository workflows(*database);
  REQUIRE(workflows
              .insert_definition({.id_                    = std::string(missing_definition),
                                  .name_                  = "now.available",
                                  .version_               = 1,
                                  .source_                = "return input",
                                  .source_sha256_         = std::string(64, 'a'),
                                  .lua_version_           = "5.4",
                                  .engine_version_        = "lua-test",
                                  .capabilities_json_     = "[]",
                                  .default_policy_json_   = "{}",
                                  .origin_                = centurion::store::workflow_origin::file,
                                  .created_by_session_id_ = std::nullopt,
                                  .created_at_            = now()})
              .has_value());

  auto replayed = adapter.submit(submit, alice);
  REQUIRE_FALSE(replayed.has_value());
  CHECK(replayed.error().code() == centurion::service::error_code::not_found);
  CHECK(replayed.error().message() == original_message);
  CHECK(row_count(target, "workflow_runs") == 0);
  CHECK(row_count(target, "console_entries") == 0);

  auto cross_principal = adapter.submit(submit, bob);
  REQUIRE_FALSE(cross_principal.has_value());
  CHECK(cross_principal.error().code() == centurion::service::error_code::not_found);
  CHECK(row_count(target, "rpc_requests") == 3); // create plus isolated Alice/Bob failure outcomes
}

TEST_CASE("console watch replays then follows commits made while replay delivery is paused without gaps",
          "[daemon][console][watch][race][fault-matrix][recovery]") {
  using namespace std::chrono_literals;
  workspace target("watch-handoff");
  prepare(target);
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005190");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());

  auto submit_command = [&](std::string_view request_id) {
    ::centurion::v1::SubmitConsoleInputRequest submit;
    submit.set_request_id(request_id);
    submit.set_console_session_id(created->session().id());
    submit.set_input(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id));
    return adapter.submit(submit, alice);
  };
  REQUIRE(submit_command("01990000-0000-7000-8000-000000005191").has_value());

  ::centurion::v1::WatchConsoleRequest watch;
  watch.set_console_session_id(created->session().id());
  std::promise<void>         replay_paused;
  std::promise<void>         release_replay;
  auto                       release = release_replay.get_future().share();
  std::stop_source           handoff_stop;
  std::vector<std::uint64_t> sequences;
  std::vector<int>           run_link_counts;
  auto                       watcher = std::async(std::launch::async, [&] {
    return adapter.watch(
        watch, alice,
        [&](const ::centurion::v1::WatchConsoleResponse& response) {
          sequences.push_back(response.entry().sequence());
          run_link_counts.push_back(response.entry().run_links_size());
          if (response.entry().sequence() == 2U) {
            replay_paused.set_value();
            release.wait();
          }
          if (response.entry().sequence() == 4U) {
            handoff_stop.request_stop();
          }
          return true;
        },
        handoff_stop.get_token());
  });
  replay_paused.get_future().wait();
  REQUIRE(submit_command("01990000-0000-7000-8000-000000005192").has_value());
  release_replay.set_value();

  REQUIRE(watcher.wait_for(2s) == std::future_status::ready);
  auto handoff_result = watcher.get();
  REQUIRE_FALSE(handoff_result.has_value());
  CHECK(handoff_result.error().code() == centurion::service::error_code::cancelled);
  CHECK(sequences == std::vector<std::uint64_t>{1, 2, 3, 4});
  CHECK(run_link_counts == std::vector<int>{1, 0, 1, 0});

  watch.set_after_sequence(2);
  watch.set_replay_only(true);
  std::vector<std::uint64_t> resumed;
  REQUIRE(adapter
              .watch(watch, alice,
                     [&](const ::centurion::v1::WatchConsoleResponse& response) {
                       resumed.push_back(response.entry().sequence());
                       return true;
                     })
              .has_value());
  CHECK(resumed == std::vector<std::uint64_t>{3, 4});
}

TEST_CASE("console watch validates authorization and cursors and classifies slow consumers",
          "[daemon][console][watch][authorization][validation][backpressure][security-gate]") {
  workspace target("watch-validation");
  prepare(target);
  centurion::service::console_engine           operations(target.database_path(), now);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005194");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());
  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01990000-0000-7000-8000-000000005195");
  submit.set_console_session_id(created->session().id());
  submit.set_input(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id));
  REQUIRE(adapter.submit(submit, alice).has_value());

  ::centurion::v1::WatchConsoleRequest watch;
  watch.set_console_session_id(created->session().id());
  watch.set_replay_only(true);
  auto denied = adapter.watch(watch, bob, [](const auto&) { return true; });
  REQUIRE_FALSE(denied.has_value());
  CHECK(denied.error().code() == centurion::service::error_code::not_found);

  watch.set_after_sequence(3);
  auto invalid = adapter.watch(watch, alice, [](const auto&) { return true; });
  REQUIRE_FALSE(invalid.has_value());
  CHECK(invalid.error().code() == centurion::service::error_code::invalid_argument);

  watch.set_after_sequence(0);
  std::uint64_t accepted{};
  auto          slow = adapter.watch(watch, alice, [&](const auto& response) {
    if (response.entry().sequence() == 1U) {
      accepted = 1U;
      return true;
    }
    return false;
  });
  REQUIRE_FALSE(slow.has_value());
  CHECK(slow.error().code() == centurion::service::error_code::resource_exhausted);
  CHECK(slow.error().message().find("resume after_sequence=1") != std::string_view::npos);
  CHECK(accepted == 1U);
}

// Caveat 5306 asked for direct overflow coverage of the WatchConsole and
// WatchModels stream sinks, which were previously exercised only through WatchRun.
// The M4 watch migrations changed where each overflow now lives: WatchConsole and
// WatchModels were both migrated onto the bounded replay adapter (ADR-0032;
// WatchModels via the in-process catalog-revision notifier of ADR-0037), whose
// typed resource_exhausted carries the last durably delivered cursor. Neither
// durable item can trip the oversized-item (item_too_large) path the WatchRun test
// covers — console entries are capped at 128 KiB by the hydrate guard and catalog
// revisions are schema-bounded — so the reachable overflow for both is the
// consumer-refusal case, asserted here at the service boundary where it is
// deterministic. Both pin that the resume cursor names the last delivered item,
// never the rejected one, and that the stream terminates rather than continuing.
TEST_CASE("console watch resumable overflow names the last delivered entry, not the rejected one",
          "[daemon][console][watch][overflow][backpressure][security-gate]") {
  workspace target("watch-console-overflow");
  prepare(target);
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-0000000053a1");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());

  // Two `/workflow run` submissions append four transcript entries (sequences 1-4),
  // enough to accept more than one before refusing a later delivery.
  for (const auto* request_id : {"01990000-0000-7000-8000-0000000053a2", "01990000-0000-7000-8000-0000000053a3"}) {
    ::centurion::v1::SubmitConsoleInputRequest submit;
    submit.set_request_id(request_id);
    submit.set_console_session_id(created->session().id());
    submit.set_input(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id));
    REQUIRE(adapter.submit(submit, alice).has_value());
  }

  ::centurion::v1::WatchConsoleRequest watch;
  watch.set_console_session_id(created->session().id());
  watch.set_replay_only(true);
  std::vector<std::uint64_t> accepted;
  auto overflow = adapter.watch(watch, alice, [&](const ::centurion::v1::WatchConsoleResponse& response) {
    // Accept the first two transcript entries, then refuse the third. Refusing by
    // sequence (not by call count) keeps the assertion stable regardless of how
    // many entries each submission appends.
    if (response.entry().sequence() >= 3U) {
      return false;
    }
    accepted.push_back(response.entry().sequence());
    return true;
  });
  REQUIRE_FALSE(overflow.has_value());
  CHECK(overflow.error().code() == centurion::service::error_code::resource_exhausted);
  CHECK(accepted == std::vector<std::uint64_t>{1U, 2U});
  // The resume cursor is the last accepted entry (2), not the rejected one (3): a
  // reconnect must not skip entry 3, so the cursor must not be off by one.
  CHECK(overflow.error().message().find("resume after_sequence=2") != std::string_view::npos);
}

TEST_CASE("console model catalog watch resumable overflow names the last delivered revision, not the rejected one",
          "[daemon][console][watch][models][overflow][backpressure][security-gate]") {
  workspace target("watch-models-overflow");
  prepare(target);
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);

  // prepare() activates one catalog revision; append a second so the replay has
  // more than one revision and can refuse a delivery between them.
  {
    auto database = centurion::store::database::open({.path_ = target.database_path()});
    REQUIRE(database.has_value());
    centurion::store::model_registry_repository models(*database);
    REQUIRE(models
                .record_failed_refresh({.id_                = "019c0000-0000-7000-8000-0000000053b1",
                                        .source_            = centurion::store::model_discovery_source::manual,
                                        .principal_         = std::string{"watch-models-test"},
                                        .request_id_        = std::string{"019c0000-0000-7000-8000-0000000053b2"},
                                        .status_            = centurion::store::model_discovery_status::failed,
                                        .failure_class_     = "transport_failure",
                                        .catalog_digest_    = std::nullopt,
                                        .discovered_count_  = 0U,
                                        .qualified_count_   = 0U,
                                        .unqualified_count_ = 0U,
                                        .started_at_        = now(),
                                        .completed_at_      = now()})
                .has_value());
  }

  ::centurion::v1::WatchModelsRequest watch;
  watch.set_after_revision(0);
  watch.set_replay_only(true);
  std::vector<std::uint64_t> delivered;
  auto overflow = adapter.watch_models(watch, alice, [&](const ::centurion::v1::WatchModelsResponse& response) {
    delivered.push_back(response.revision().sequence());
    return delivered.size() < 2U; // accept the first revision, refuse the second
  });
  REQUIRE_FALSE(overflow.has_value());
  CHECK(overflow.error().code() == centurion::service::error_code::resource_exhausted);
  REQUIRE(delivered.size() == 2U);
  // The resume cursor names the last delivered revision, not the rejected one: the
  // poll loop must not advance its resume cursor onto the item it failed to deliver.
  CHECK(delivered[0] < delivered[1]);
  CHECK(overflow.error().message().find(std::format("resume after_revision={}", delivered[0])) != std::string_view::npos);
}

// Append one durable catalog revision (a failed refresh), returning nothing; the
// caller reads the resulting high-water separately. Mirrors how prepare() and the
// overflow test above commit revisions on a short-lived connection. prepare()
// itself commits more than one revision (a manifest reconciliation and an
// activation), so tests read the durable high-water rather than assuming a fixed
// sequence number.
namespace {
auto append_catalog_revision(const workspace& target, std::string_view snapshot_id, std::string_view request_id) -> void {
  auto database = centurion::store::database::open({.path_ = target.database_path()});
  REQUIRE(database.has_value());
  centurion::store::model_registry_repository models(*database);
  REQUIRE(models
              .record_failed_refresh({.id_                = std::string(snapshot_id),
                                      .source_            = centurion::store::model_discovery_source::manual,
                                      .principal_         = std::string{"watch-models-test"},
                                      .request_id_        = std::string(request_id),
                                      .status_            = centurion::store::model_discovery_status::failed,
                                      .failure_class_     = "transport_failure",
                                      .catalog_digest_    = std::nullopt,
                                      .discovered_count_  = 0U,
                                      .qualified_count_   = 0U,
                                      .unqualified_count_ = 0U,
                                      .started_at_        = now(),
                                      .completed_at_      = now()})
              .has_value());
}

auto current_catalog_high_water(const workspace& target) -> std::uint64_t {
  auto database = centurion::store::database::open({.path_ = target.database_path()});
  REQUIRE(database.has_value());
  centurion::store::model_registry_repository models(*database);
  auto high_water = models.latest_catalog_revision_sequence();
  REQUIRE(high_water.has_value());
  return *high_water;
}
} // namespace

TEST_CASE("console and model watches expose cursor-stable keepalives without durable mutation",
          "[daemon][console][watch][models][keepalive][cursor]") {
  using namespace std::chrono_literals;
  workspace target("watch-keepalives");
  prepare(target);
  centurion::service::console_engine           operations(target.database_path(), now);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-0000000053e1");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());
  {
    auto database = centurion::store::database::open({.path_ = target.database_path(), .create_ = false});
    REQUIRE(database.has_value());
    centurion::store::console_repository repository(*database);
    auto entry = repository.append_entry(alice, {.id_                 = "01990000-0000-7000-8000-0000000053e2",
                                                 .console_session_id_ = created->session().id(),
                                                 .kind_               = centurion::store::console_entry_kind::daemon_notice,
                                                 .commit_key_         = std::string{"keepalive-tail"},
                                                 .content_json_       = R"json({"message":"tail"})json",
                                                 .created_at_         = now() + 1ms});
    REQUIRE(entry.has_value());
    REQUIRE(entry->sequence_ == 1U);
  }
  const auto                           model_cursor           = current_catalog_high_water(target);
  const auto                           console_entries_before = row_count(target, "console_entries");
  const auto                           model_revisions_before = row_count(target, "model_catalog_revisions");
  std::stop_source                     console_stop;
  std::stop_source                     model_stop;
  bool                                 console_keepalive  = false;
  bool                                 model_keepalive    = false;
  bool                                 console_unexpected = false;
  bool                                 model_unexpected   = false;
  ::centurion::v1::WatchConsoleRequest console_watch;
  console_watch.set_console_session_id(created->session().id());
  console_watch.set_after_sequence(1U);
  console_watch.set_include_keepalives(true);
  auto                                console_future = std::async(std::launch::async, [&] {
    return adapter.watch(
        console_watch, alice,
        [&](const ::centurion::v1::WatchConsoleResponse& response) {
          console_unexpected = response.has_entry();
          console_keepalive  = response.has_keepalive() && response.keepalive().last_sequence() == 1U;
          console_stop.request_stop();
          return true;
        },
        console_stop.get_token());
  });
  ::centurion::v1::WatchModelsRequest model_watch;
  model_watch.set_after_revision(model_cursor);
  model_watch.set_include_keepalives(true);
  auto model_future = std::async(std::launch::async, [&] {
    return adapter.watch_models(
        model_watch, alice,
        [&](const ::centurion::v1::WatchModelsResponse& response) {
          model_unexpected = response.has_revision();
          model_keepalive  = response.has_keepalive() && response.keepalive().last_sequence() == model_cursor;
          model_stop.request_stop();
          return true;
        },
        model_stop.get_token());
  });
  REQUIRE(console_future.wait_for(20s) == std::future_status::ready);
  REQUIRE(model_future.wait_for(2s) == std::future_status::ready);
  auto console_result = console_future.get();
  auto model_result   = model_future.get();
  REQUIRE_FALSE(console_result.has_value());
  REQUIRE_FALSE(model_result.has_value());
  CHECK(console_result.error().code() == centurion::service::error_code::cancelled);
  CHECK(model_result.error().code() == centurion::service::error_code::cancelled);
  CHECK(console_keepalive);
  CHECK(model_keepalive);
  CHECK_FALSE(console_unexpected);
  CHECK_FALSE(model_unexpected);
  CHECK(row_count(target, "console_entries") == console_entries_before);
  CHECK(row_count(target, "model_catalog_revisions") == model_revisions_before);
}

// The completion_source is the open-ended live case (terminal_source is always
// false; completion_source returns true only for a replay-only caller). This pins
// that a replay-only resume at or past a cursor drains exactly the tail after that
// cursor and returns promptly — proving completion_source closes a drained
// replay-only stream instead of idling to the ten-year follow horizon.
TEST_CASE("model catalog watch resumes at or past a cursor and completes without a deadline hang",
          "[daemon][console][watch][models][resume][recovery]") {
  using namespace std::chrono_literals;
  workspace target("watch-models-resume");
  prepare(target);
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);

  const auto tail = current_catalog_high_water(target); // prepare() commits more than one revision.
  append_catalog_revision(target, "019c0000-0000-7000-8000-0000000053c1", "019c0000-0000-7000-8000-0000000053c2");
  REQUIRE(current_catalog_high_water(target) == tail + 1U);

  // Resume strictly after the pre-append tail: the replay-only stream delivers
  // exactly the one appended revision and returns success, and it must not hang
  // waiting for a further revision that will never commit.
  ::centurion::v1::WatchModelsRequest resume;
  resume.set_after_revision(tail);
  resume.set_replay_only(true);
  std::vector<std::uint64_t> resumed;
  auto                       resumed_watch = std::async(std::launch::async, [&] {
    return adapter.watch_models(resume, alice, [&](const ::centurion::v1::WatchModelsResponse& response) {
      resumed.push_back(response.revision().sequence());
      return true;
    });
  });
  REQUIRE(resumed_watch.wait_for(2s) == std::future_status::ready);
  REQUIRE(resumed_watch.get().has_value());
  CHECK(resumed == std::vector<std::uint64_t>{tail + 1U});

  // Resume at the durable tail: nothing remains, and completion_source closes the
  // drained replay-only stream promptly rather than idling to the horizon.
  ::centurion::v1::WatchModelsRequest at_tail;
  at_tail.set_after_revision(tail + 1U);
  at_tail.set_replay_only(true);
  std::vector<std::uint64_t> none;
  auto                       drained = std::async(std::launch::async, [&] {
    return adapter.watch_models(at_tail, alice, [&](const ::centurion::v1::WatchModelsResponse& response) {
      none.push_back(response.revision().sequence());
      return true;
    });
  });
  REQUIRE(drained.wait_for(2s) == std::future_status::ready);
  REQUIRE(drained.get().has_value());
  CHECK(none.empty());
}

// A live (non-replay-only) follow delivers a revision committed after the initial
// replay drained, driven by the in-process catalog-revision notifier
// (ADR-0037): publish_catalog_revision is exactly what the composition root's
// refresh-worker commit hook calls. This proves live follow is hint-driven rather
// than the retired 100 ms poll, and that a committed revision is not lost or
// reordered across the replay-to-live hand-off.
TEST_CASE("model catalog watch delivers a committed revision live via the in-process notifier",
          "[daemon][console][watch][models][live][race][recovery]") {
  using namespace std::chrono_literals;
  workspace target("watch-models-live");
  prepare(target);
  centurion::service::console_engine  operations(target.database_path(), now);
  centurion::service::console_service adapter(operations);

  const auto tail = current_catalog_high_water(target); // Durable tail replayed before the live follow.
  const auto live = tail + 1U;                           // The revision committed after replay drains.

  ::centurion::v1::WatchModelsRequest watch;
  watch.set_after_revision(0);
  watch.set_replay_only(false);

  std::promise<void>         tail_replayed;
  std::promise<void>         live_delivered;
  std::stop_source           follow_stop;
  std::vector<std::uint64_t> sequences;
  auto                       follower = std::async(std::launch::async, [&] {
    return adapter.watch_models(
        watch, alice,
        [&](const ::centurion::v1::WatchModelsResponse& response) {
          sequences.push_back(response.revision().sequence());
          if (response.revision().sequence() == tail) {
            tail_replayed.set_value(); // Durable tail drained; now follow live.
          }
          if (response.revision().sequence() == live) {
            live_delivered.set_value();
            follow_stop.request_stop();
          }
          return true;
        },
        follow_stop.get_token());
  });

  // Let the follower drain the durable tail and begin waiting on hints before a
  // new revision commits, so the delivery under test crosses the replay-to-live
  // hand-off rather than arriving during replay.
  REQUIRE(tail_replayed.get_future().wait_for(2s) == std::future_status::ready);

  append_catalog_revision(target, "019c0000-0000-7000-8000-0000000053d1", "019c0000-0000-7000-8000-0000000053d2");
  operations.publish_catalog_revision(live); // The refresh-worker commit hook's role, driven directly here.

  REQUIRE(live_delivered.get_future().wait_for(2s) == std::future_status::ready);
  REQUIRE(follower.wait_for(2s) == std::future_status::ready);
  auto followed = follower.get();
  REQUIRE_FALSE(followed.has_value());
  CHECK(followed.error().code() == centurion::service::error_code::cancelled);

  std::vector<std::uint64_t> expected(live);
  std::iota(expected.begin(), expected.end(), std::uint64_t{1});
  CHECK(sequences == expected); // Contiguous 1..tail replayed, then the live revision.
}

TEST_CASE("console watch cancellation ends attachments while session close leaves linked-work following possible",
          "[daemon][console][watch][cancel][close]") {
  using namespace std::chrono_literals;
  workspace target("watch-cancel-close");
  prepare(target);
  centurion::service::console_engine           operations(target.database_path(), now);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005196");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());
  ::centurion::v1::WatchConsoleRequest watch;
  watch.set_console_session_id(created->session().id());

  std::stop_source cancellation;
  auto             cancelled = std::async(std::launch::async, [&] {
    return adapter.watch(watch, alice, [](const auto&) { return true; }, cancellation.get_token());
  });
  std::this_thread::sleep_for(10ms);
  cancellation.request_stop();
  REQUIRE(cancelled.wait_for(2s) == std::future_status::ready);
  auto cancelled_result = cancelled.get();
  REQUIRE_FALSE(cancelled_result.has_value());
  CHECK(cancelled_result.error().code() == centurion::service::error_code::cancelled);

  std::stop_source close_cancellation;
  auto             closed_watch = std::async(std::launch::async, [&] {
    return adapter.watch(watch, alice, [](const auto&) { return true; }, close_cancellation.get_token());
  });
  std::this_thread::sleep_for(10ms);
  ::centurion::v1::CloseConsoleSessionRequest close;
  close.set_request_id("01990000-0000-7000-8000-000000005197");
  close.set_console_session_id(created->session().id());
  REQUIRE(adapter.close(close, alice).has_value());
  CHECK(closed_watch.wait_for(20ms) == std::future_status::timeout);
  close_cancellation.request_stop();
  REQUIRE(closed_watch.wait_for(2s) == std::future_status::ready);
  auto closed_result = closed_watch.get();
  REQUIRE_FALSE(closed_result.has_value());
  CHECK(closed_result.error().code() == centurion::service::error_code::cancelled);
}

TEST_CASE("console watch enforces a fixed active-consumer bound", "[daemon][console][watch][capacity][security-gate]") {
  using namespace std::chrono_literals;
  workspace target("watch-capacity");
  prepare(target);
  centurion::service::console_engine           operations(target.database_path(), now);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005200");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());
  ::centurion::v1::WatchConsoleRequest watch;
  watch.set_console_session_id(created->session().id());

  std::stop_source first_stop;
  std::stop_source second_stop;
  auto first  = std::async(std::launch::async,
                           [&] { return adapter.watch(watch, alice, [](const auto&) { return true; }, first_stop.get_token()); });
  auto second = std::async(
      std::launch::async, [&] { return adapter.watch(watch, alice, [](const auto&) { return true; }, second_stop.get_token()); });
  std::this_thread::sleep_for(20ms);

  std::stop_source already_cancelled;
  already_cancelled.request_stop();
  auto saturated = adapter.watch(watch, alice, [](const auto&) { return true; }, already_cancelled.get_token());
  REQUIRE_FALSE(saturated.has_value());
  CHECK(saturated.error().code() == centurion::service::error_code::resource_exhausted);

  first_stop.request_stop();
  second_stop.request_stop();
  REQUIRE(first.wait_for(2s) == std::future_status::ready);
  REQUIRE(second.wait_for(2s) == std::future_status::ready);
  CHECK(first.get().error().code() == centurion::service::error_code::cancelled);
  CHECK(second.get().error().code() == centurion::service::error_code::cancelled);
}

TEST_CASE("console watch periodically rechecks durable sequence when a commit has no in-process hint",
          "[daemon][console][watch][durable-recheck]") {
  using namespace std::chrono_literals;
  workspace target("watch-durable-recheck");
  prepare(target);
  centurion::service::console_engine           operations(target.database_path(), now);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005201");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());
  ::centurion::v1::WatchConsoleRequest watch;
  watch.set_console_session_id(created->session().id());

  std::stop_source stop;
  std::uint64_t    delivered{};
  auto             watcher = std::async(std::launch::async, [&] {
    return adapter.watch(
        watch, alice,
        [&](const auto& response) {
          delivered = response.entry().sequence();
          stop.request_stop();
          return true;
        },
        stop.get_token());
  });
  std::this_thread::sleep_for(20ms);

  auto database = centurion::store::database::open({.path_ = target.database_path(), .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::console_repository repository(*database);
  auto committed = repository.append_entry(alice, {.id_                 = "01990000-0000-7000-8000-000000005202",
                                                   .console_session_id_ = created->session().id(),
                                                   .kind_               = centurion::store::console_entry_kind::daemon_notice,
                                                   .commit_key_         = std::string{"durable-recheck"},
                                                   .content_json_       = R"json({"message":"committed"})json",
                                                   .created_at_         = now() + 1ms});
  REQUIRE(committed.has_value());
  REQUIRE(watcher.wait_for(2s) == std::future_status::ready);
  auto result = watcher.get();
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == centurion::service::error_code::cancelled);
  CHECK(delivered == 1U);
}

TEST_CASE("console watch resumes at the durable tail without idling to its horizon",
          "[daemon][console][watch][resume][terminal]") {
  using namespace std::chrono_literals;
  workspace target("watch-resume-tail");
  prepare(target);
  centurion::service::console_engine           operations(target.database_path(), now);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005220");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());

  // Commit one entry so the session has a durable tail at sequence 1.
  auto database = centurion::store::database::open({.path_ = target.database_path(), .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::console_repository repository(*database);
  auto committed = repository.append_entry(alice, {.id_                 = "01990000-0000-7000-8000-000000005221",
                                                   .console_session_id_ = created->session().id(),
                                                   .kind_               = centurion::store::console_entry_kind::daemon_notice,
                                                   .commit_key_         = std::string{"resume-tail"},
                                                   .content_json_       = R"json({"message":"tail"})json",
                                                   .created_at_         = now() + 1ms});
  REQUIRE(committed.has_value());
  REQUIRE(committed->sequence_ == 1U);

  // A replay-only watch resumed exactly at the durable tail has nothing left to
  // deliver. It must complete promptly through the completion projection rather
  // than idle to the stream horizon, so a bounded wait proves there is no hang.
  ::centurion::v1::WatchConsoleRequest watch;
  watch.set_console_session_id(created->session().id());
  watch.set_after_sequence(1);
  watch.set_replay_only(true);
  std::vector<std::uint64_t> resumed;
  auto                       at_tail = std::async(std::launch::async, [&] {
    return adapter.watch(watch, alice, [&](const ::centurion::v1::WatchConsoleResponse& response) {
      resumed.push_back(response.entry().sequence());
      return true;
    });
  });
  REQUIRE(at_tail.wait_for(2s) == std::future_status::ready);
  REQUIRE(at_tail.get().has_value());
  CHECK(resumed.empty());

  // Following live from the tail also delivers a later commit without a gap and
  // ends only on cancellation, confirming the resume cursor is honored past the
  // tail as well.
  watch.set_replay_only(false);
  std::stop_source           follow_stop;
  std::vector<std::uint64_t> followed;
  auto                       follower = std::async(std::launch::async, [&] {
    return adapter.watch(
        watch, alice,
        [&](const ::centurion::v1::WatchConsoleResponse& response) {
          followed.push_back(response.entry().sequence());
          follow_stop.request_stop();
          return true;
        },
        follow_stop.get_token());
  });
  std::this_thread::sleep_for(20ms);
  auto second = repository.append_entry(alice, {.id_                 = "01990000-0000-7000-8000-000000005222",
                                                .console_session_id_ = created->session().id(),
                                                .kind_               = centurion::store::console_entry_kind::daemon_notice,
                                                .commit_key_         = std::string{"resume-tail-follow"},
                                                .content_json_       = R"json({"message":"second"})json",
                                                .created_at_         = now() + 2ms});
  REQUIRE(second.has_value());
  REQUIRE(follower.wait_for(2s) == std::future_status::ready);
  auto follow_result = follower.get();
  REQUIRE_FALSE(follow_result.has_value());
  CHECK(follow_result.error().code() == centurion::service::error_code::cancelled);
  CHECK(followed == std::vector<std::uint64_t>{2});
}

TEST_CASE("console replay hydrates complete turn and run lineage after reconnect",
          "[daemon][console][watch][reconnect][lineage]") {
  workspace target("watch-lineage");
  prepare(target);
  centurion::service::console_engine           operations(target.database_path(), now);
  centurion::service::console_service          adapter(operations);
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005210");
  auto created = adapter.create(create, alice);
  REQUIRE(created.has_value());

  auto database = centurion::store::database::open({.path_ = target.database_path(), .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::console_repository consoles(*database);
  const auto                           admitted =
      consoles.admit_turn({.principal_                  = std::string(alice),
                           .input_entry_                = {.id_                 = "01990000-0000-7000-8000-000000005211",
                                                           .console_session_id_ = created->session().id(),
                                                           .kind_               = centurion::store::console_entry_kind::user_input,
                                                           .commit_key_         = std::nullopt,
                                                           .content_json_       = R"json({"text":"hello"})json",
                                                           .created_at_         = now()},
                           .turn_id_                    = "01990000-0000-7000-8000-000000005212",
                           .response_commit_key_        = "response:lineage",
                           .terminal_notice_commit_key_ = "notice:lineage",
                           .run_ = {.id_                    = "01990000-0000-7000-8000-000000005213",
                                    .definition_id_         = std::string(centurion::store::builtin_workflow_definition_id),
                                    .parent_run_id_         = std::nullopt,
                                    .root_run_id_           = std::nullopt,
                                    .continued_from_run_id_ = std::nullopt,
                                    .history_generation_    = 0,
                                    .parent_command_key_    = std::nullopt,
                                    .input_json_            = "{}",
                                    .policy_snapshot_json_  = "{}",
                                    .budget_snapshot_json_  = "{}",
                                    .auto_resume_           = true,
                                    .event_id_              = "01990000-0000-7000-8000-000000005214",
                                    .correlation_id_        = "01990000-0000-7000-8000-000000005213",
                                    .started_payload_json_  = "{}",
                                    .created_at_            = now()}},
                          {.principal_      = std::string(alice),
                           .request_id_     = "01990000-0000-7000-8000-000000005215",
                           .api_version_    = "centurion.v1",
                           .service_        = "centurion.v1.ConsoleService",
                           .method_         = "SubmitConsoleInput",
                           .request_sha256_ = std::string(64, 'a')});
  REQUIRE(admitted.has_value());
  const auto completed_at = now() + std::chrono::milliseconds(5);
  auto       completed = consoles.commit_response({.turn_id_  = admitted->id_,
                                                   .run_id_   = admitted->run_id_,
                                                   .response_ = {.id_                 = "01990000-0000-7000-8000-000000005216",
                                                                 .console_session_id_ = created->session().id(),
                                                                 .kind_ = centurion::store::console_entry_kind::assistant_output,
                                                                 .commit_key_   = admitted->response_commit_key_,
                                                                 .content_json_ = R"json({"text":"answer"})json",
                                                                 .created_at_   = completed_at},
                                                   .completed_at_ = completed_at});
  REQUIRE(completed.has_value());

  ::centurion::v1::WatchConsoleRequest watch;
  watch.set_console_session_id(created->session().id());
  watch.set_replay_only(true);
  std::vector<::centurion::v1::ConsoleEntry> replayed;
  REQUIRE(adapter
              .watch(watch, alice,
                     [&](const auto& response) {
                       replayed.push_back(response.entry());
                       return true;
                     })
              .has_value());
  REQUIRE(replayed.size() == 2);
  REQUIRE(replayed[0].has_turn());
  CHECK(replayed[0].turn().status() == ::centurion::v1::CONSOLE_TURN_STATUS_COMPLETED);
  CHECK(replayed[0].turn().response_entry_id() == replayed[1].id());
  CHECK(replayed[0].turn().has_completed_at());
  REQUIRE(replayed[0].run_links_size() == 1);
  CHECK(replayed[0].run_links(0).run_id() == admitted->run_id_);
  REQUIRE(replayed[1].has_turn());
  CHECK(replayed[1].turn().id() == admitted->id_);
  CHECK(replayed[1].turn().input_entry_id() == replayed[0].id());
  CHECK(replayed[1].turn().run_id() == admitted->run_id_);
  CHECK(replayed[1].turn().response_entry_id() == replayed[1].id());
  CHECK(replayed[1].turn().terminal_notice_entry_id().empty());
  CHECK(replayed[1].turn().updated_at().seconds() == replayed[1].turn().completed_at().seconds());
  CHECK(replayed[1].turn().updated_at().nanos() == replayed[1].turn().completed_at().nanos());
  REQUIRE(replayed[1].run_links_size() == 1);
  CHECK(replayed[1].run_links(0).run_id() == admitted->run_id_);
  CHECK(replayed[1].run_links(0).source_entry_id() == replayed[0].id());
  CHECK(replayed[1].run_links(0).relationship() == ::centurion::v1::CONSOLE_RUN_RELATIONSHIP_CHAT_TURN);
}

// Task 5774: freeze the health capability surface as an *exhaustive partition*
// rather than as the per-key spot checks the rest of this file (and
// `tcp_listener_tests.cpp`) already carry. Those cases each name a key and assert
// its presence or absence, which pins the keys that exist today but exerts no
// pressure at all on a key added tomorrow: a new key silently joins whichever
// emission loop its author happened to reach for, and no test fails.
//
// The partition being frozen has exactly two classes, and the difference between
// them is load-bearing rather than cosmetic:
//
//   - **Always present, readiness in the value.** `centurion.console*`,
//     `centurion.artifacts.*`, `centurion.workspace.registry`, and
//     `centurion.workspace.selection`. These have been in the published contract
//     since their layers landed and clients index them directly, so an unmet key
//     is rendered `0` rather than removed.
//   - **Absent unless advertised.** `workspace.read_file.v1` and
//     `filesystem.workspace.read`. A new key's contract is absence until its
//     whole runtime slice is executable (protos/README.md), and these two are
//     model-facing.
//
// Why the asymmetry cannot be tidied away: `authorize_rpc_capability` is
// **value-agnostic**. It refuses on an *absent* probe answer and never inspects
// the version, so a key present at `0` passes the gate exactly as a key present
// at `1` does. `protos/README.md` states the client-side contract as "Version `0`
// or absence is unavailable", but that is a rule for *clients*; the daemon's own
// gate does not implement it. A future change that "unified" the two emission
// loops onto `.value_or(0U)` would therefore turn the model-facing keys into
// permanently-advertised ones for any consumer that reads presence rather than
// value — and, today, would break no spot check that names a key it did not
// already know about. The set equations below are what make that mutation fail.
TEST_CASE("health capability keys keep their frozen inventory and presence partition",
          "[daemon][console][workspace][capability][health][golden]") {
  // The always-present class, frozen as literal keys rather than as the exported
  // `inline constexpr` string views. A golden that reads its expectations out of
  // the same constants the producer emits would follow a renamed key instead of
  // failing on it, and a renamed key is a wire break for every client that
  // negotiates on it.
  const std::set<std::string> always_present{
      "centurion.agent.generalized_turns",
      "centurion.artifacts.download",
      "centurion.artifacts.metadata",
      "centurion.artifacts.upload",
      "centurion.console",
      "centurion.console.chat",
      "centurion.console.chat.agent_sessions",
      "centurion.console.chat.builtin_chat_workflow",
      "centurion.console.chat.console_response_activity",
      "centurion.console.chat.deterministic_lua_activities",
      "centurion.console.chat.durable_model_routing",
      "centurion.console.chat.model_tool_loop",
      "centurion.console.chat.prompt_compilation",
      "centurion.console.command_catalog",
      "centurion.console.models_catalog",
      "centurion.console.models_refresh",
      "centurion.console.models_selection",
      "centurion.console.models_watch",
      "centurion.console.run_control",
      "centurion.console.run_query",
      "centurion.console.workflow_list",
      "centurion.interactions",
      "centurion.workspace.registry",
      "centurion.workspace.selection",
  };
  // The absent-unless-advertised class, likewise frozen as literals.
  const std::set<std::string> conditional{"filesystem.workspace.read", "workspace.read_file.v1"};

  workspace target("capability-surface-partition");
  prepare(target);
  auto probe_database =
      centurion::store::database::open(centurion::store::options{.path_ = target.database_path(), .create_ = false});
  REQUIRE(probe_database.has_value());
  centurion::store::workspace_repository     probe_workspaces(*probe_database);
  centurion::store::tool_registry_repository probe_tools(*probe_database);
  // Reconciled at its frozen digest, so the *operational* axis is satisfied in
  // every composition below and each case isolates one other axis.
  REQUIRE(probe_tools.reconcile(centurion::store::compiled_workspace_read_file_definition(now())).has_value());
  centurion::service::console_engine operations(target.database_path(), now);

  const auto live_readiness = [&probe_workspaces, &probe_tools] {
    return centurion::service::evaluate_workspace_runtime_readiness(probe_workspaces, probe_tools);
  };
  const auto keys_of = [](const ::centurion::v1::CheckResponse& health) {
    std::set<std::string> keys;
    for (const auto& entry : health.capabilities())
      keys.insert(entry.first);
    return keys;
  };
  const auto health_for = [&operations](bool tools_enabled, centurion::service::workspace_capability_caller caller,
                                        centurion::service::workspace_readiness_source readiness) {
    centurion::service::console_service adapter(
        operations, centurion::service::workspace_capability_probe({.tools_enabled_ = tools_enabled}, std::move(caller),
                                                                   std::move(readiness)));
    return adapter.health();
  };
  const auto remote_caller = centurion::service::workspace_capability_caller{
      .principal_ = "remote-builder", .transport_ = centurion::service::capability_transport::mutual_tls};

  // Every axis satisfied: the inventory is the always-present class plus exactly
  // the two conditional keys, and nothing else. An added key of either class
  // fails here and must be classified deliberately.
  std::set<std::string> advertised_inventory = always_present;
  advertised_inventory.insert(conditional.begin(), conditional.end());
  const auto advertised = health_for(true, loopback_caller(), live_readiness);
  CHECK(keys_of(advertised) == advertised_inventory);

  // Each of the three axes withholds the conditional keys, and each withholds
  // *exactly* them: the key set collapses to the always-present class with no
  // other key gained or lost. Asserting set equality rather than the two negative
  // `contains` checks is what catches a key that becomes conditional by accident.
  //
  // configuration — the `workspace.tools.enabled` opt-in is clear
  CHECK(keys_of(health_for(false, loopback_caller(), live_readiness)) == always_present);
  // authorization — an authenticated caller on a remote transport
  CHECK(keys_of(health_for(true, remote_caller, live_readiness)) == always_present);
  // operational — no layer of the workspace runtime is executable
  const auto nothing_ready = [] { return centurion::service::workspace_runtime_readiness{}; };
  const auto degraded      = health_for(true, loopback_caller(), nothing_ready);
  CHECK(keys_of(degraded) == always_present);

  // The asymmetry itself, both sides read off one response. `nothing_ready`
  // makes the probe answer `nullopt` for all four workspace keys, so this is a
  // single underlying state rendered two different ways — which is precisely the
  // distinction a "tidying" change would erase.
  REQUIRE(degraded.capabilities().contains("centurion.workspace.registry"));
  CHECK(degraded.capabilities().at("centurion.workspace.registry") == 0U);
  REQUIRE(degraded.capabilities().contains("centurion.workspace.selection"));
  CHECK(degraded.capabilities().at("centurion.workspace.selection") == 0U);
  for (const auto& key : conditional)
    CHECK_FALSE(degraded.capabilities().contains(key));

  // The class rule restated against the predicate the producer shares with the
  // gate, so a third model-facing key inherits it rather than needing its own
  // spot check: no key the daemon calls a workspace *tool* key may ever appear in
  // a composition that does not advertise it, at `0` or at any other value.
  for (const auto& key : keys_of(degraded))
    CHECK_FALSE(centurion::service::is_workspace_tool_capability(key));
  for (const auto& key : conditional)
    CHECK(centurion::service::is_workspace_tool_capability(key));
  CHECK_FALSE(centurion::service::is_workspace_tool_capability("centurion.workspace.registry"));
  CHECK_FALSE(centurion::service::is_workspace_tool_capability("centurion.workspace.selection"));

  // Why absence and not `0`, made executable next to the rendering above rather
  // than left as prose. The dispatch gate refuses on an absent probe answer and
  // is indifferent to the version, so `0` is not a refusal: the registry key
  // published as `0` in `degraded` still refuses only because the *probe* — not
  // the health map — answers `nullopt`. Emitting a tool key as `0` would hand a
  // presence-reading consumer a key that the gate would equally have let through.
  using centurion::service::authorize_rpc_capability;
  const auto refuses_everything = [](std::string_view) { return std::optional<std::uint32_t>{}; };
  const auto advertises_zero    = [](std::string_view) { return std::optional<std::uint32_t>{0U}; };
  CHECK_FALSE(authorize_rpc_capability(centurion::service::rpc_operation::register_workspace, refuses_everything).has_value());
  CHECK(authorize_rpc_capability(centurion::service::rpc_operation::register_workspace, advertises_zero).has_value());
}

// Task 5849. `tls_listener.cpp` composes its gate's probe as a `console_service`
// given only `artifact_capability_probe` — no workspace probe — so every workspace
// key resolves to `nullopt` on the service plane. That is not an oversight to be
// wired up later: it is the intended state, and this pins it.
//
// The row that raised it is titled "composes no workspace probe", which reads as a
// defect. It is not — but the justification is narrower than ADR-0040, and getting
// that boundary right matters to anyone who trips the assertion and reads this for
// guidance. ADR-0040's authorization axis treats `mutual_tls` as a non-owner
// transport because a remote certificate principal is structurally never the daemon
// owner, and on that basis it withholds the two *model-facing tool* keys —
// `workspace.read_file.v1` and `filesystem.workspace.read`. It says nothing of the
// kind about the operator-facing pair: `authorize_workspace_capability`
// (workspace_readiness.cpp) returns `true` for `centurion.workspace.registry` and
// `centurion.workspace.selection` on *any* transport, and service/README.md records
// why — withholding them would deny an operator RPCs every deployment has always
// had. So the ADR forbids composing a probe for two of these four keys and, for the
// other two, argues roughly the opposite.
//
// What withholds all four here is simpler and local: this listener routes no
// workspace method, so no key it could advertise would be reachable. Advertising a
// key for an unroutable method tells a client an affordance exists that this plane
// cannot serve. Withholding costs nothing today and refuses closed if a method ever
// arrives before the wiring does.
//
// What makes that safe rather than merely untested is the compile-time coverage
// assertion beside the composition in tls_listener.cpp: routing a workspace method
// through that gate fails the build. This case is the runtime companion — it
// states, on a live composition, what that assertion protects.
TEST_CASE("the service-plane capability composition advertises no workspace key by design",
          "[daemon][console][workspace][capability][tls][guard]") {
  workspace target("service-plane-no-workspace-probe");
  prepare(target);
  const auto artifacts = target.database_path().parent_path() / "artifacts";
  const auto staging   = artifacts / "staging";
  const auto published = artifacts / "published";
  std::filesystem::create_directories(staging);
  std::filesystem::create_directories(published);
  std::filesystem::permissions(staging, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
  std::filesystem::permissions(published, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);

  centurion::service::console_engine operations(target.database_path(), now);
  // Exactly the composition at tls_listener.cpp: the console answers its own keys,
  // the artifact probe is its only extension.
  centurion::service::console_service service_plane(operations,
                                                    centurion::service::artifact_capability_probe(staging, published));

  // Not one of the four workspace keys resolves — including the two console-plane
  // keys, which every other transport advertises unconditionally.
  for (const auto key : centurion::service::workspace_capability_keys)
    CHECK(service_plane.advertised_capability(key) == std::nullopt);

  // And this is a *withheld* family, not a dead probe: the keys the service plane
  // does own resolve on the same object. Without these two the case above would
  // pass against a composition that advertised nothing at all.
  CHECK(service_plane.advertised_capability("centurion.console") == std::optional<std::uint32_t>{1U});
  CHECK(service_plane.advertised_capability(centurion::service::artifact_metadata_capability).has_value());

  // The consequence at the gate, stated once: a workspace operation dispatched
  // through this composition is refused, and refused for the capability reason.
  // This is what "the first workspace method added here fails closed" means.
  const auto probe = [&service_plane](std::string_view key) { return service_plane.advertised_capability(key); };
  for (const auto operation : {centurion::service::rpc_operation::register_workspace,
                               centurion::service::rpc_operation::list_workspaces,
                               centurion::service::rpc_operation::select_workspace}) {
    const auto authorized = centurion::service::authorize_rpc_capability(operation, probe);
    REQUIRE_FALSE(authorized.has_value());
    CHECK(authorized.error().code() == centurion::service::error_code::unavailable);
  }
  // While an artifact operation, which this listener does route, is admitted by the
  // same probe — the refusals above are the workspace family's, not the gate's.
  CHECK(centurion::service::authorize_rpc_capability(centurion::service::rpc_operation::get_artifact, probe).has_value());
}

// Task 5891. The probe and the health map are two different projections of the
// capability surface, and they are allowed to differ in one direction only.
//
// The gate consults the *probe*, so any key an operation declares must resolve
// there — that is asserted per gate composition at compile time. Health is the
// negotiation surface: a client reads it to decide what to attempt. So a key an
// operation declares but health never emits would be reachable and yet
// un-negotiable, which is the genuine (today latent) defect on this row.
//
// This freezes the direction that matters: every declared key is emitted. The
// converse is deliberately not asserted — `centurion.console.session_close_command`
// resolves from `advertised_capability` (console_service.cpp) and is emitted by no
// health projection, which is correct because no `rpc_operation` binds it. It is
// still discoverable: `console_command.cpp` sets it as a command descriptor's
// `required_capability_`, which reaches clients through
// `ConsoleCommand.required_capability` and renders as "[unavailable: requires X]".
// Discovery for that key runs through the command catalog, not `Health.Check`.
//
// Emitting it in health would make a capability key appear where it never has,
// which is a published-contract widening, so it is deliberately not done here. The
// moment an `rpc_operation` does bind the key, this case fails and forces the
// emission to land with the binding.
TEST_CASE("every capability key an operation declares is emitted by the health surface",
          "[daemon][console][capability][health][guard]") {
  workspace target("declared-keys-are-negotiable");
  prepare(target);
  const auto artifacts = target.database_path().parent_path() / "artifacts";
  const auto staging   = artifacts / "staging";
  const auto published = artifacts / "published";
  std::filesystem::create_directories(staging);
  std::filesystem::create_directories(published);
  std::filesystem::permissions(staging, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
  std::filesystem::permissions(published, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
  auto probe_database =
      centurion::store::database::open(centurion::store::options{.path_ = target.database_path(), .create_ = false});
  REQUIRE(probe_database.has_value());
  centurion::store::workspace_repository     probe_workspaces(*probe_database);
  centurion::store::tool_registry_repository probe_tools(*probe_database);
  centurion::service::console_engine         operations(target.database_path(), now);

  // The fully composed chain the loopback listener builds: workspace probe
  // fronting artifact probe, behind the console's own resolution. Any narrower
  // composition would be asserting less than the health contract covers.
  centurion::service::console_service adapter(
      operations, centurion::service::workspace_capability_probe(
                      {.tools_enabled_ = true}, loopback_caller(),
                      [&probe_workspaces, &probe_tools] {
                        return centurion::service::evaluate_workspace_runtime_readiness(probe_workspaces, probe_tools);
                      },
                      centurion::service::artifact_capability_probe(staging, published)));
  const auto health = adapter.health();

  for (auto value = 0U; value <= static_cast<unsigned>(centurion::service::rpc_operation::abort_artifact_upload); ++value) {
    const auto key = centurion::service::rpc_semantics(static_cast<centurion::service::rpc_operation>(value)).capability_;
    if (key.empty())
      continue; // the baseline run/health surface declares no key and is never gated
    INFO(centurion::service::rpc_semantics(static_cast<centurion::service::rpc_operation>(value)).name_);
    CHECK(health.capabilities().contains(std::string(key)));
  }

  // The asymmetry itself, asserted rather than described: the key resolves at the
  // probe the gate consults, is absent from health, and is bound to no operation.
  // All three must hold together — this is one coherent state, not a gap.
  CHECK(adapter.advertised_capability("centurion.console.session_close_command").has_value());
  CHECK_FALSE(health.capabilities().contains("centurion.console.session_close_command"));
  for (auto value = 0U; value <= static_cast<unsigned>(centurion::service::rpc_operation::abort_artifact_upload); ++value)
    CHECK(centurion::service::rpc_semantics(static_cast<centurion::service::rpc_operation>(value)).capability_ !=
          "centurion.console.session_close_command");
}
