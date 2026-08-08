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

namespace {

auto workspace_detail(const centurion::service::error& failure) -> centurion::v1::WorkspaceErrorDetail {
  REQUIRE(failure.detail().details_size() == 1);
  centurion::v1::WorkspaceErrorDetail typed;
  REQUIRE(failure.detail().details(0).UnpackTo(&typed));
  return typed;
}

auto grant_request(std::string request_id, std::string workspace_id, std::string subject,
                   std::vector<centurion::v1::WorkspaceCapability> capabilities, std::uint64_t expected)
    -> centurion::v1::GrantWorkspaceCapabilitiesRequest {
  centurion::v1::GrantWorkspaceCapabilitiesRequest request;
  request.set_request_id(std::move(request_id));
  request.set_workspace_id(std::move(workspace_id));
  request.set_principal(std::move(subject));
  for (const auto capability : capabilities)
    request.add_capabilities(capability);
  request.set_expected_grant_revision(expected);
  return request;
}

auto revoke_request(std::string request_id, std::string workspace_id, std::string subject, std::uint64_t expected)
    -> centurion::v1::RevokeWorkspaceCapabilitiesRequest {
  centurion::v1::RevokeWorkspaceCapabilitiesRequest request;
  request.set_request_id(std::move(request_id));
  request.set_workspace_id(std::move(workspace_id));
  request.set_principal(std::move(subject));
  request.set_expected_grant_revision(expected);
  return request;
}

// Register one workspace and return its identity. Registration always mints the
// read-only owner grant at revision one, which is the state every case below fences
// against.
auto registered_workspace(service_fixture& fixture, std::string_view principal, std::string request_id) -> std::string {
  auto created = fixture.service_.register_workspace(register_request(fixture, std::move(request_id)), principal);
  REQUIRE(created.has_value());
  return created->result().workspace().id();
}

} // namespace

