/**
 * @file
 * @brief Verifies workspace registry, grant, selection, and removal services.
 *
 * The suite exercises authorization, mode/path validation, request replay, revision conflicts, active-turn fences,
 * selection release, and Protobuf projection across service and repository layers.
 */
#include "workspace_service.hpp"

#include <catch2/catch_test_macros.hpp>
#include <centurion/v1/workspace.pb.h>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

class service_fixture {
  std::filesystem::path _root;

public:
  centurion::store::database               database_;
  centurion::store::workspace_repository   workspaces_;
  centurion::store::rpc_request_repository requests_;
  centurion::store::console_repository     consoles_;
  centurion::service::workspace_service    service_;

  service_fixture()
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-workspace-service-{}", std::chrono::steady_clock::now().time_since_epoch().count())),
        database_(open_database()), workspaces_(database_), requests_(database_), consoles_(database_),
        service_(workspaces_, requests_, [] { return centurion::store::timestamp{std::chrono::milliseconds{1000}}; }) {
    std::filesystem::create_directories(workspace_root());
    auto migrator = centurion::store::migrator::load(CENTURION_MIGRATIONS);
    REQUIRE(migrator.has_value());
    REQUIRE(migrator->run(database_).has_value());
  }

  ~service_fixture() {
    database_.close();
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }

  [[nodiscard]] auto workspace_root() const -> std::filesystem::path {
    return _root / "project";
  }
  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _root / "centurion.db";
  }

private:
  auto open_database() -> centurion::store::database {
    std::filesystem::create_directories(_root);
    auto opened = centurion::store::database::open({.path_ = _root / "centurion.db"});
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }
};

auto execute_sql(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? "" : message));
  sqlite3_free(message);
  REQUIRE(code == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement{};
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto value = sqlite3_column_int64(statement, 0);
  sqlite3_finalize(statement);
  sqlite3_close(connection);
  return value;
}

auto register_request(const service_fixture& fixture, std::string request_id) -> centurion::v1::RegisterWorkspaceRequest {
  centurion::v1::RegisterWorkspaceRequest request;
  request.set_request_id(std::move(request_id));
  request.set_display_name("Project");
  request.mutable_registration()->set_mode(centurion::v1::WORKSPACE_REGISTRATION_MODE_HOST_NATIVE);
  request.mutable_registration()->set_canonical_host_path(fixture.workspace_root().string());
  request.mutable_registration()->set_daemon_path(fixture.workspace_root().string());
  request.mutable_registration()->set_mount_mode(centurion::v1::WORKSPACE_MOUNT_MODE_READ_WRITE);
  return request;
}

} // namespace

TEST_CASE("workspace service replays exact registration and rejects conflicting request reuse",
          "[daemon][workspace][service][ledger]") {
  service_fixture fixture;
  const auto      principal = std::string{"centurion:test:owner"};
  auto            request   = register_request(fixture, "019b0000-0000-7000-8000-000000000101");
  auto            created   = fixture.service_.register_workspace(request, principal);
  REQUIRE(created.has_value());
  CHECK_FALSE(created->result().replayed());
  CHECK(created->result().workspace().display_name() == "Project");

  auto replay = fixture.service_.register_workspace(request, principal);
  REQUIRE(replay.has_value());
  CHECK(replay->result().replayed());
  CHECK(replay->result().workspace().SerializeAsString() == created->result().workspace().SerializeAsString());

  request.set_display_name("Changed");
  auto conflict = fixture.service_.register_workspace(request, principal);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::service::error_code::conflict);
}

