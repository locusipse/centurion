#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

class workspace_fixture {
  std::filesystem::path _root;

public:
  explicit workspace_fixture(std::string_view name)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-workspace-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
  }

  ~workspace_fixture() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }

  workspace_fixture(const workspace_fixture&)                    = delete;
  auto operator=(const workspace_fixture&) -> workspace_fixture& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _root / "centurion.db";
  }
};

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto opened = centurion::store::database::open(centurion::store::options{.path_ = path});
  INFO((opened ? std::string_view{} : opened.error().message()));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto migrations() -> centurion::store::migrator {
  auto loaded = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((loaded ? std::string_view{} : loaded.error().message()));
  REQUIRE(loaded.has_value());
  return std::move(*loaded);
}

auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement = nullptr;
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto result = sqlite3_column_int64(statement, 0);
  sqlite3_finalize(statement);
  sqlite3_close(connection);
  return result;
}

auto execute(const std::filesystem::path& path, std::string_view sql) -> int {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message = nullptr;
  const auto result  = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  if (result != SQLITE_OK)
    INFO((message == nullptr ? sqlite3_errmsg(connection) : message));
  sqlite3_free(message);
  sqlite3_close(connection);
  return result;
}

constexpr auto at(std::int64_t milliseconds) -> centurion::store::timestamp {
  return centurion::store::timestamp{std::chrono::milliseconds{milliseconds}};
}

auto registration() -> centurion::store::workspace_registration {
  return centurion::store::workspace_registration{
      .id_                    = "019b0000-0000-7000-8000-000000000001",
      .grant_id_              = "019b0000-0000-7000-8000-000000000002",
      .workspace_key_         = "registered:test-workspace",
      .display_name_          = "Test workspace",
      .canonical_host_path_   = "/tmp/centurion-host-workspace",
      .canonical_daemon_path_ = "/workspaces/019b0000-0000-7000-8000-000000000001",
      .mount_mode_            = centurion::store::workspace_mount_mode::read_write,
      .registration_mode_     = centurion::store::workspace_registration_mode::installed_stack,
      .owner_principal_       = "centurion:test:owner",
      .created_at_            = at(100),
  };
}

} // namespace

TEST_CASE("workspace registration selection and removal are owner and revision fenced", "[store][workspace][repository]") {
  using centurion::store::error_code;
  using centurion::store::workspace_mount_mode;
  using centurion::store::workspace_status;

  workspace_fixture fixture("repository");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 11U);

  centurion::store::console_repository consoles(database);
  auto                                 console = consoles.create_session(centurion::store::new_console_session{
      .id_              = "019b0000-0000-7000-8000-000000000010",
      .owner_principal_ = "centurion:test:owner",
      .title_           = "workspace console",
      .created_at_      = at(101),
  });
  REQUIRE(console.has_value());

  centurion::store::workspace_repository repository(database);
  auto                                   registered = repository.register_root(registration());
  INFO((registered ? std::string_view{} : registered.error().message()));
  REQUIRE(registered.has_value());
  CHECK(registered->workspace_.status_ == workspace_status::active);
  CHECK(registered->workspace_.revision_ == 1U);
  CHECK(registered->grant_.active_);

  auto replayed = repository.register_root(registration());
  REQUIRE(replayed.has_value());
  CHECK(replayed->workspace_.id_ == registered->workspace_.id_);
  CHECK(repository.list("centurion:test:owner", 0, 10).value().size() == 1U);
  CHECK(repository.list("centurion:test:outsider", 0, 10).value().empty());
  CHECK_FALSE(repository.get("centurion:test:outsider", registered->workspace_.id_).value().has_value());

  CHECK(execute(fixture.database_path(), R"sql(
update workspaces
set mount_mode = 'read_only', status = 'unavailable', revision = revision + 1, updated_at = 102
where id = '019b0000-0000-7000-8000-000000000001';
)sql") == SQLITE_CONSTRAINT);
  auto unchanged = repository.get("centurion:test:owner", registered->workspace_.id_);
  REQUIRE(unchanged.has_value());
  REQUIRE(unchanged->has_value());
  CHECK((*unchanged)->mount_mode_ == workspace_mount_mode::read_write);
  CHECK((*unchanged)->status_ == workspace_status::active);
  CHECK((*unchanged)->revision_ == 1U);

  auto unauthorized = repository.select("centurion:test:outsider", console->id_, registered->workspace_.id_, 1, at(102));
  REQUIRE_FALSE(unauthorized.has_value());
  CHECK(unauthorized.error().code() == error_code::not_found);

  auto selected = repository.select("centurion:test:owner", console->id_, registered->workspace_.id_, 1, at(103));
  INFO((selected ? std::string_view{} : selected.error().message()));
  REQUIRE(selected.has_value());
  CHECK(selected->workspace_revision_ == 1U);
  CHECK_FALSE(selected->released_at_.has_value());

  auto selection_replay = repository.select("centurion:test:owner", console->id_, registered->workspace_.id_, 1, at(999));
  REQUIRE(selection_replay.has_value());
  CHECK(selection_replay->selected_at_ == at(103));
  CHECK(selection_replay->updated_at_ == at(103));

  auto fenced =
      repository.transition("centurion:test:owner", registered->workspace_.id_, 1, workspace_status::disabling, at(104));
  REQUIRE_FALSE(fenced.has_value());
  CHECK(fenced.error().code() == error_code::conflict);
  CHECK(repository.get("centurion:test:owner", registered->workspace_.id_).value()->revision_ == 1U);

  auto released = repository.release_selection("centurion:test:owner", console->id_, at(105));
  REQUIRE(released.has_value());
  REQUIRE(released->has_value());
  CHECK((*released)->released_at_ == at(105));

  auto disabling =
      repository.transition("centurion:test:owner", registered->workspace_.id_, 1, workspace_status::disabling, at(106));
  REQUIRE(disabling.has_value());
  CHECK(disabling->revision_ == 2U);
  auto stale = repository.transition("centurion:test:owner", registered->workspace_.id_, 1, workspace_status::disabled, at(107));
  REQUIRE_FALSE(stale.has_value());
  CHECK(stale.error().code() == error_code::conflict);
  auto disabled =
      repository.transition("centurion:test:owner", registered->workspace_.id_, 2, workspace_status::disabled, at(108));
  REQUIRE(disabled.has_value());
  CHECK(disabled->status_ == workspace_status::disabled);
  CHECK(disabled->revision_ == 3U);
  CHECK(disabled->released_at_ == at(108));

  auto compensation        = registration();
  compensation.grant_id_   = "019b0000-0000-7000-8000-000000000099";
  compensation.created_at_ = at(109);
  auto reactivated         = repository.register_root(compensation);
  INFO((reactivated ? std::string_view{} : reactivated.error().message()));
  REQUIRE(reactivated.has_value());
  CHECK(reactivated->workspace_.status_ == workspace_status::active);
  CHECK(reactivated->workspace_.revision_ == 4U);
  CHECK(reactivated->grant_.active_);
  CHECK(reactivated->grant_.revision_ == 3U);
}