TEST_CASE("granting replaces the whole capability set and reports the grant the principal now holds",
          "[daemon][workspace][service][grant][capability-set]") {
  service_fixture fixture;
  const auto      principal    = std::string{"centurion:test:owner"};
  const auto      workspace_id = registered_workspace(fixture, principal, "019b0000-0000-7000-8000-000000000201");

  // Deliberately unsorted and duplicated on the wire. The repeated field is a set, so
  // this is canonicalized rather than refused, and the projection reports it sorted
  // and unique.
  auto widened = fixture.service_.grant_workspace_capabilities(
      grant_request("019b0000-0000-7000-8000-000000000202", workspace_id, principal,
                    {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE,
                     centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ,
                     centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE},
                    1U),
      principal);
  INFO((widened ? std::string_view{} : widened.error().message()));
  REQUIRE(widened.has_value());
  CHECK_FALSE(widened->result().replayed());
  CHECK_FALSE(widened->result().achieved_state());
  const auto& grant = widened->result().grant();
  CHECK(grant.workspace_id() == workspace_id);
  CHECK(grant.principal() == principal);
  CHECK(grant.status() == centurion::v1::WORKSPACE_GRANT_STATUS_ACTIVE);
  REQUIRE(grant.capabilities_size() == 2);
  CHECK(grant.capabilities(0) == centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ);
  CHECK(grant.capabilities(1) == centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE);

  // The durable row carries the widened set. This is the line M2 exists to cross:
  // before this change no code path could put anything but the read literal here.
  CHECK(scalar(fixture.database_path(), R"sql(
SELECT count(*) FROM workspace_grants
WHERE status = 'active' AND scopes_json = '["filesystem.workspace.read","filesystem.workspace.write"]'
)sql") == 1);

  // The same request identity replays the exact recorded response rather than
  // re-running the replacement, which for a non-idempotent set replacement is the
  // whole point of the ledger classification.
  auto replayed = fixture.service_.grant_workspace_capabilities(
      grant_request("019b0000-0000-7000-8000-000000000202", workspace_id, principal,
                    {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE,
                     centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ,
                     centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE},
                    1U),
      principal);
  REQUIRE(replayed.has_value());
  CHECK(replayed->result().replayed());
  CHECK(replayed->result().grant().SerializeAsString() == grant.SerializeAsString());

  // Restating the set the principal already holds is achieved state, not a second
  // replacement: the grant identity and revision are unchanged.
  auto achieved = fixture.service_.grant_workspace_capabilities(
      grant_request("019b0000-0000-7000-8000-000000000203", workspace_id, principal,
                    {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ,
                     centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE},
                    grant.revision()),
      principal);
  REQUIRE(achieved.has_value());
  CHECK(achieved->result().achieved_state());
  CHECK(achieved->result().grant().id() == grant.id());
  CHECK(achieved->result().grant().revision() == grant.revision());
}

TEST_CASE("the grant fence is the grant's revision, and zero asserts no active grant",
          "[daemon][workspace][service][grant][revision]") {
  service_fixture fixture;
  const auto      principal    = std::string{"centurion:test:owner"};
  const auto      subject      = std::string{"centurion:test:agent"};
  const auto      workspace_id = registered_workspace(fixture, principal, "019b0000-0000-7000-8000-000000000211");

  SECTION("a stale expectation is refused and reports the observed grant revision") {
    auto stale = fixture.service_.grant_workspace_capabilities(
        grant_request("019b0000-0000-7000-8000-000000000212", workspace_id, principal,
                      {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ,
                       centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE},
                      7U),
        principal);
    REQUIRE_FALSE(stale.has_value());
    CHECK(stale.error().code() == centurion::service::error_code::conflict);
    const auto typed = workspace_detail(stale.error());
    CHECK(typed.reason() == centurion::v1::WORKSPACE_FAILURE_REASON_REVISION_MISMATCH);
    CHECK(typed.workspace_id() == workspace_id);
    // The number is the *grant's* revision, and the owner's grant is at one while the
    // workspace is also at one — so the case below, where they differ, is the one that
    // proves which subject is reported.
    CHECK(typed.current_revision() == 1U);
  }

  SECTION("zero against a held grant is refused, and against no grant it admits") {
    // The owner holds a grant; asserting none is a mismatch reporting the real one.
    auto contradicted = fixture.service_.grant_workspace_capabilities(
        grant_request("019b0000-0000-7000-8000-000000000213", workspace_id, principal,
                      {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ}, 0U),
        principal);
    REQUIRE_FALSE(contradicted.has_value());
    CHECK(contradicted.error().code() == centurion::service::error_code::conflict);
    CHECK(workspace_detail(contradicted.error()).current_revision() == 1U);

    // A second principal holds none, so zero is the correct and only accepted
    // assertion, and an omitting client sends zero — which is fail-closed here
    // because it is refused the moment any grant exists.
    auto minted = fixture.service_.grant_workspace_capabilities(
        grant_request("019b0000-0000-7000-8000-000000000214", workspace_id, subject,
                      {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ}, 0U),
        principal);
    INFO((minted ? std::string_view{} : minted.error().message()));
    REQUIRE(minted.has_value());
    CHECK(minted->result().grant().principal() == subject);
    CHECK(minted->result().grant().revision() == 1U);

    // And repeating zero for that subject now contradicts the grant just minted.
    auto again = fixture.service_.grant_workspace_capabilities(
        grant_request("019b0000-0000-7000-8000-000000000215", workspace_id, subject,
                      {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ,
                       centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE},
                      0U),
        principal);
    REQUIRE_FALSE(again.has_value());
    CHECK(workspace_detail(again.error()).current_revision() == 1U);
  }

  SECTION("the reported revision is the grant's, not the workspace's, when the two differ") {
    // Drive the grant's revision away from the workspace's: replacing the set twice
    // leaves the owner on a relifecycled row at revision three while the workspace
    // stays at revision one.
    REQUIRE(fixture.service_
                .grant_workspace_capabilities(
                    grant_request("019b0000-0000-7000-8000-000000000216", workspace_id, principal,
                                  {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ,
                                   centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE},
                                  1U),
                    principal)
                .has_value());
    REQUIRE(fixture.service_
                .grant_workspace_capabilities(
                    grant_request("019b0000-0000-7000-8000-000000000217", workspace_id, principal,
                                  {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ}, 1U),
                    principal)
                .has_value());
    CHECK(scalar(fixture.database_path(), "SELECT revision FROM workspaces") == 1);

    auto stale = fixture.service_.grant_workspace_capabilities(
        grant_request("019b0000-0000-7000-8000-000000000218", workspace_id, principal,
                      {centurion::v1::WORKSPACE_CAPABILITY_GIT_LOCAL_READ}, 1U),
        principal);
    REQUIRE_FALSE(stale.has_value());
    const auto typed = workspace_detail(stale.error());
    CHECK(typed.reason() == centurion::v1::WORKSPACE_FAILURE_REASON_REVISION_MISMATCH);
    CHECK(typed.current_revision() == 3U);
  }
}

TEST_CASE("the grant boundary refuses an unknown capability, an unelevated set, and an empty one",
          "[daemon][workspace][service][grant][validation]") {
  service_fixture fixture;
  const auto      principal    = std::string{"centurion:test:owner"};
  const auto      workspace_id = registered_workspace(fixture, principal, "019b0000-0000-7000-8000-000000000221");

  // UNSPECIFIED is a *declared* enum value, so the generic unknown-enum check at the
  // transport boundary admits it. Refusing it here is the reachable half of
  // UNKNOWN_CAPABILITY, and it is what keeps an unrecognized capability away from the
  // durable set validator.
  auto unknown = fixture.service_.grant_workspace_capabilities(
      grant_request("019b0000-0000-7000-8000-000000000222", workspace_id, principal,
                    {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ,
                     centurion::v1::WORKSPACE_CAPABILITY_UNSPECIFIED},
                    1U),
      principal);
  REQUIRE_FALSE(unknown.has_value());
  CHECK(unknown.error().code() == centurion::service::error_code::invalid_argument);
  CHECK(workspace_detail(unknown.error()).reason() == centurion::v1::WORKSPACE_FAILURE_REASON_UNKNOWN_CAPABILITY);

  // A filesystem or process capability without read is refused with the reason that
  // names the fix, rather than as an opaque durable constraint failure.
  auto unelevated = fixture.service_.grant_workspace_capabilities(
      grant_request("019b0000-0000-7000-8000-000000000223", workspace_id, principal,
                    {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE}, 1U),
      principal);
  REQUIRE_FALSE(unelevated.has_value());
  CHECK(workspace_detail(unelevated.error()).reason() ==
        centurion::v1::WORKSPACE_FAILURE_REASON_CAPABILITY_ELEVATION_REQUIRED);

  // Git inspection alone is the one legal set without read.
  auto inspection = fixture.service_.grant_workspace_capabilities(
      grant_request("019b0000-0000-7000-8000-000000000224", workspace_id, principal,
                    {centurion::v1::WORKSPACE_CAPABILITY_GIT_LOCAL_READ}, 1U),
      principal);
  INFO((inspection ? std::string_view{} : inspection.error().message()));
  REQUIRE(inspection.has_value());

  // An empty set is an ordinary field violation, not a capability refusal: "holds
  // nothing" is not expressible as a set and is RevokeWorkspaceCapabilities' job.
  auto empty = fixture.service_.grant_workspace_capabilities(
      grant_request("019b0000-0000-7000-8000-000000000225", workspace_id, principal, {}, 1U), principal);
  REQUIRE_FALSE(empty.has_value());
  CHECK(empty.error().code() == centurion::service::error_code::invalid_argument);
  CHECK(empty.error().detail().details_size() == 0);

  // Nothing was written by any refusal above beyond the one accepted grant.
  CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM workspace_grants WHERE status = 'active'") == 1);
}

TEST_CASE("grant administration is authorized against the caller and hidden from everyone else",
          "[daemon][workspace][service][grant][authorization]") {
  service_fixture fixture;
  const auto      principal    = std::string{"centurion:test:owner"};
  const auto      workspace_id = registered_workspace(fixture, principal, "019b0000-0000-7000-8000-000000000231");

  // A caller with no grant on this workspace is answered exactly as it would be for a
  // workspace that does not exist, so refusal discloses no workspace identities.
  auto outsider = fixture.service_.grant_workspace_capabilities(
      grant_request("019b0000-0000-7000-8000-000000000232", workspace_id, principal,
                    {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ,
                     centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE},
                    1U),
      "centurion:test:outsider");
  REQUIRE_FALSE(outsider.has_value());
  CHECK(outsider.error().code() == centurion::service::error_code::not_found);
  CHECK(workspace_detail(outsider.error()).reason() == centurion::v1::WORKSPACE_FAILURE_REASON_UNAVAILABLE);
  CHECK(scalar(fixture.database_path(), R"sql(
SELECT count(*) FROM workspace_grants WHERE scopes_json <> '["filesystem.workspace.read"]'
)sql") == 0);

  auto anonymous = fixture.service_.grant_workspace_capabilities(
      grant_request("019b0000-0000-7000-8000-000000000233", workspace_id, principal,
                    {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ}, 1U),
      "");
  REQUIRE_FALSE(anonymous.has_value());
  CHECK(anonymous.error().code() == centurion::service::error_code::unauthenticated);
}

TEST_CASE("revocation withdraws the grant wholesale and is achieved on a subject holding none",
          "[daemon][workspace][service][revoke]") {
  service_fixture fixture;
  const auto      principal    = std::string{"centurion:test:owner"};
  const auto      workspace_id = registered_workspace(fixture, principal, "019b0000-0000-7000-8000-000000000241");

  auto stale = fixture.service_.revoke_workspace_capabilities(
      revoke_request("019b0000-0000-7000-8000-000000000242", workspace_id, principal, 9U), principal);
  REQUIRE_FALSE(stale.has_value());
  CHECK(stale.error().code() == centurion::service::error_code::conflict);
  CHECK(workspace_detail(stale.error()).current_revision() == 1U);

  auto revoked = fixture.service_.revoke_workspace_capabilities(
      revoke_request("019b0000-0000-7000-8000-000000000243", workspace_id, principal, 1U), principal);
  INFO((revoked ? std::string_view{} : revoked.error().message()));
  REQUIRE(revoked.has_value());
  CHECK_FALSE(revoked->result().achieved_state());
  CHECK(revoked->result().grant().status() == centurion::v1::WORKSPACE_GRANT_STATUS_REVOKED);
  CHECK(revoked->result().grant().revision() == 2U);
  CHECK(revoked->result().grant().has_revoked_at());
  CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM workspace_grants WHERE status = 'active'") == 0);

  // Revocation names no capabilities, and it is not per capability: the row keeps the
  // set it carried, which is what lets a later grant relifecycle it.
  REQUIRE(revoked->result().grant().capabilities_size() == 1);
  CHECK(revoked->result().grant().capabilities(0) == centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ);

  // The subject now holds nothing, so zero is the correct expectation and repeating
  // the operation is achieved rather than failed.
  auto again = fixture.service_.revoke_workspace_capabilities(
      revoke_request("019b0000-0000-7000-8000-000000000244", workspace_id, principal, 0U), principal);
  REQUIRE(again.has_value());
  CHECK(again->result().achieved_state());
  CHECK(again->result().grant().id() == revoked->result().grant().id());

  // A subject that never held one is in the same end state, with no grant to report.
  auto stranger = fixture.service_.revoke_workspace_capabilities(
      revoke_request("019b0000-0000-7000-8000-000000000245", workspace_id, "centurion:test:stranger", 0U), principal);
  REQUIRE(stranger.has_value());
  CHECK(stranger->result().achieved_state());
  CHECK_FALSE(stranger->result().has_grant());
}

// The canonical lost-response case, which is the whole reason these two methods run
// under the ledger. Every case here retries the *exact* request identity after a call
// that already succeeded and, in succeeding, moved the live grant revision away from
// the expectation the retry still carries. The ledger has to answer before the fence
// does, or the client is told its mutation failed when it succeeded.
//
// The existing widening case cannot detect this: replacing {read} with {read,write}
// mints a fresh row, and minted rows insert at revision one, so the live revision after
// the mutation is numerically what the request expected and its retry clears the fence
// by coincidence. Both sections below are built to avoid that coincidence.
TEST_CASE("a retried grant or revocation replays its recorded outcome instead of refighting the fence",
          "[daemon][workspace][service][grant][revoke][replay]") {
  service_fixture fixture;
  const auto      principal    = std::string{"centurion:test:owner"};
  const auto      workspace_id = registered_workspace(fixture, principal, "019b0000-0000-7000-8000-000000000251");

  SECTION("a revocation that succeeded replays rather than refusing its own retry") {
    auto revoked = fixture.service_.revoke_workspace_capabilities(
        revoke_request("019b0000-0000-7000-8000-000000000252", workspace_id, principal, 1U), principal);
    INFO((revoked ? std::string_view{} : revoked.error().message()));
    REQUIRE(revoked.has_value());
    CHECK_FALSE(revoked->result().replayed());
    CHECK(revoked->result().grant().revision() == 2U);

    // Nothing about the retry differs, so it still asserts revision one while the
    // subject now holds no active grant at all — an observed revision of zero. The
    // fence would call that a mismatch; the ledger calls it a completed request.
    auto retried = fixture.service_.revoke_workspace_capabilities(
        revoke_request("019b0000-0000-7000-8000-000000000252", workspace_id, principal, 1U), principal);
    INFO((retried ? std::string_view{} : retried.error().message()));
    REQUIRE(retried.has_value());
    CHECK(retried->result().replayed());
    CHECK(retried->result().grant().SerializeAsString() == revoked->result().grant().SerializeAsString());
    CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM workspace_grants WHERE status = 'active'") == 0);
  }

  SECTION("a grant that relifecycled a row replays at the revision it recorded") {
    // The first replacement mints and lands at revision one. The second relifecycles
    // the original {read} row back to active at revision three, so the retry below
    // asserts one against a live three and cannot pass the fence by coincidence.
    REQUIRE(fixture.service_
                .grant_workspace_capabilities(
                    grant_request("019b0000-0000-7000-8000-000000000253", workspace_id, principal,
                                  {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ,
                                   centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_WRITE},
                                  1U),
                    principal)
                .has_value());
    auto relifecycled = fixture.service_.grant_workspace_capabilities(
        grant_request("019b0000-0000-7000-8000-000000000254", workspace_id, principal,
                      {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ}, 1U),
        principal);
    INFO((relifecycled ? std::string_view{} : relifecycled.error().message()));
    REQUIRE(relifecycled.has_value());
    CHECK_FALSE(relifecycled->result().replayed());
    CHECK(relifecycled->result().grant().revision() == 3U);

    auto retried = fixture.service_.grant_workspace_capabilities(
        grant_request("019b0000-0000-7000-8000-000000000254", workspace_id, principal,
                      {centurion::v1::WORKSPACE_CAPABILITY_FILESYSTEM_WORKSPACE_READ}, 1U),
        principal);
    INFO((retried ? std::string_view{} : retried.error().message()));
    REQUIRE(retried.has_value());
    CHECK(retried->result().replayed());
    CHECK(retried->result().grant().SerializeAsString() == relifecycled->result().grant().SerializeAsString());
    // The replay re-ran nothing: one active grant, still at three.
    CHECK(scalar(fixture.database_path(), "SELECT revision FROM workspace_grants WHERE status = 'active'") == 3);
    CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM workspace_grants WHERE status = 'active'") == 1);
  }

  SECTION("a refusal is recorded too, and its retry replays without the observed revision") {
    // A freshly decided mismatch reports the revision the caller should have sent,
    // which is the entire purpose of the field and is unchanged by deciding the fence
    // inside the ledger.
    auto stale = fixture.service_.revoke_workspace_capabilities(
        revoke_request("019b0000-0000-7000-8000-000000000255", workspace_id, principal, 9U), principal);
    REQUIRE_FALSE(stale.has_value());
    CHECK(stale.error().code() == centurion::service::error_code::conflict);
    const auto fresh = workspace_detail(stale.error());
    CHECK(fresh.reason() == centurion::v1::WORKSPACE_FAILURE_REASON_REVISION_MISMATCH);
    CHECK(fresh.workspace_id() == workspace_id);
    CHECK(fresh.current_revision() == 1U);

    // The retry gets the same terminal refusal from the ledger, reconstructed from the
    // recorded code and message. It carries no revision on purpose: the ledger records
    // only stable redacted facts, and the number described a state a later replay has
    // no reason to believe still holds.
    auto retried = fixture.service_.revoke_workspace_capabilities(
        revoke_request("019b0000-0000-7000-8000-000000000255", workspace_id, principal, 9U), principal);
    REQUIRE_FALSE(retried.has_value());
    CHECK(retried.error().code() == centurion::service::error_code::conflict);
    const auto replayed = workspace_detail(retried.error());
    CHECK(replayed.reason() == centurion::v1::WORKSPACE_FAILURE_REASON_REVISION_MISMATCH);
    CHECK(replayed.workspace_id().empty());
    CHECK(replayed.current_revision() == 0U);

    // And the refusal, fresh or replayed, wrote nothing.
    CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM workspace_grants WHERE status = 'active'") == 1);
  }
}