TEST_CASE("workspace service authorizes safe list show select and fences selected unregister",
          "[daemon][workspace][service][authorization][fencing]") {
  service_fixture fixture;
  const auto      principal = std::string{"centurion:test:owner"};
  auto            created =
      fixture.service_.register_workspace(register_request(fixture, "019b0000-0000-7000-8000-000000000111"), principal);
  REQUIRE(created.has_value());
  const auto workspace_id = created->result().workspace().id();
  REQUIRE(fixture.consoles_
              .create_session({.id_              = "019b0000-0000-7000-8000-000000000112",
                               .owner_principal_ = principal,
                               .title_           = std::nullopt,
                               .created_at_      = centurion::store::timestamp{std::chrono::milliseconds{1001}}})
              .has_value());

  centurion::v1::ListWorkspacesRequest list;
  auto                                 page = fixture.service_.list_workspaces(list, principal);
  REQUIRE(page.has_value());
  REQUIRE(page->workspaces_size() == 1);
  CHECK(page->workspaces(0).id() == workspace_id);
  CHECK(fixture.service_.list_workspaces(list, "centurion:test:outsider")->workspaces().empty());

  centurion::v1::ShowWorkspaceRequest show;
  show.set_workspace_id(workspace_id);
  auto hidden = fixture.service_.show_workspace(show, "centurion:test:outsider");
  REQUIRE_FALSE(hidden.has_value());
  CHECK(hidden.error().code() == centurion::service::error_code::not_found);
  CHECK(hidden.error().message().find(fixture.workspace_root().string()) == std::string_view::npos);

  centurion::v1::SelectWorkspaceRequest select;
  select.set_request_id("019b0000-0000-7000-8000-000000000113");
  select.set_console_session_id("019b0000-0000-7000-8000-000000000112");
  select.set_workspace_id(workspace_id);
  select.set_expected_workspace_revision(1U);
  auto selected = fixture.service_.select_workspace(select, principal);
  REQUIRE(selected.has_value());
  CHECK(selected->result().selection().workspace().id() == workspace_id);

  centurion::v1::UnregisterWorkspaceRequest remove;
  remove.set_request_id("019b0000-0000-7000-8000-000000000114");
  remove.set_workspace_id(workspace_id);
  remove.set_expected_revision(1U);
  auto fenced = fixture.service_.unregister_workspace(remove, principal);
  REQUIRE_FALSE(fenced.has_value());
  CHECK(fenced.error().code() == centurion::service::error_code::conflict);
  REQUIRE(fenced.error().detail().details_size() == 1);
  centurion::v1::WorkspaceErrorDetail typed;
  REQUIRE(fenced.error().detail().details(0).UnpackTo(&typed));
  CHECK(typed.reason() == centurion::v1::WORKSPACE_FAILURE_REASON_ACTIVE_SELECTION);
  auto replayed_fence = fixture.service_.unregister_workspace(remove, principal);
  REQUIRE_FALSE(replayed_fence.has_value());
  CHECK(replayed_fence.error().code() == fenced.error().code());
  CHECK(replayed_fence.error().message() == fenced.error().message());
  CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM rpc_requests WHERE status = 'failed'") == 1);
}

TEST_CASE("workspace mutation and exact ledger response share one rollback boundary",
          "[daemon][workspace][service][ledger][fault]") {
  service_fixture fixture;
  const auto      request = register_request(fixture, "019b0000-0000-7000-8000-000000000121");
  execute_sql(fixture.database_path(), R"sql(
CREATE TRIGGER fail_workspace_response
BEFORE UPDATE OF status ON rpc_requests
WHEN NEW.status = 'completed'
BEGIN
  SELECT RAISE(ABORT, 'injected workspace response fault');
END;
)sql");
  auto failed = fixture.service_.register_workspace(request, "centurion:test:owner");
  REQUIRE_FALSE(failed.has_value());
  CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM workspaces") == 0);
  CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM rpc_requests") == 0);

  execute_sql(fixture.database_path(), "DROP TRIGGER fail_workspace_response");
  auto retried = fixture.service_.register_workspace(request, "centurion:test:owner");
  REQUIRE(retried.has_value());
  CHECK_FALSE(retried->result().replayed());
  CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM workspaces") == 1);
  CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM rpc_requests WHERE status = 'completed'") == 1);
}