TEST_CASE("workspace tool migration downgrades to 0010 and reapplies without prior data loss", "[store][workspace][migration]") {
  workspace_fixture fixture("migration");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 11U);

  centurion::store::console_repository consoles(database);
  REQUIRE(consoles
              .create_session(centurion::store::new_console_session{
                  .id_              = "019b0000-0000-7000-8000-000000000020",
                  .owner_principal_ = "centurion:test:migration",
                  .title_           = std::nullopt,
                  .created_at_      = at(200),
              })
              .has_value());
  centurion::store::workspace_repository repository(database);
  auto                                   request = registration();
  request.owner_principal_                       = "centurion:test:migration";
  REQUIRE(repository.register_root(request).has_value());
  CHECK(scalar(fixture.database_path(),
               "select count(*) from sqlite_schema where type = 'trigger' and name in "
               "('workspaces_fence_deactivation', 'console_session_workspaces_fence_active_turn_update', "
               "'tool_calls_validate_transition', 'terminal_tool_calls_keep_result', "
               "'tool_calls_require_explicit_retention_delete')") == 5);
  CHECK(execute(fixture.database_path(), R"sql(
insert into tool_definitions (
  id, name, version, effect_class, capability, arguments_schema_json,
  result_schema_json, implementation_version, definition_sha256, limits_json, created_at
) values (
  '019b0000-0000-7000-8000-000000000030', 'workspace.write_file.v1', 1,
  'idempotent_read', 'filesystem.workspace.write', '{}', '{}', 'test',
  'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '{}', 201
);
)sql") == SQLITE_CONSTRAINT);

  auto reverted = migrator.revert(database);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  CHECK(**reverted == 11);
  CHECK(scalar(fixture.database_path(),
               "select count(*) from sqlite_schema where type = 'table' and name in "
               "('workspaces', 'workspace_grants', 'console_session_workspaces', 'tool_definitions', "
               "'agent_tool_snapshots', 'agent_tool_snapshot_entries', 'tool_calls', 'tool_call_attempts')") == 0);
  CHECK(scalar(fixture.database_path(), "select count(*) from console_sessions where id = "
                                        "'019b0000-0000-7000-8000-000000000020'") == 1);

  REQUIRE(migrator.run(database).value() == 1U);
  CHECK(scalar(fixture.database_path(),
               "select count(*) from sqlite_schema where type = 'table' and name in "
               "('workspaces', 'workspace_grants', 'console_session_workspaces', 'tool_definitions', "
               "'agent_tool_snapshots', 'agent_tool_snapshot_entries', 'tool_calls', 'tool_call_attempts')") == 8);
  CHECK(scalar(fixture.database_path(), "select count(*) from workspaces") == 0);
}
