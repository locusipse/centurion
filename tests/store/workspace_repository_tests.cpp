/**
 * @file
 * @brief Verifies workspace identities, grants, selections, and tool snapshots.
 *
 * The suite exercises registration modes, revisions, owner scopes, selection/removal fences, compiled read-tool
 * reconciliation, immutable agent authority, tool-call attempts, results, and retention.
 */
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <sqlite3.h>

import centurion.crypto;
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

auto execute_message(const std::filesystem::path& path, std::string_view sql) -> std::pair<int, std::string> {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message = nullptr;
  const auto result  = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  auto       text    = std::string(message == nullptr ? sqlite3_errmsg(connection) : message);
  sqlite3_free(message);
  sqlite3_close(connection);
  return {result, std::move(text)};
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

auto seed_agent_session(const std::filesystem::path& path, bool include_agent = true) -> void {
  const auto skip_agent = include_agent ? std::string{} : std::string{R"sql(
create temp trigger skip_agent_session before insert on agent_sessions begin select raise(ignore); end;
create temp trigger skip_model_attempt before insert on model_attempts begin select raise(ignore); end;
)sql"};
  REQUIRE(execute(path, skip_agent + R"sql(
insert into workflow_definitions (
  id, name, version, source, source_sha256, lua_version, engine_version,
  capabilities_json, default_policy_json, origin, created_at
) values (
  '00000000-0000-7000-8000-0000000000c3', 'interactive.chat.turn', 2, 'return workflow.complete({})',
  'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', '5.5', '1', '{}',
  '{"auto_resume":true,"budget":{"max_duration_ms":120000,"max_model_attempts":3,"max_model_tokens":8192,"max_tool_calls":8},"model_profile":"interactive.chat.default","tool_capabilities":["filesystem.workspace.read"]}',
  'builtin', 100
);
insert into workflow_runs (
  id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
  budget_snapshot_json, auto_resume, created_at, updated_at
) values (
  '019b0000-0000-7000-8000-000000000110', '00000000-0000-7000-8000-0000000000c3',
  '019b0000-0000-7000-8000-000000000110', 'runnable', '{}', '{}', '{}', 1, 101, 101
);
insert into activities (
  id, run_id, command_key, activity_type, effect_class, reconciliation_policy_json,
  late_result_policy_json, status, input_json, input_sha256, retry_policy_json, created_at
) values (
  '019b0000-0000-7000-8000-000000000120', '019b0000-0000-7000-8000-000000000110',
  'interactive.chat.turn.agent', 'agent.run', 'idempotent', '{}', '{}', 'pending', '{}',
  'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb', '{}', 102
);
insert into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('019b0000-0000-7000-8000-000000000130', 'centurion:test:owner', 'open', 103, 103);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
values (
  '019b0000-0000-7000-8000-000000000140', '019b0000-0000-7000-8000-000000000130',
  1, 'user_input', '{}', 104
);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values (
  '019b0000-0000-7000-8000-000000000130', '019b0000-0000-7000-8000-000000000110',
  '019b0000-0000-7000-8000-000000000140', 'chat_turn', 105
);
insert into console_turns (
  id, console_session_id, input_entry_id, run_id, response_commit_key,
  terminal_notice_commit_key, status, created_at, updated_at
) values (
  '019b0000-0000-7000-8000-000000000150', '019b0000-0000-7000-8000-000000000130',
  '019b0000-0000-7000-8000-000000000140', '019b0000-0000-7000-8000-000000000110',
  'tool-response', 'tool-notice', 'accepted', 106, 106
);
insert into agent_context_snapshots (
  id, context_kind, console_session_id, turn_id, run_id, activity_id, workflow_input_sha256, model_profile,
  compiler_name, compiler_version, tokenizer_version, maximum_entries, maximum_bytes,
  maximum_tokens, selected_entry_count, selected_bytes, selected_tokens, truncated,
  snapshot_sha256, created_at
) values (
  '019b0000-0000-7000-8000-000000000160', 'interactive_turn',
  '019b0000-0000-7000-8000-000000000130',
  '019b0000-0000-7000-8000-000000000150', '019b0000-0000-7000-8000-000000000110',
  '019b0000-0000-7000-8000-000000000120', null, 'interactive.chat.default', 'fixture', '1', '1',
  1, 2, 1, 1, 2, 1, 0, 'cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc', 107
);
insert into agent_sessions (
  id, run_id, activity_id, context_snapshot_id, model_profile, status,
  maximum_model_attempts, maximum_model_tokens, started_at
) values (
  '019b0000-0000-7000-8000-000000000170', '019b0000-0000-7000-8000-000000000110',
  '019b0000-0000-7000-8000-000000000120', '019b0000-0000-7000-8000-000000000160',
  'interactive.chat.default', 'running', 3, 4096, 108
);
insert into model_attempts (
  id, session_id, ordinal, provider, model, endpoint_adapter, routing_reason, status, started_at
) values (
  '019b0000-0000-7000-8000-000000000171', '019b0000-0000-7000-8000-000000000170', 1,
  'provider-a', 'model-a', 'openai-chat', 'initial', 'running', 109
);
)sql") == SQLITE_OK);
}

// Seed the full read-tool lineage: registered root, owner grant, console selection,
// compiled definition, agent session, and the frozen tool snapshot.
//
// `capabilities` chooses the set the owner grant carries at the moment the snapshot
// freezes it. Registration always mints the read-only grant, so a widened lineage is
// produced the way a deployment would produce one — the operator grant path replaces
// the set first, and the session then freezes whatever is active. That matters: the
// snapshot's frozen `workspace_grant_id`/`grant_revision` must name the *replacement*
// row, so the selection is written from the grant the repository actually returned
// rather than from registration's identity.
auto seed_tool_lineage(centurion::store::database& database, const std::filesystem::path& path,
                       std::vector<centurion::store::workspace_capability> capabilities = {
                           centurion::store::workspace_capability::filesystem_workspace_read})
    -> centurion::store::agent_tool_snapshot {
  seed_agent_session(path, false);
  centurion::store::workspace_repository workspaces(database);
  auto                                   registered = workspaces.register_root(registration());
  REQUIRE(registered.has_value());
  auto grant_id       = registered->grant_.id_;
  auto grant_revision = registered->grant_.revision_;
  if (capabilities != std::vector{centurion::store::workspace_capability::filesystem_workspace_read}) {
    auto replaced = workspaces.grant({.workspace_id_      = registration().id_,
                                      .principal_         = registration().owner_principal_,
                                      .grant_id_          = "019b0000-0000-7000-8000-0000000001a0",
                                      .capabilities_      = std::move(capabilities),
                                      .expected_revision_ = grant_revision,
                                      .changed_at_        = at(101)});
    INFO((replaced ? std::string_view{} : replaced.error().message()));
    REQUIRE(replaced.has_value());
    grant_id       = replaced->grant_.id_;
    grant_revision = replaced->grant_.revision_;
  }
  REQUIRE(execute(path, std::format(R"sql(
insert into console_session_workspaces (
  console_session_id, workspace_id, workspace_revision, workspace_grant_id,
  grant_revision, selected_at, updated_at
) values (
  '019b0000-0000-7000-8000-000000000130', '019b0000-0000-7000-8000-000000000001', 1,
  '{}', {}, 107, 107
);
)sql",
                                    grant_id, grant_revision)) == SQLITE_OK);
  centurion::store::tool_registry_repository registry(database);
  REQUIRE(registry.reconcile(centurion::store::compiled_workspace_read_file_definition(at(200))).has_value());
  centurion::store::console_repository sessions(database);
  auto                                 admitted = sessions.admit_agent_session({
      .session_          = {.id_                     = "019b0000-0000-7000-8000-000000000170",
                            .activity_id_            = "019b0000-0000-7000-8000-000000000120",
                            .context_snapshot_id_    = "019b0000-0000-7000-8000-000000000160",
                            .model_profile_          = "interactive.chat.default",
                            .maximum_model_attempts_ = 3,
                            .maximum_model_tokens_   = 4096,
                            .started_at_             = at(201)},
      .principal_        = "centurion:test:owner",
      .tool_snapshot_id_ = "019b0000-0000-7000-8000-000000000180",
      .tool_limits_      = {.maximum_result_bytes_ = 64U},
      .generalized_turn_ = std::nullopt,
  });
  REQUIRE(admitted.has_value());
  REQUIRE(sessions
              .start_model_attempt({.attempt_id_          = "019b0000-0000-7000-8000-000000000171",
                                    .dispatch_effect_id_  = "019b0000-0000-7000-8000-000000000172",
                                    .session_id_          = admitted->session_.id_,
                                    .provider_            = "provider-a",
                                    .model_               = "model-a",
                                    .endpoint_adapter_    = "openai-chat",
                                    .routing_reason_      = centurion::store::model_routing_reason::initial,
                                    .provider_request_id_ = std::nullopt,
                                    .started_at_          = at(202)})
              .has_value());
  return std::move(admitted->tool_snapshot_);
}

auto logical_call(std::string id = "019b0000-0000-7000-8000-000000000190", std::string key = "provider-call-1")
    -> centurion::store::new_tool_call {
  return centurion::store::new_tool_call{
      .id_                         = std::move(id),
      .session_id_                 = "019b0000-0000-7000-8000-000000000170",
      .model_attempt_id_           = "019b0000-0000-7000-8000-000000000171",
      .call_key_                   = std::move(key),
      .tool_snapshot_id_           = "019b0000-0000-7000-8000-000000000180",
      .arguments_                  = {.normalized_path_ = "src/main.cpp", .offset_ = 4U, .length_ = 32U},
      .provider_call_id_           = "provider-provenance-1",
      .authorization_json_         = R"json({"decision":"allow","grant":"owner"})json",
      .reconciliation_policy_json_ = R"json({"ambiguous":"fail_closed"})json",
      .started_at_                 = at(202),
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
  REQUIRE(migrator.run(database).value() == 27U);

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

  auto closed = consoles.close_session("centurion:test:owner", console->id_, at(105));
  REQUIRE(closed.has_value());
  REQUIRE(closed->has_value());
  CHECK(scalar(fixture.database_path(), "SELECT released_at FROM console_session_workspaces") == 105);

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

TEST_CASE("compiled read tool reconciliation and agent snapshots freeze exact bounded authority",
          "[store][tool-registry][snapshot]") {
  using centurion::store::error_code;
  using centurion::store::tool_effect_class;

  workspace_fixture fixture("tool-registry");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);

  centurion::store::tool_registry_repository tools(database);
  const auto                                 compiled = centurion::store::compiled_workspace_read_file_definition(at(200));
  CHECK(compiled.id_ == centurion::store::workspace_read_file_definition_id);
  CHECK(compiled.name_ == centurion::store::workspace_read_file_tool_name);
  CHECK(compiled.version_ == 1U);
  CHECK(compiled.effect_class_ == tool_effect_class::idempotent_read);
  CHECK(compiled.capability_ == centurion::store::workspace_read_file_capability);
  CHECK(compiled.definition_sha256_ == centurion::store::workspace_read_file_definition_sha256);
  CHECK(compiled.limits_.maximum_path_bytes_ == 4096U);
  CHECK(compiled.limits_.maximum_read_bytes_ == 256U * 1024U);
  CHECK(compiled.limits_.maximum_result_bytes_ == 384U * 1024U);
  CHECK(compiled.limits_.maximum_sequential_calls_per_turn_ == 8U);
  CHECK(compiled.limits_.maximum_continuations_per_turn_ == 8U);
  CHECK(compiled.limits_.read_deadline_ == std::chrono::seconds(10));
  CHECK(compiled.limits_.blocking_queue_admission_ == std::chrono::seconds(1));

  REQUIRE(tools.reconcile(compiled).has_value());
  REQUIRE(tools.reconcile(centurion::store::compiled_workspace_read_file_definition(at(999))).has_value());
  auto durable = tools.definition(centurion::store::workspace_read_file_definition_id);
  REQUIRE(durable.has_value());
  REQUIRE(durable->has_value());
  CHECK((**durable).created_at_ == at(200));

  CHECK(execute(fixture.database_path(), R"sql(
insert into tool_definitions (
  id, name, version, effect_class, capability, arguments_schema_json,
  result_schema_json, implementation_version, definition_sha256, limits_json, created_at
) values (
  '019b0000-0000-7000-8000-000000000190', 'workspace.unknown.v1', 1, 'idempotent_read',
  'filesystem.workspace.read', '{}', '{}', 'unknown',
  'eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee', '{}', 202
);
)sql") == SQLITE_OK);
  auto drift = tools.reconcile(compiled);
  REQUIRE_FALSE(drift.has_value());
  CHECK(drift.error().code() == error_code::conflict);
}

TEST_CASE("tool call admission rejects workspace and grant revision drift before filesystem dispatch",
          "[store][tool-call][authority][revision][dispatch]") {
  using centurion::store::error_code;

  workspace_fixture fixture("tool-call-authority-drift");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path());
  REQUIRE(snapshot.authority_.has_value());

  std::atomic_size_t filesystem_dispatches{};
  auto               filesystem_dispatch_spy = [&] { ++filesystem_dispatches; };
  auto               admit_before_dispatch   = [&] {
    centurion::store::tool_call_repository calls(database);
    auto                                   admitted = calls.admit(logical_call());
    if (admitted)
      filesystem_dispatch_spy();
    return admitted;
  };

  SECTION("workspace revision drift") {
    REQUIRE(execute(fixture.database_path(), R"sql(
DROP TRIGGER workspaces_validate_transition;
UPDATE workspaces
SET revision = revision + 1
WHERE id = '019b0000-0000-7000-8000-000000000001'
)sql") == SQLITE_OK);
    CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM workspaces WHERE status = 'active' AND revision = 2") == 1);

    auto rejected = admit_before_dispatch();
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == error_code::invalid_data);
  }

  SECTION("grant revision drift") {
    REQUIRE(execute(fixture.database_path(), R"sql(
DROP TRIGGER workspace_grants_validate_transition;
UPDATE workspace_grants
SET revision = revision + 1
WHERE id = '019b0000-0000-7000-8000-000000000002'
)sql") == SQLITE_OK);
    CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM workspace_grants WHERE status = 'active' AND revision = 2") == 1);

    auto rejected = admit_before_dispatch();
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == error_code::invalid_data);
  }

  CHECK(filesystem_dispatches.load() == 0U);
  CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM tool_calls") == 0);
}

TEST_CASE("tool dispatch revalidates the exact frozen workspace and owner grant after admission",
          "[store][tool-call][authority][dispatch][revision][expiry]") {
  using centurion::store::error_code;

  workspace_fixture fixture("tool-dispatch-authority-drift");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  static_cast<void>(seed_tool_lineage(database, fixture.database_path()));

  centurion::store::tool_call_repository calls(database);
  auto                                   admitted = calls.admit(logical_call());
  REQUIRE(admitted.has_value());
  auto pending = calls.mark_pending(admitted->id_, admitted->generation_);
  REQUIRE(pending.has_value());

  SECTION("workspace revision advances") {
    REQUIRE(execute(fixture.database_path(), R"sql(
DROP TRIGGER workspaces_validate_transition;
UPDATE workspaces SET revision = revision + 1
WHERE id = '019b0000-0000-7000-8000-000000000001';
)sql") == SQLITE_OK);
  }

  SECTION("grant revision advances") {
    REQUIRE(execute(fixture.database_path(), R"sql(
DROP TRIGGER workspace_grants_validate_transition;
UPDATE workspace_grants SET revision = revision + 1
WHERE id = '019b0000-0000-7000-8000-000000000002';
)sql") == SQLITE_OK);
  }

  SECTION("grant is revoked") {
    REQUIRE(execute(fixture.database_path(), R"sql(
UPDATE workspace_grants
SET status = 'revoked', revision = revision + 1, revoked_at = 202
WHERE id = '019b0000-0000-7000-8000-000000000002';
)sql") == SQLITE_OK);
  }

  SECTION("grant expires at dispatch") {
    REQUIRE(execute(fixture.database_path(), R"sql(
DROP TRIGGER workspace_grants_validate_transition;
UPDATE workspace_grants SET expires_at = 203
WHERE id = '019b0000-0000-7000-8000-000000000002';
)sql") == SQLITE_OK);
  }

  SECTION("another principal has the only active grant") {
    REQUIRE(execute(fixture.database_path(), R"sql(
UPDATE workspace_grants
SET status = 'revoked', revision = revision + 1, revoked_at = 202
WHERE id = '019b0000-0000-7000-8000-000000000002';
INSERT INTO workspace_grants (
  id, workspace_id, principal, scopes_json, revision, status, created_at
) VALUES (
  '019b0000-0000-7000-8000-000000000099',
  '019b0000-0000-7000-8000-000000000001',
  'centurion:test:attacker', '["filesystem.workspace.read"]', 1, 'active', 202
);
)sql") == SQLITE_OK);
  }

  auto dispatched = calls.record_dispatch({
      .id_                     = "019b0000-0000-7000-8000-000000000192",
      .tool_call_id_           = pending->id_,
      .expected_generation_    = pending->generation_,
      .worker_id_              = "blocking-worker-1",
      .evidence_json_          = "{}",
      .dispatch_evidence_json_ = "{}",
      .started_at_             = at(203),
  });
  REQUIRE_FALSE(dispatched.has_value());
  CHECK(dispatched.error().code() == error_code::invalid_state);
  CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM tool_call_attempts") == 0);
  CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM tool_calls WHERE status = 'tool_pending'") == 1);
}

// The regression this whole task turns on, stated as one case.
//
// Before grants could carry a set, `admit` and `record_dispatch` asked whether the
// frozen grant's `scopes_json` was byte-equal to '["filesystem.workspace.read"]'.
// That equality is indistinguishable from a membership test for exactly one input —
// the read-only grant — and diverges for every other legal set. Left as equality, a
// principal granted read *and* write would match neither predicate and would lose the
// read tool it already had, so widening authority would silently narrow it.
//
// All three columns of the table below are load-bearing together. The read-only row is
// the regression guard: without it, a membership test that accidentally authorized
// everything would still pass the widened rows. The `git.local.read` row is the
// strictness guard: it is a *legal* durable set (the one the 0023 elevation rule
// exempts) that does not confer the read capability, so it must refuse — without it, a
// predicate that dropped the membership test entirely would pass every other row.
TEST_CASE("frozen grant capability sets authorize the read tool by membership, not by equality",
          "[store][tool-call][authority][capability-set][grant]") {
  using centurion::store::error_code;
  using centurion::store::workspace_capability;

  struct capability_case {
    std::string_view                  description;
    std::vector<workspace_capability> capabilities;
    bool                              authorizes;
  };

  auto probe = GENERATE(
      capability_case{"the read-only set behaves exactly as it did before the conversion",
                      {workspace_capability::filesystem_workspace_read},
                      true},
      capability_case{"a widened read+write set still confers read",
                      {workspace_capability::filesystem_workspace_read, workspace_capability::filesystem_workspace_write},
                      true},
      capability_case{"the full vocabulary still confers read",
                      {workspace_capability::filesystem_workspace_read, workspace_capability::filesystem_workspace_write,
                       workspace_capability::git_local_read, workspace_capability::process_build,
                       workspace_capability::process_project_script, workspace_capability::process_test},
                      true},
      capability_case{"a legal set without read confers nothing to the read tool",
                      {workspace_capability::git_local_read},
                      false});

  INFO(probe.description);
  workspace_fixture fixture("tool-call-capability-membership");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  static_cast<void>(seed_tool_lineage(database, fixture.database_path(), probe.capabilities));

  centurion::store::tool_call_repository calls(database);
  auto                                   admitted = calls.admit(logical_call());
  if (!probe.authorizes) {
    REQUIRE_FALSE(admitted.has_value());
    CHECK(admitted.error().code() == error_code::invalid_data);
    CHECK(scalar(fixture.database_path(), "SELECT count(*) FROM tool_calls") == 0);
    return;
  }

  INFO((admitted ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  // The capability frozen onto the call is the *tool's*, never the grant's set. A
  // widened grant does not widen what the call is authorized to do.
  CHECK(admitted->capability_ == centurion::store::workspace_read_file_capability);
  CHECK(admitted->tool_name_ == centurion::store::workspace_read_file_tool_name);

  auto pending = calls.mark_pending(admitted->id_, admitted->generation_);
  REQUIRE(pending.has_value());
  auto dispatched = calls.record_dispatch({
      .id_                     = "019b0000-0000-7000-8000-000000000192",
      .tool_call_id_           = pending->id_,
      .expected_generation_    = pending->generation_,
      .worker_id_              = "blocking-worker-1",
      .evidence_json_          = "{}",
      .dispatch_evidence_json_ = "{}",
      .started_at_             = at(203),
  });
  INFO((dispatched ? std::string_view{} : dispatched.error().message()));
  REQUIRE(dispatched.has_value());
}

// A granted write capability is durable authority over nothing, and that is the
// M2 boundary. Nothing consumes it: the compiled registry declares one tool and its
// capability is read, so no snapshot can present a write tool and no call can freeze a
// write capability. This asserts the absence directly rather than trusting that no
// executor was written.
TEST_CASE("a granted write capability is durable and remains unusable", "[store][workspace][capability-set][grant][boundary]") {
  using centurion::store::workspace_capability;

  workspace_fixture fixture("granted-write-is-inert");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  static_cast<void>(seed_tool_lineage(
      database, fixture.database_path(),
      {workspace_capability::filesystem_workspace_read, workspace_capability::filesystem_workspace_write}));

  // The authority is real and durable.
  CHECK(scalar(fixture.database_path(), R"sql(
select count(*) from workspace_grants
where status = 'active' and scopes_json = '["filesystem.workspace.read","filesystem.workspace.write"]'
)sql") == 1);

  // And nothing acts on it. No compiled definition declares the write capability, so
  // no snapshot entry can present one and no admitted call can carry one.
  CHECK(scalar(fixture.database_path(),
               "select count(*) from tool_definitions where capability = 'filesystem.workspace.write'") == 0);
  CHECK(scalar(fixture.database_path(), R"sql(
select count(*) from agent_tool_snapshot_entries
join tool_definitions on tool_definitions.id = agent_tool_snapshot_entries.tool_definition_id
where tool_definitions.capability <> 'filesystem.workspace.read'
)sql") == 0);

  centurion::store::tool_call_repository calls(database);
  REQUIRE(calls.admit(logical_call()).has_value());
  CHECK(scalar(fixture.database_path(), "select count(*) from tool_calls where capability <> 'filesystem.workspace.read'") == 0);
}

TEST_CASE("grant replacement fences on the grant revision and relifecycles a previously held set",
          "[store][workspace][grant][capability-set][revision]") {
  using centurion::store::error_code;
  using centurion::store::workspace_capability;

  workspace_fixture fixture("grant-replacement");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  centurion::store::workspace_repository workspaces(database);
  auto                                   registered = workspaces.register_root(registration());
  REQUIRE(registered.has_value());
  const auto workspace_id  = registration().id_;
  const auto owner         = registration().owner_principal_;
  const auto original_id   = registered->grant_.id_;

  // Registration still mints exactly the read-only grant. This is what the task must
  // not change while making a wider one producible.
  CHECK(registered->grant_.capabilities_ ==
        std::vector{workspace_capability::filesystem_workspace_read});
  CHECK(registered->grant_.revision_ == 1U);

  const auto replace = [&](std::vector<workspace_capability> capabilities, std::uint64_t expected, std::string grant_id) {
    return workspaces.grant({.workspace_id_      = workspace_id,
                             .principal_         = owner,
                             .grant_id_          = std::move(grant_id),
                             .capabilities_      = std::move(capabilities),
                             .expected_revision_ = expected,
                             .changed_at_        = at(300)});
  };

  SECTION("a stale expectation is refused and nothing is written") {
    auto stale = replace({workspace_capability::filesystem_workspace_read, workspace_capability::filesystem_workspace_write}, 7U,
                         "019b0000-0000-7000-8000-000000000301");
    REQUIRE_FALSE(stale.has_value());
    CHECK(stale.error().code() == error_code::conflict);
    CHECK(scalar(fixture.database_path(), "select count(*) from workspace_grants") == 1);
    CHECK(scalar(fixture.database_path(), "select revision from workspace_grants where status = 'active'") == 1);
  }

  SECTION("zero asserts no active grant, which is false while one is held") {
    auto stale = replace({workspace_capability::filesystem_workspace_read}, 0U, "019b0000-0000-7000-8000-000000000302");
    REQUIRE_FALSE(stale.has_value());
    CHECK(stale.error().code() == error_code::conflict);
  }

  SECTION("restating the held set is achieved and advances nothing") {
    auto achieved = replace({workspace_capability::filesystem_workspace_read}, 1U, "019b0000-0000-7000-8000-000000000303");
    REQUIRE(achieved.has_value());
    CHECK(achieved->achieved_);
    CHECK(achieved->grant_.id_ == original_id);
    CHECK(achieved->grant_.revision_ == 1U);
    CHECK(scalar(fixture.database_path(), "select count(*) from workspace_grants") == 1);
  }

  SECTION("widening mints a new row, and returning to the old set relifecycles rather than accumulating") {
    auto widened = replace({workspace_capability::filesystem_workspace_read, workspace_capability::filesystem_workspace_write}, 1U,
                           "019b0000-0000-7000-8000-000000000304");
    INFO((widened ? std::string_view{} : widened.error().message()));
    REQUIRE(widened.has_value());
    CHECK_FALSE(widened->achieved_);
    CHECK(widened->grant_.id_ == "019b0000-0000-7000-8000-000000000304");
    CHECK(widened->grant_.revision_ == 1U);
    CHECK(widened->grant_.capabilities_ ==
          std::vector{workspace_capability::filesystem_workspace_read, workspace_capability::filesystem_workspace_write});
    // The replaced row is revoked, not edited: `workspace_grants_keep_identity`
    // refuses to touch `scopes_json`, which is what leaves it reusable below.
    CHECK(scalar(fixture.database_path(), std::format(R"sql(
select count(*) from workspace_grants
where id = '{}' and status = 'revoked' and revision = 2 and scopes_json = '["filesystem.workspace.read"]'
)sql",
                                                     original_id)) == 1);

    // Narrowing is the same call with fewer capabilities. The read-only row already
    // exists carrying exactly this set, so it returns to active at revision + 1 and
    // keeps its identity — the grant id is how a client tells a relifecycled grant
    // from a replaced one.
    auto narrowed = replace({workspace_capability::filesystem_workspace_read}, 1U, "019b0000-0000-7000-8000-000000000305");
    INFO((narrowed ? std::string_view{} : narrowed.error().message()));
    REQUIRE(narrowed.has_value());
    CHECK_FALSE(narrowed->achieved_);
    CHECK(narrowed->grant_.id_ == original_id);
    CHECK(narrowed->grant_.revision_ == 3U);
    CHECK(scalar(fixture.database_path(), "select count(*) from workspace_grants") == 2);
    CHECK(scalar(fixture.database_path(), "select count(*) from workspace_grants where status = 'active'") == 1);
    // The identity offered for the mint is untouched when a row was relifecycled.
    CHECK(scalar(fixture.database_path(),
                 "select count(*) from workspace_grants where id = '019b0000-0000-7000-8000-000000000305'") == 0);
  }

  SECTION("the durable validator, not the repository, decides what a legal set is") {
    // Write without read is shape-legal but violates the 0023 elevation rule, so the
    // insert trigger refuses it. The repository deliberately does not pre-screen this:
    // one authority owns the definition of a legal set.
    auto unelevated = replace({workspace_capability::filesystem_workspace_write}, 1U, "019b0000-0000-7000-8000-000000000306");
    REQUIRE_FALSE(unelevated.has_value());
    CHECK(scalar(fixture.database_path(), "select count(*) from workspace_grants where status = 'active'") == 1);
  }

  SECTION("git inspection alone is the one legal set without read") {
    auto inspection = replace({workspace_capability::git_local_read}, 1U, "019b0000-0000-7000-8000-000000000307");
    INFO((inspection ? std::string_view{} : inspection.error().message()));
    REQUIRE(inspection.has_value());
    CHECK(inspection->grant_.capabilities_ == std::vector{workspace_capability::git_local_read});
  }
}

TEST_CASE("grant revocation is wholesale, fenced, and idempotent on an already-empty subject",
          "[store][workspace][grant][revocation]") {
  using centurion::store::error_code;
  using centurion::store::workspace_capability;

  workspace_fixture fixture("grant-revocation");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  centurion::store::workspace_repository workspaces(database);
  auto                                   registered = workspaces.register_root(registration());
  REQUIRE(registered.has_value());
  const auto workspace_id = registration().id_;
  const auto owner        = registration().owner_principal_;

  auto stale = workspaces.revoke_grant(workspace_id, owner, 9U, at(400));
  REQUIRE_FALSE(stale.has_value());
  CHECK(stale.error().code() == error_code::conflict);

  auto revoked = workspaces.revoke_grant(workspace_id, owner, 1U, at(401));
  INFO((revoked ? std::string_view{} : revoked.error().message()));
  REQUIRE(revoked.has_value());
  CHECK_FALSE(revoked->achieved_);
  REQUIRE(revoked->grant_.has_value());
  CHECK_FALSE(revoked->grant_->active_);
  CHECK(revoked->grant_->revision_ == 2U);
  CHECK(revoked->grant_->revoked_at_ == at(401));
  // The revoked row keeps its set. That is why the 0023 downgrade refuses while any
  // widened row exists, active or not, and why re-granting can reuse this row.
  CHECK(revoked->grant_->capabilities_ == std::vector{workspace_capability::filesystem_workspace_read});

  // Repeating it is achieved, not a failure, and the expectation is now zero because
  // the subject holds no active grant.
  auto again = workspaces.revoke_grant(workspace_id, owner, 0U, at(402));
  REQUIRE(again.has_value());
  CHECK(again->achieved_);
  REQUIRE(again->grant_.has_value());
  CHECK(again->grant_->id_ == revoked->grant_->id_);
  CHECK(again->grant_->revision_ == 2U);
  CHECK(scalar(fixture.database_path(), "select count(*) from workspace_grants") == 1);

  // A subject that never held a grant is in the same end state, with nothing to report.
  auto stranger = workspaces.revoke_grant(workspace_id, "centurion:test:stranger", 0U, at(403));
  REQUIRE(stranger.has_value());
  CHECK(stranger->achieved_);
  CHECK_FALSE(stranger->grant_.has_value());
}

TEST_CASE("logical tool calls preserve normalized lineage and commit one terminal result",
          "[store][tool-call][repository][lineage]") {
  using centurion::store::error_code;
  using centurion::store::tool_call_attempt_outcome;
  using centurion::store::tool_call_attempt_state;
  using centurion::store::tool_call_status;

  workspace_fixture fixture("tool-call-terminal");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path());

  centurion::store::tool_call_repository calls(database);
  auto                                   request  = logical_call();
  auto                                   admitted = calls.admit(request);
  INFO((admitted ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  CHECK(admitted->status_ == tool_call_status::accepted);
  CHECK(admitted->tool_snapshot_id_ == snapshot.id_);
  REQUIRE(snapshot.authority_.has_value());
  CHECK(admitted->workspace_id_ == snapshot.authority_->workspace_id_);
  CHECK(admitted->workspace_revision_ == snapshot.authority_->workspace_revision_);
  CHECK(admitted->workspace_grant_id_ == snapshot.authority_->workspace_grant_id_);
  CHECK(admitted->grant_revision_ == snapshot.authority_->grant_revision_);
  CHECK(admitted->arguments_json_ == R"json({"length":32,"offset":4,"path":"src/main.cpp"})json");
  CHECK(admitted->arguments_sha256_.size() == 64U);
  CHECK(admitted->generation_ == 1U);

  auto replay        = request;
  replay.id_         = "019b0000-0000-7000-8000-000000000191";
  replay.started_at_ = at(999);
  auto replayed      = calls.admit(replay);
  REQUIRE(replayed.has_value());
  CHECK(replayed->id_ == request.id_);

  auto conflict               = replay;
  conflict.arguments_.length_ = 31U;
  auto rejected               = calls.admit(conflict);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::conflict);

  auto traversal                        = request;
  traversal.id_                         = "019b0000-0000-7000-8000-000000000193";
  traversal.call_key_                   = "workspace-read-traversal";
  traversal.arguments_.normalized_path_ = "src/../secrets";
  auto invalid_path                     = calls.admit(traversal);
  REQUIRE_FALSE(invalid_path.has_value());
  CHECK(invalid_path.error().code() == error_code::invalid_data);

  auto pending = calls.mark_pending(request.id_, 1U);
  REQUIRE(pending.has_value());
  CHECK(pending->status_ == tool_call_status::pending);
  auto attempt = calls.record_dispatch({
      .id_                     = "019b0000-0000-7000-8000-000000000192",
      .tool_call_id_           = request.id_,
      .expected_generation_    = 1U,
      .worker_id_              = "blocking-worker-1",
      .evidence_json_          = R"json({"queue":"accepted"})json",
      .dispatch_evidence_json_ = R"json({"generation":1,"state":"dispatched"})json",
      .started_at_             = at(203),
  });
  REQUIRE(attempt.has_value());
  CHECK(attempt->ordinal_ == 1U);
  CHECK(attempt->state_ == tool_call_attempt_state::dispatched);

  auto oversized =
      calls.succeed(request.id_, attempt->id_, 1U,
                    R"json({"content":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"})json", at(204));
  REQUIRE_FALSE(oversized.has_value());
  CHECK(oversized.error().code() == error_code::invalid_data);

  constexpr std::string_view result_json = R"json({"content":"alpha","normalized_path":"src/main.cpp"})json";
  auto                       completed   = calls.succeed(request.id_, attempt->id_, 1U, result_json, at(204));
  REQUIRE(completed.has_value());
  CHECK(completed->status_ == tool_call_status::succeeded);
  CHECK(completed->result_json_ == std::optional{std::string(result_json)});
  REQUIRE(completed->result_sha256_.has_value());
  CHECK(completed->result_sha256_->size() == 64U);
  CHECK(completed->completed_at_ == at(204));

  auto session_calls = calls.for_session(snapshot.session_id_);
  REQUIRE(session_calls.has_value());
  REQUIRE(session_calls->size() == 1U);
  CHECK(session_calls->front().id_ == completed->id_);
  CHECK(session_calls->front().result_json_ == completed->result_json_);

  auto terminal_replay = calls.admit(replay);
  REQUIRE(terminal_replay.has_value());
  CHECK(terminal_replay->status_ == tool_call_status::succeeded);
  CHECK(terminal_replay->result_json_ == completed->result_json_);

  auto history = calls.attempts(request.id_);
  REQUIRE(history.has_value());
  REQUIRE(history->size() == 1U);
  CHECK(history->front().state_ == tool_call_attempt_state::completed);
  CHECK(history->front().outcome_ == tool_call_attempt_outcome::succeeded);

  auto duplicate = calls.succeed(request.id_, attempt->id_, 1U, R"json({"content":"changed"})json", at(205));
  REQUIRE_FALSE(duplicate.has_value());
  CHECK(duplicate.error().code() == error_code::conflict);
  CHECK_FALSE(calls.fence_generation(request.id_, 1U, at(205)).has_value());
  CHECK(execute(fixture.database_path(), R"sql(
update tool_calls set result_json = '{"content":"changed"}'
where id = '019b0000-0000-7000-8000-000000000190';
)sql") == SQLITE_CONSTRAINT);
  CHECK(execute(fixture.database_path(), R"sql(
update tool_call_attempts set evidence_json = '{"queue":"changed"}'
where id = '019b0000-0000-7000-8000-000000000192';
)sql") == SQLITE_CONSTRAINT);
}

TEST_CASE("generation fences stale completion and retention preserves live replay lineage",
          "[store][tool-call][repository][generation][retention][migration]") {
  using centurion::store::error_code;
  using centurion::store::tool_call_attempt_outcome;
  using centurion::store::tool_call_attempt_state;
  using centurion::store::tool_call_retention;
  using centurion::store::tool_call_status;

  workspace_fixture fixture("tool-call-fence");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  std::ignore = seed_tool_lineage(database, fixture.database_path());

  centurion::store::tool_call_repository calls(database);
  const auto                             request = logical_call();
  REQUIRE(calls.admit(request).has_value());
  REQUIRE(calls.mark_pending(request.id_, 1U).has_value());
  auto attempt = calls.record_dispatch({
      .id_                     = "019b0000-0000-7000-8000-000000000192",
      .tool_call_id_           = request.id_,
      .expected_generation_    = 1U,
      .worker_id_              = std::nullopt,
      .evidence_json_          = R"json({"queue":"accepted"})json",
      .dispatch_evidence_json_ = R"json({"generation":1})json",
      .started_at_             = at(203),
  });
  REQUIRE(attempt.has_value());

  auto fenced = calls.fence_generation(request.id_, 1U, at(204));
  REQUIRE(fenced.has_value());
  CHECK(fenced->generation_ == 2U);
  CHECK(fenced->status_ == tool_call_status::dispatched);
  auto history = calls.attempts(request.id_);
  REQUIRE(history.has_value());
  REQUIRE(history->size() == 1U);
  CHECK(history->front().state_ == tool_call_attempt_state::ambiguous);
  CHECK(history->front().outcome_ == tool_call_attempt_outcome::ambiguous);
  CHECK(history->front().error_class_ == std::optional<std::string>{"generation_fenced"});

  auto stale = calls.succeed(request.id_, attempt->id_, 1U, R"json({"content":"late"})json", at(205));
  REQUIRE_FALSE(stale.has_value());
  CHECK(stale.error().code() == error_code::conflict);
  auto failed = calls.fail(request.id_, std::nullopt, 2U, R"json({"code":"ambiguous_dispatch"})json",
                           tool_call_attempt_outcome::ambiguous, std::nullopt, at(206));
  REQUIRE(failed.has_value());
  CHECK(failed->status_ == tool_call_status::failed);
  CHECK(failed->generation_ == 2U);
  CHECK(failed->retention_ == tool_call_retention::retained);

  auto held = calls.set_audit_hold(request.id_, true);
  INFO((held ? std::string_view{} : held.error().message()));
  REQUIRE(held.has_value());
  CHECK(held->audit_hold_);
  CHECK_FALSE(
      calls.advance_retention(request.id_, tool_call_retention::retained, tool_call_retention::archive_eligible).has_value());
  REQUIRE(calls.set_audit_hold(request.id_, false).has_value());
  auto live = calls.advance_retention(request.id_, tool_call_retention::retained, tool_call_retention::archive_eligible);
  REQUIRE_FALSE(live.has_value());
  CHECK(live.error().code() == error_code::conflict);
  CHECK(execute(fixture.database_path(), R"sql(
update agent_sessions set status = 'completed', completed_at = 207
where id = '019b0000-0000-7000-8000-000000000170';
)sql") == SQLITE_OK);
  auto live_run = calls.advance_retention(request.id_, tool_call_retention::retained, tool_call_retention::archive_eligible);
  REQUIRE_FALSE(live_run.has_value());
  CHECK(live_run.error().code() == error_code::conflict);
  CHECK(execute(fixture.database_path(), R"sql(
update workflow_runs
set status = 'completed', result_json = '{}', completed_at = 208, updated_at = 208
where id = '019b0000-0000-7000-8000-000000000110';
)sql") == SQLITE_OK);
  auto eligible = calls.advance_retention(request.id_, tool_call_retention::retained, tool_call_retention::archive_eligible);
  REQUIRE(eligible.has_value());
  CHECK(eligible->retention_ == tool_call_retention::archive_eligible);
  CHECK(execute(fixture.database_path(), R"sql(
update tool_calls
set retention_status = 'archived', audit_hold = 1
where id = '019b0000-0000-7000-8000-000000000190';
)sql") == SQLITE_CONSTRAINT);
  auto preserved = calls.get(request.id_);
  REQUIRE(preserved.has_value());
  REQUIRE(preserved->has_value());
  CHECK((**preserved).retention_ == tool_call_retention::archive_eligible);
  CHECK_FALSE((**preserved).audit_hold_);
  REQUIRE(calls.set_audit_hold(request.id_, true).has_value());
  CHECK_FALSE(
      calls.advance_retention(request.id_, tool_call_retention::archive_eligible, tool_call_retention::archived).has_value());
  REQUIRE(calls.set_audit_hold(request.id_, false).has_value());
  auto archived = calls.advance_retention(request.id_, tool_call_retention::archive_eligible, tool_call_retention::archived);
  REQUIRE(archived.has_value());
  CHECK(archived->retention_ == tool_call_retention::archived);
  CHECK_FALSE(calls.set_audit_hold(request.id_, true).has_value());
  CHECK(execute(fixture.database_path(), R"sql(
delete from tool_calls where id = '019b0000-0000-7000-8000-000000000190';
)sql") == SQLITE_CONSTRAINT);
}

TEST_CASE("workspace tool migration downgrades to 0010 and reapplies without prior data loss", "[store][workspace][migration]") {
  workspace_fixture fixture("migration");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);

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
               "'tool_calls_require_explicit_retention_delete', 'tool_calls_validate_retention_update', "
               "'agent_tool_snapshots_validate_context_principal', "
               "'agent_tool_snapshot_entries_validate_exact_authority')") == 8);
  // Refused, but by a different constraint than it once was. Migration 0026 admits the write
  // capability into this column; what refuses this row now is 0026's coupling, because a write
  // definition claiming `idempotent_read` is exactly the shape that would dispatch outside the
  // consent gate. No correctly coupled write definition is inserted here on purpose: 0026's
  // downgrade refuses to narrow the column while one exists, and this case downgrades to 0010.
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

  REQUIRE(**migrator.revert(database) == 27);
  REQUIRE(**migrator.revert(database) == 26);
  REQUIRE(**migrator.revert(database) == 25);
  REQUIRE(**migrator.revert(database) == 24);
  REQUIRE(**migrator.revert(database) == 23);

  REQUIRE(**migrator.revert(database) == 22);
  REQUIRE(**migrator.revert(database) == 21);
  REQUIRE(**migrator.revert(database) == 20);
  REQUIRE(**migrator.revert(database) == 19);
  auto reverted_checkpoint_authority = migrator.revert(database);
  REQUIRE(reverted_checkpoint_authority.has_value());
  REQUIRE(reverted_checkpoint_authority->has_value());
  CHECK(**reverted_checkpoint_authority == 18);
  auto reverted_admission_lineage = migrator.revert(database);
  REQUIRE(reverted_admission_lineage.has_value());
  REQUIRE(reverted_admission_lineage->has_value());
  CHECK(**reverted_admission_lineage == 17);

  auto reverted_generalized = migrator.revert(database);
  REQUIRE(reverted_generalized.has_value());
  REQUIRE(reverted_generalized->has_value());
  CHECK(**reverted_generalized == 16);

  auto reverted_model_selection = migrator.revert(database);
  REQUIRE(reverted_model_selection.has_value());
  REQUIRE(reverted_model_selection->has_value());
  CHECK(**reverted_model_selection == 15);

  auto reverted_workflow_context = migrator.revert(database);
  REQUIRE(reverted_workflow_context.has_value());
  REQUIRE(reverted_workflow_context->has_value());
  CHECK(**reverted_workflow_context == 14);

  auto reverted_authority = migrator.revert(database);
  REQUIRE(reverted_authority.has_value());
  REQUIRE(reverted_authority->has_value());
  CHECK(**reverted_authority == 13);
  CHECK(scalar(fixture.database_path(), "select count(*) from sqlite_schema where type = 'trigger' and name in "
                                        "('agent_tool_snapshots_validate_context_principal', "
                                        "'agent_tool_snapshot_entries_validate_exact_authority')") == 0);

  REQUIRE(migrator.run(database).value() == 15U);
  CHECK(scalar(fixture.database_path(), "select count(*) from sqlite_schema where type = 'trigger' and name in "
                                        "('agent_tool_snapshots_validate_context_principal', "
                                        "'agent_tool_snapshot_entries_validate_exact_authority')") == 2);

  REQUIRE(**migrator.revert(database) == 27);
  REQUIRE(**migrator.revert(database) == 26);
  REQUIRE(**migrator.revert(database) == 25);
  REQUIRE(**migrator.revert(database) == 24);
  REQUIRE(**migrator.revert(database) == 23);

  REQUIRE(**migrator.revert(database) == 22);
  REQUIRE(**migrator.revert(database) == 21);
  REQUIRE(**migrator.revert(database) == 20);
  REQUIRE(**migrator.revert(database) == 19);
  auto reverted_checkpoint_authority_again = migrator.revert(database);
  REQUIRE(reverted_checkpoint_authority_again.has_value());
  REQUIRE(reverted_checkpoint_authority_again->has_value());
  CHECK(**reverted_checkpoint_authority_again == 18);
  auto reverted_admission_lineage_again = migrator.revert(database);
  REQUIRE(reverted_admission_lineage_again.has_value());
  REQUIRE(reverted_admission_lineage_again->has_value());
  CHECK(**reverted_admission_lineage_again == 17);

  auto reverted_generalized_again = migrator.revert(database);
  REQUIRE(reverted_generalized_again.has_value());
  REQUIRE(reverted_generalized_again->has_value());
  CHECK(**reverted_generalized_again == 16);

  auto reverted_model_selection_again = migrator.revert(database);
  REQUIRE(reverted_model_selection_again.has_value());
  REQUIRE(reverted_model_selection_again->has_value());
  CHECK(**reverted_model_selection_again == 15);

  auto reverted_workflow_context_again = migrator.revert(database);
  REQUIRE(reverted_workflow_context_again.has_value());
  REQUIRE(reverted_workflow_context_again->has_value());
  CHECK(**reverted_workflow_context_again == 14);

  auto reverted_authority_again = migrator.revert(database);
  REQUIRE(reverted_authority_again.has_value());
  REQUIRE(reverted_authority_again->has_value());
  CHECK(**reverted_authority_again == 13);

  auto reverted_retention = migrator.revert(database);
  REQUIRE(reverted_retention.has_value());
  REQUIRE(reverted_retention->has_value());
  CHECK(**reverted_retention == 12);
  CHECK(scalar(fixture.database_path(), "select count(*) from sqlite_schema where type = 'trigger' and name = "
                                        "'tool_calls_validate_retention_update'") == 0);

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

  REQUIRE(migrator.run(database).value() == 17U);
  CHECK(scalar(fixture.database_path(),
               "select count(*) from sqlite_schema where type = 'table' and name in "
               "('workspaces', 'workspace_grants', 'console_session_workspaces', 'tool_definitions', "
               "'agent_tool_snapshots', 'agent_tool_snapshot_entries', 'tool_calls', 'tool_call_attempts')") == 8);
  CHECK(scalar(fixture.database_path(), "select count(*) from workspaces") == 0);
  CHECK(scalar(fixture.database_path(), "select count(*) from sqlite_schema where type = 'trigger' and name = "
                                        "'tool_calls_validate_retention_update'") == 1);
  CHECK(scalar(fixture.database_path(), "select count(*) from sqlite_schema where type = 'trigger' and name in "
                                        "('agent_tool_snapshots_validate_context_principal', "
                                        "'agent_tool_snapshot_entries_validate_exact_authority')") == 2);
}

namespace {

// Inserts a grant carrying an arbitrary scopes_json, bypassing register_root, which hard-codes the read-only literal.
auto insert_grant(const std::filesystem::path& path, std::string_view suffix, std::string_view principal,
                  std::string_view scopes) -> int {
  const auto sql = std::format(R"sql(
insert into workspace_grants (id, workspace_id, principal, scopes_json, revision, status, created_at)
values ('019b0000-0000-7000-8000-0000000009{}', '019b0000-0000-7000-8000-000000000001', '{}', '{}', 1, 'active', 300);
)sql",
                               suffix, principal, scopes);
  UNSCOPED_INFO(sql);
  return execute(path, sql);
}

auto migrated_workspace(const workspace_fixture& fixture, centurion::store::database& database,
                        const centurion::store::migrator& migrator) -> void {
  REQUIRE(migrator.run(database).value() == 27U);
  centurion::store::console_repository consoles(database);
  REQUIRE(consoles
              .create_session(centurion::store::new_console_session{
                  .id_              = "019b0000-0000-7000-8000-000000000010",
                  .owner_principal_ = "centurion:test:owner",
                  .title_           = std::nullopt,
                  .created_at_      = at(101),
              })
              .has_value());
  centurion::store::workspace_repository repository(database);
  REQUIRE(repository.register_root(registration()).has_value());
  // register_root still writes exactly the migration-0011 read-only literal.
  CHECK(scalar(fixture.database_path(), R"sql(
select count(*) from workspace_grants where scopes_json = '["filesystem.workspace.read"]'
)sql") == 1);
}

} // namespace

TEST_CASE("migration 0023 admits validated capability sets and rejects malformed ones",
          "[store][workspace][migration][capability-set]") {
  workspace_fixture fixture("capability-set");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  migrated_workspace(fixture, database, migrator);

  struct capability_case {
    std::string_view description_;
    std::string_view scopes_;
    int              expected_;
  };

  // The vocabulary is the closed set registered in docs/gap-analysis.md; git.local.write is deliberately excluded.
  static constexpr auto cases = std::array{
      capability_case{"read-only literal", R"(["filesystem.workspace.read"])", SQLITE_OK},
      capability_case{"read and write", R"(["filesystem.workspace.read","filesystem.workspace.write"])", SQLITE_OK},
      capability_case{"complete vocabulary",
                      R"(["filesystem.workspace.read","filesystem.workspace.write","git.local.read","process.build",)"
                      R"("process.project_script","process.test"])",
                      SQLITE_OK},
      capability_case{"git inspection needs no read elevation", R"(["git.local.read"])", SQLITE_OK},
      capability_case{"not json", "filesystem.workspace.read", SQLITE_CONSTRAINT},
      capability_case{"object rather than array", R"({"a":1})", SQLITE_CONSTRAINT},
      capability_case{"empty set", "[]", SQLITE_CONSTRAINT},
      capability_case{"misspelled capability", R"(["filesystem.workspace.raed"])", SQLITE_CONSTRAINT},
      capability_case{"capability outside the vocabulary", R"(["git.remote.push"])", SQLITE_CONSTRAINT},
      capability_case{"git.local.write is out of scope",
                      R"(["filesystem.workspace.read","git.local.write"])", SQLITE_CONSTRAINT},
      capability_case{"numeric element", "[1]", SQLITE_CONSTRAINT},
      capability_case{"json null element", R"(["filesystem.workspace.read",null])", SQLITE_CONSTRAINT},
      capability_case{"nested array element", R"(["filesystem.workspace.read",["x"]])", SQLITE_CONSTRAINT},
      capability_case{"duplicate element",
                      R"(["filesystem.workspace.read","filesystem.workspace.read"])", SQLITE_CONSTRAINT},
      capability_case{"unsorted", R"(["filesystem.workspace.write","filesystem.workspace.read"])", SQLITE_CONSTRAINT},
      capability_case{"non-minified rendering", R"([ "filesystem.workspace.read" ])", SQLITE_CONSTRAINT},
      capability_case{"write without read", R"(["filesystem.workspace.write"])", SQLITE_CONSTRAINT},
      capability_case{"process without read", R"(["process.build"])", SQLITE_CONSTRAINT},
      capability_case{"git and process without read", R"(["git.local.read","process.build"])", SQLITE_CONSTRAINT},
  };

  auto ordinal = 0;
  for (const auto& scenario : cases) {
    ordinal += 1;
    INFO(scenario.description_);
    CHECK(insert_grant(fixture.database_path(), std::format("{:02}", ordinal),
                       std::format("centurion:test:principal-{}", ordinal), scenario.scopes_) == scenario.expected_);
  }
}

TEST_CASE("migration 0023 downgrade refuses while a widened grant exists and preserves it",
          "[store][workspace][migration][capability-set]") {
  workspace_fixture fixture("capability-set-refusal");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  migrated_workspace(fixture, database, migrator);

  REQUIRE(insert_grant(fixture.database_path(), "01", "centurion:test:writer",
                       R"(["filesystem.workspace.read","filesystem.workspace.write"])") == SQLITE_OK);

  REQUIRE(**migrator.revert(database) == 27);
  REQUIRE(**migrator.revert(database) == 26);
  REQUIRE(**migrator.revert(database) == 25);
  REQUIRE(**migrator.revert(database) == 24);

  const auto refused = migrator.revert(database);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == centurion::store::error_code::sqlite);

  // The refusal changes nothing: the widened row, the widened schema, and the applied version all survive.
  CHECK(scalar(fixture.database_path(), R"sql(
select count(*) from workspace_grants where scopes_json = '["filesystem.workspace.read","filesystem.workspace.write"]'
)sql") == 1);
  CHECK(scalar(fixture.database_path(), "select count(*) from workspace_grants") == 2);
  CHECK(scalar(fixture.database_path(), "select count(*) from sqlite_schema where type = 'trigger' and name = "
                                        "'workspace_grants_validate_capability_set'") == 1);
  CHECK(scalar(fixture.database_path(), "select count(*) from _sqlx_migrations where version = 23") == 1);
}

TEST_CASE("migration 0023 downgrades and reapplies without losing read-only grants",
          "[store][workspace][migration][capability-set]") {
  workspace_fixture fixture("capability-set-round-trip");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  migrated_workspace(fixture, database, migrator);

  REQUIRE(**migrator.revert(database) == 27);
  REQUIRE(**migrator.revert(database) == 26);
  REQUIRE(**migrator.revert(database) == 25);
  REQUIRE(**migrator.revert(database) == 24);
  REQUIRE(**migrator.revert(database) == 23);

  // The migration-0011 single-literal CHECK is back, so no widened row can be written.
  CHECK(scalar(fixture.database_path(), "select count(*) from sqlite_schema where type = 'trigger' and name = "
                                        "'workspace_grants_validate_capability_set'") == 0);
  CHECK(insert_grant(fixture.database_path(), "02", "centurion:test:writer",
                     R"(["filesystem.workspace.read","filesystem.workspace.write"])") == SQLITE_CONSTRAINT);
  CHECK(scalar(fixture.database_path(), R"sql(
select count(*) from workspace_grants where scopes_json = '["filesystem.workspace.read"]'
)sql") == 1);
  CHECK(scalar(fixture.database_path(), "select count(*) from sqlite_schema where type = 'trigger' and name in "
                                        "('workspace_grants_keep_identity', 'workspace_grants_validate_transition')") == 2);
  CHECK(scalar(fixture.database_path(), "select count(*) from sqlite_schema where type = 'index' and name = "
                                        "'workspace_grants_one_active_principal_idx'") == 1);

  REQUIRE(migrator.run(database).value() == 5U);

  // Reapplying restores the widened authority and preserves the surviving grant untouched.
  CHECK(scalar(fixture.database_path(), R"sql(
select count(*) from workspace_grants where scopes_json = '["filesystem.workspace.read"]' and revision = 1
)sql") == 1);
  CHECK(insert_grant(fixture.database_path(), "03", "centurion:test:writer",
                     R"(["filesystem.workspace.read","filesystem.workspace.write"])") == SQLITE_OK);
}

// Reaching the column CHECK at all requires removing the trigger. A BEFORE INSERT trigger fires ahead of column
// constraints, so with workspace_grants_validate_capability_set installed every malformed insert aborts inside the
// trigger and no column CHECK is ever evaluated -- which is why the 19-case acceptance matrix above, though it
// covers the shapes the CHECK screens, never actually exercises the CHECK. Dropping exactly that trigger is not a
// contrivance: it is the failure mode the CHECK exists to survive, a later migration retiring or narrowing the
// trigger. Everything else here is the schema migration 0023 shipped, so what the CHECK is shown doing is what it
// would do as the last line of defence.
TEST_CASE("migration 0023 column CHECK backstops the capability-set trigger", "[store][workspace][migration][capability-set]") {
  workspace_fixture fixture("capability-set-check-backstop");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  migrated_workspace(fixture, database, migrator);

  REQUIRE(execute(fixture.database_path(), "drop trigger workspace_grants_validate_capability_set;") == SQLITE_OK);
  REQUIRE(scalar(fixture.database_path(), "select count(*) from sqlite_schema where type = 'trigger' and name = "
                                          "'workspace_grants_validate_capability_set'") == 0);

  struct check_case {
    std::string_view description_;
    std::string_view scopes_;
    int              expected_;
  };

  // The CHECK decides shape only: well-formed JSON, an array of one to six elements, minified canonical rendering.
  // Membership, ordering, uniqueness, and read elevation are the dropped trigger's, so those rows are admitted
  // here. The admitted half is as load-bearing as the refused half -- it is the residual exposure a narrowed
  // trigger would leave, stated rather than assumed.
  static constexpr auto cases = std::array{
      check_case{"not json is refused as a constraint violation", "filesystem.workspace.read", SQLITE_CONSTRAINT},
      check_case{"json scalar rather than array", R"("filesystem.workspace.read")", SQLITE_CONSTRAINT},
      check_case{"object rather than array", R"({"a":1})", SQLITE_CONSTRAINT},
      check_case{"empty set", "[]", SQLITE_CONSTRAINT},
      check_case{"seven elements exceeds the closed vocabulary", R"(["a","b","c","d","e","f","g"])", SQLITE_CONSTRAINT},
      check_case{"non-minified rendering", R"([ "filesystem.workspace.read" ])", SQLITE_CONSTRAINT},
      check_case{"shape-legal, outside the vocabulary: trigger territory", R"(["git.remote.push"])", SQLITE_OK},
      check_case{"shape-legal, unsorted: trigger territory", R"(["filesystem.workspace.write","filesystem.workspace.read"])",
                 SQLITE_OK},
      check_case{"shape-legal, duplicated: trigger territory", R"(["filesystem.workspace.read","filesystem.workspace.read"])",
                 SQLITE_OK},
      check_case{"shape-legal, unelevated: trigger territory", R"(["filesystem.workspace.write"])", SQLITE_OK},
  };

  auto ordinal = 20;
  for (const auto& scenario : cases) {
    ordinal += 1;
    INFO(scenario.description_);
    CHECK(insert_grant(fixture.database_path(), std::format("{:02}", ordinal),
                       std::format("centurion:test:principal-{}", ordinal), scenario.scopes_) == scenario.expected_);
  }
}

// Migration 0023 guards its JSON calls two ways, and the comments on them read as a contradiction: the column
// CHECK's own guard leans on `and` short-circuiting around json_type, while the trigger wraps every JSON call in a
// CASE on the stated grounds that short-circuiting is a planner optimization rather than a guarantee. This pins
// what the pinned SQLite actually does, so neither guard gets "fixed" into the other's style on a guess.
//
// Both guards short-circuit here. The CHECK's does, which is why its `and` is safe. The trigger's does too --
// stripping its CASE wrappers still yields the trigger's own abort rather than a bare malformed-JSON error -- so
// the wrappers are redundancy against a planner that flattens the json_each subquery into a co-routine set up
// before the guard is tested, not a workaround for one that does. Redundancy is the right call for a schema
// constraint, but the distinction matters: if a future SQLite makes the unwrapped form raise, the second
// expectation below flips to SQLITE_ERROR and says so directly.
TEST_CASE("migration 0023 JSON guards short-circuit in both the CHECK and the trigger WHEN",
          "[store][workspace][migration][capability-set]") {
  workspace_fixture fixture("capability-set-short-circuit");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  migrated_workspace(fixture, database, migrator);

  REQUIRE(execute(fixture.database_path(), "drop trigger workspace_grants_validate_capability_set;") == SQLITE_OK);

  // The CHECK alone. A constraint violation rather than SQLITE_ERROR is the short circuit being observed: an
  // evaluated json_type over a non-JSON value raises, and nothing here caught such a raise.
  CHECK(insert_grant(fixture.database_path(), "31", "centurion:test:short-circuit-check", "not json at all") ==
        SQLITE_CONSTRAINT);

  // The trigger's guard with the CASE wrappers stripped, over the same table and the same input. The trigger's own
  // abort wins, so the leading json_valid disjunct did protect the json_each subquery behind it.
  REQUIRE(execute(fixture.database_path(), R"sql(
create trigger workspace_grants_probe_unwrapped
before insert on workspace_grants
when
  json_valid(new.scopes_json) is not 1
  or json_type(new.scopes_json) is not 'array'
  or json_array_length(new.scopes_json) not between 1 and 6
  or new.scopes_json is not (
    select json_group_array(value)
    from (select distinct value from json_each(new.scopes_json) order by value) as sorted
  )
begin
  select raise(abort, 'unwrapped probe');
end;
)sql") == SQLITE_OK);
  CHECK(insert_grant(fixture.database_path(), "32", "centurion:test:short-circuit-trigger", "not json at all") ==
        SQLITE_CONSTRAINT);
}

namespace {

constexpr std::string_view second_definition_id     = "019e0000-0000-7000-8000-000000000002";
constexpr std::string_view second_definition_sha256 = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

// Inserts a tool definition directly, bypassing tool_registry_repository::reconcile, which compiles exactly one
// definition and would never offer an effect class or capability other than the read tool's.
auto insert_definition(const std::filesystem::path& path, std::string_view id, std::string_view name,
                       std::string_view effect, std::string_view capability, std::string_view digest) -> int {
  const auto sql = std::format(R"sql(
insert into tool_definitions (
  id, name, version, effect_class, capability, arguments_schema_json,
  result_schema_json, implementation_version, definition_sha256, limits_json, created_at
) values ('{}', '{}', 1, '{}', '{}', '{{}}', '{{}}', 'test', '{}', '{{}}', 300);
)sql",
                               id, name, effect, capability, digest);
  UNSCOPED_INFO(sql);
  return execute(path, sql);
}

// Presents a second tool on the already-admitted snapshot at ordinal 2. Under migration 0013/0014 this was refused
// outright by three literal disjuncts; under 0024 only the parent snapshot's authority is required.
auto present_second_tool(const std::filesystem::path& path, std::string_view effect) -> int {
  REQUIRE(insert_definition(path, second_definition_id, "workspace.probe.v1", effect, "filesystem.workspace.read",
                            second_definition_sha256) == SQLITE_OK);
  return execute(path, std::format(R"sql(
insert into agent_tool_snapshot_entries (snapshot_id, ordinal, tool_definition_id, definition_sha256)
values ('019b0000-0000-7000-8000-000000000180', 2, '{}', '{}');
)sql",
                                   second_definition_id, second_definition_sha256));
}

// Records a call against the second tool. Written as raw SQL because tool_call_repository::admit compiles the read
// tool's arguments and would never name another definition.
auto insert_second_tool_call(const std::filesystem::path& path, std::string_view name, std::string_view effect) -> int {
  const auto sql = std::format(R"sql(
insert into tool_calls (
  id, session_id, model_attempt_id, call_key, tool_definition_id, tool_snapshot_id, tool_name,
  workspace_id, workspace_revision, workspace_grant_id, grant_revision, effect_class, capability,
  status, arguments_json, arguments_sha256, authorization_json, reconciliation_policy_json, started_at
) values (
  '019b0000-0000-7000-8000-000000000191', '019b0000-0000-7000-8000-000000000170',
  '019b0000-0000-7000-8000-000000000171', 'provider-call-2', '{}',
  '019b0000-0000-7000-8000-000000000180', '{}', '019b0000-0000-7000-8000-000000000001', 1,
  '019b0000-0000-7000-8000-000000000002', 1, '{}', 'filesystem.workspace.read',
  'tool_call_accepted', '{{}}', 'cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc',
  '{{}}', '{{}}', 310
);
)sql",
                               second_definition_id, name, effect);
  UNSCOPED_INFO(sql);
  return execute(path, sql);
}

auto refusal_message(const centurion::store::migrator& migrator, centurion::store::database& database) -> std::string {
  // 0025 and 0026 sit above the refusing migration. Neither refuses for the fixtures that
  // call this — none registers a write capability — so both are stepped past to put 0024's
  // own downgrade at the head where the next revert reaches it.
  REQUIRE(**migrator.revert(database) == 27);
  REQUIRE(**migrator.revert(database) == 26);
  REQUIRE(**migrator.revert(database) == 25);
  const auto refused = migrator.revert(database);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == centurion::store::error_code::sqlite);
  return std::string{refused.error().message()};
}

} // namespace

TEST_CASE("migration 0024 admits the three effect classes under the read capability",
          "[store][workspace][migration][effect-class]") {
  workspace_fixture fixture("effect-class");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);

  struct definition_case {
    std::string_view description_;
    std::string_view effect_;
    std::string_view capability_;
    int              expected_;
  };

  // The vocabulary is the closed set ADR-0040 records, asserted here under the read capability alone. The write
  // capability that 0024 refused outright is now admitted by 0026 under exactly one effect class; that pairing has
  // its own case below rather than being folded in here, because the two migrations enforce different rules.
  static constexpr auto cases = std::array{
      definition_case{"the pre-existing class", "idempotent_read", "filesystem.workspace.read", SQLITE_OK},
      definition_case{"conditional mutation", "conditional_mutation", "filesystem.workspace.read", SQLITE_OK},
      definition_case{"opaque effect", "opaque_effect", "filesystem.workspace.read", SQLITE_OK},
      definition_case{"outside the vocabulary", "destructive_write", "filesystem.workspace.read", SQLITE_CONSTRAINT},
      definition_case{"misspelled class", "conditional_mutaton", "filesystem.workspace.read", SQLITE_CONSTRAINT},
      definition_case{"wrong case", "Conditional_Mutation", "filesystem.workspace.read", SQLITE_CONSTRAINT},
      definition_case{"empty class", "", "filesystem.workspace.read", SQLITE_CONSTRAINT},
      definition_case{"padded class", " opaque_effect", "filesystem.workspace.read", SQLITE_CONSTRAINT},
  };

  auto ordinal = 0;
  for (const auto& scenario : cases) {
    ordinal += 1;
    INFO(scenario.description_);
    CHECK(insert_definition(fixture.database_path(), std::format("019e0000-0000-7000-8000-0000000001{:02}", ordinal),
                            std::format("workspace.case_{}.v1", ordinal), scenario.effect_, scenario.capability_,
                            std::format("{:0>64}", ordinal)) == scenario.expected_);
  }
}

TEST_CASE("migration 0024 admits a multi-tool snapshot and a second tool name on a call",
          "[store][workspace][migration][effect-class]") {
  workspace_fixture fixture("multi-tool");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path());
  REQUIRE(snapshot.authority_.has_value());

  // Ordinal 2 with a definition that is neither the pinned id nor the pinned digest. The 0013/0014 guard refused all
  // three; the 0024 guard keeps only the authority half, which this snapshot satisfies. Note the parent's
  // snapshot_sha256 is now stale -- that is a read-path digest, not a schema constraint, and no schema rule pins it.
  CHECK(present_second_tool(fixture.database_path(), "conditional_mutation") == SQLITE_OK);
  CHECK(scalar(fixture.database_path(), "select count(*) from agent_tool_snapshot_entries where snapshot_id = "
                                        "'019b0000-0000-7000-8000-000000000180'") == 2);

  // Both widened tool_calls columns at once, on real lineage rather than with a trigger dropped.
  CHECK(insert_second_tool_call(fixture.database_path(), "workspace.probe.v1", "conditional_mutation") == SQLITE_OK);
  CHECK(scalar(fixture.database_path(), "select count(*) from tool_calls where tool_name = 'workspace.probe.v1' "
                                        "and effect_class = 'conditional_mutation'") == 1);
}

TEST_CASE("migration 0024 keeps the call bound to its definition after widening",
          "[store][workspace][migration][effect-class]") {
  workspace_fixture fixture("multi-tool-lineage");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  REQUIRE(seed_tool_lineage(database, fixture.database_path()).authority_.has_value());
  REQUIRE(present_second_tool(fixture.database_path(), "conditional_mutation") == SQLITE_OK);

  // Widening the CHECKs did not make either column free-floating. tool_calls_validate_lineage still requires both to
  // equal the referenced definition's, so a call may not claim a class or a name the registry does not record for it.
  CHECK(insert_second_tool_call(fixture.database_path(), "workspace.probe.v1", "opaque_effect") == SQLITE_CONSTRAINT);
  CHECK(insert_second_tool_call(fixture.database_path(), "workspace.probe.v1", "idempotent_read") == SQLITE_CONSTRAINT);
  CHECK(insert_second_tool_call(fixture.database_path(), "workspace.read_file.v1", "conditional_mutation") ==
        SQLITE_CONSTRAINT);
  CHECK(scalar(fixture.database_path(), "select count(*) from tool_calls") == 0);

  // The bound the CHECK does own is length. 129 bytes is refused whatever the registry says.
  CHECK(insert_second_tool_call(fixture.database_path(), std::string(129, 'a'), "conditional_mutation") ==
        SQLITE_CONSTRAINT);
}

TEST_CASE("migration 0024 downgrade refuses each widened pin and changes nothing",
          "[store][workspace][migration][effect-class]") {
  workspace_fixture fixture("effect-class-refusal");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);

  // Each section produces exactly one widened shape and reads back the diagnostic that names it. The sections are
  // reachable one at a time because the down migration checks the two unclearable tool_calls pins before the two
  // clearable ones, so a widened call is not masked by the definition it necessarily implies.

  SECTION("tool_calls.effect_class names durable audit evidence") {
    REQUIRE(seed_tool_lineage(database, fixture.database_path()).authority_.has_value());
    REQUIRE(present_second_tool(fixture.database_path(), "conditional_mutation") == SQLITE_OK);
    REQUIRE(insert_second_tool_call(fixture.database_path(), "workspace.probe.v1", "conditional_mutation") == SQLITE_OK);
    const auto message = refusal_message(migrator, database);
    INFO(message);
    CHECK(message.find("tool_calls.effect_class") != std::string::npos);
    CHECK(message.find("cannot be cleared") != std::string::npos);
    CHECK(scalar(fixture.database_path(), "select count(*) from tool_calls") == 1);
  }

  SECTION("tool_calls.tool_name names durable audit evidence") {
    // The same second tool at the unwidened class, so only the name pin is violated.
    REQUIRE(seed_tool_lineage(database, fixture.database_path()).authority_.has_value());
    REQUIRE(present_second_tool(fixture.database_path(), "idempotent_read") == SQLITE_OK);
    REQUIRE(insert_second_tool_call(fixture.database_path(), "workspace.probe.v1", "idempotent_read") == SQLITE_OK);
    const auto message = refusal_message(migrator, database);
    INFO(message);
    CHECK(message.find("tool_calls.tool_name") != std::string::npos);
    CHECK(message.find("cannot be cleared") != std::string::npos);
    CHECK(scalar(fixture.database_path(), "select count(*) from tool_calls") == 1);
  }

  SECTION("tool_definitions.effect_class") {
    REQUIRE(insert_definition(fixture.database_path(), second_definition_id, "workspace.probe.v1", "opaque_effect",
                              "filesystem.workspace.read", second_definition_sha256) == SQLITE_OK);
    const auto message = refusal_message(migrator, database);
    INFO(message);
    CHECK(message.find("tool_definitions.effect_class") != std::string::npos);
    CHECK(scalar(fixture.database_path(), "select count(*) from tool_definitions where effect_class = 'opaque_effect'") == 1);
  }

  SECTION("agent_tool_snapshot_entries beyond the pinned tool") {
    // An unwidened second definition presented at ordinal 2 and never called, so the snapshot pin is the only one left.
    REQUIRE(seed_tool_lineage(database, fixture.database_path()).authority_.has_value());
    REQUIRE(present_second_tool(fixture.database_path(), "idempotent_read") == SQLITE_OK);
    const auto message = refusal_message(migrator, database);
    INFO(message);
    CHECK(message.find("agent_tool_snapshot_entries") != std::string::npos);
    CHECK(scalar(fixture.database_path(), "select count(*) from agent_tool_snapshot_entries where ordinal = 2") == 1);
  }

  // Whichever pin refused, the refusal changed nothing: the widened schema and the applied version both survive, so
  // an operator can inspect and retry rather than finding a half-narrowed database.
  CHECK(scalar(fixture.database_path(), "select count(*) from _sqlx_migrations where version = 24") == 1);
  CHECK(insert_definition(fixture.database_path(), "019e0000-0000-7000-8000-000000000009", "workspace.after.v1",
                          "opaque_effect", "filesystem.workspace.read",
                          "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd") == SQLITE_OK);
}

TEST_CASE("migration 0024 downgrades and reapplies without losing single-tool data",
          "[store][workspace][migration][effect-class]") {
  workspace_fixture fixture("effect-class-round-trip");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path());
  REQUIRE(snapshot.authority_.has_value());
  centurion::store::tool_call_repository calls(database);
  REQUIRE(calls.admit(logical_call()).has_value());

  // 0025 sits above the migration under test and carries no rows here, so it is
  // reverted only to reach 0024's own downgrade.
  REQUIRE(**migrator.revert(database) == 27);
  REQUIRE(**migrator.revert(database) == 26);
  REQUIRE(**migrator.revert(database) == 25);
  REQUIRE(**migrator.revert(database) == 24);

  // Every row the read tool wrote survives the downgrade untouched.
  CHECK(scalar(fixture.database_path(), "select count(*) from tool_definitions where name = 'workspace.read_file.v1' "
                                        "and effect_class = 'idempotent_read'") == 1);
  CHECK(scalar(fixture.database_path(), "select count(*) from agent_tool_snapshot_entries where ordinal = 1") == 1);
  CHECK(scalar(fixture.database_path(), "select count(*) from tool_calls where tool_name = 'workspace.read_file.v1' "
                                        "and id = '019b0000-0000-7000-8000-000000000190'") == 1);

  // The migration-0011 single-literal CHECKs and the 0013/0014 single-definition guard are back.
  CHECK(insert_definition(fixture.database_path(), second_definition_id, "workspace.probe.v1", "conditional_mutation",
                          "filesystem.workspace.read", second_definition_sha256) == SQLITE_CONSTRAINT);
  // present_second_tool registers its definition first, which the restored registry still admits at the read tool's
  // class and capability; it is the ordinal-2 snapshot entry behind it that the restored 0013/0014 guard refuses.
  CHECK(present_second_tool(fixture.database_path(), "idempotent_read") == SQLITE_CONSTRAINT);
  CHECK(scalar(fixture.database_path(), "select count(*) from agent_tool_snapshot_entries where ordinal = 2") == 0);
  CHECK(scalar(fixture.database_path(),
               "select count(*) from sqlite_schema where type = 'trigger' and name in "
               "('tool_calls_validate_lineage', 'tool_calls_validate_generalized_lineage', "
               "'tool_calls_frozen_fields_are_immutable', 'tool_calls_generalized_fields_are_immutable', "
               "'tool_calls_validate_transition', 'tool_calls_validate_retention_update', "
               "'terminal_tool_calls_keep_result', 'tool_calls_require_explicit_retention_delete', "
               "'tool_definitions_are_immutable', 'tool_definitions_are_not_deleted')") == 10);
  CHECK(scalar(fixture.database_path(), "select count(*) from sqlite_schema where type = 'index' and name in "
                                        "('tool_calls_recovery_idx', 'tool_calls_retention_idx', "
                                        "'tool_calls_turn_batch_position_idx')") == 3);

  REQUIRE(migrator.run(database).value() == 4U);

  // Reapplying restores the widened vocabulary and preserves the surviving rows untouched.
  CHECK(scalar(fixture.database_path(), "select count(*) from tool_calls where tool_name = 'workspace.read_file.v1' "
                                        "and id = '019b0000-0000-7000-8000-000000000190'") == 1);
  CHECK(insert_definition(fixture.database_path(), "019e0000-0000-7000-8000-000000000003", "workspace.reapplied.v1",
                          "conditional_mutation", "filesystem.workspace.read",
                          "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee") == SQLITE_OK);
}

// ============================================================================
// Migration 0026: the write capability, coupled to its effect class
// ============================================================================

TEST_CASE("migration 0026 admits the write capability only under conditional_mutation",
          "[store][workspace][migration][capability]") {
  workspace_fixture fixture("write-capability");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);

  struct definition_case {
    std::string_view description_;
    std::string_view effect_;
    std::string_view capability_;
    int              expected_;
  };

  // The first case is what makes the rest discriminating. Every refusal below would also be
  // produced by the pre-0026 schema, which refused the write capability outright; only an
  // admitted write definition proves the column was actually widened, so a regression that
  // reverted the widening fails here rather than passing quietly on the refusals.
  static constexpr auto cases = std::array{
      definition_case{"write under its own class", "conditional_mutation", "filesystem.workspace.write", SQLITE_OK},
      definition_case{"write under the read class", "idempotent_read", "filesystem.workspace.write", SQLITE_CONSTRAINT},
      definition_case{"write under an opaque class", "opaque_effect", "filesystem.workspace.write", SQLITE_CONSTRAINT},
      // The implication is one-directional: read keeps every class 0024 admitted for it.
      definition_case{"read under the mutation class", "conditional_mutation", "filesystem.workspace.read", SQLITE_OK},
      // The execution half of the ADR-0040 vocabulary is deliberately still unregistrable.
      definition_case{"a build capability", "opaque_effect", "process.build", SQLITE_CONSTRAINT},
      definition_case{"a git capability", "opaque_effect", "git.local.read", SQLITE_CONSTRAINT},
      definition_case{"a capability outside the vocabulary", "conditional_mutation", "filesystem.workspace.delete",
                      SQLITE_CONSTRAINT},
      definition_case{"a near miss on the write literal", "conditional_mutation", "filesystem.workspace.Write",
                      SQLITE_CONSTRAINT},
      definition_case{"a padded write literal", "conditional_mutation", " filesystem.workspace.write", SQLITE_CONSTRAINT},
  };

  auto ordinal = 0;
  for (const auto& scenario : cases) {
    ordinal += 1;
    INFO(scenario.description_);
    CHECK(insert_definition(fixture.database_path(), std::format("019e0000-0000-7000-8000-0000000002{:02}", ordinal),
                            std::format("workspace.write_case_{}.v1", ordinal), scenario.effect_, scenario.capability_,
                            std::format("{:0>64}", ordinal)) == scenario.expected_);
  }
}

TEST_CASE("the compiled mutation definition reconciles at its own frozen digest", "[store][workspace][migration][capability]") {
  workspace_fixture fixture("write-definition-reconcile");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);

  centurion::store::tool_registry_repository registry(database);
  const auto                                 compiled = centurion::store::compiled_workspace_write_file_definition(at(400));

  // Reconciliation re-derives the digest from the definition manifest and refuses a
  // mismatch, so this is what keeps `workspace_write_file_definition_sha256` an actual
  // property of the compiled schemas, limits, and implementation version rather than a
  // constant nobody can check. It is also the whole reason advertisement can compare a
  // durable row against it and mean something.
  INFO(compiled.definition_sha256_);
  REQUIRE(registry.reconcile(compiled).has_value());

  auto durable = registry.definition(centurion::store::workspace_write_file_definition_id);
  REQUIRE(durable.has_value());
  REQUIRE(durable->has_value());
  CHECK((**durable).name_ == centurion::store::workspace_write_file_tool_name);
  CHECK((**durable).capability_ == centurion::store::workspace_write_file_capability);
  CHECK((**durable).definition_sha256_ == centurion::store::workspace_write_file_definition_sha256);
  // Read back through the typed projection, not asserted from the value just written: the
  // projection used to admit `idempotent_read` alone, so a mutation definition could not
  // survive a round trip at all.
  CHECK((**durable).effect_class_ == centurion::store::tool_effect_class::conditional_mutation);

  // A definition claiming the compiled mutation identity while carrying different metadata is
  // refused rather than replacing it, so the digest cannot be talked down.
  auto drifted                    = compiled;
  drifted.implementation_version_ = "centurion.workspace.write-file.v2";
  const auto refused              = registry.reconcile(drifted);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == centurion::store::error_code::invalid_data);
}

namespace {

// Registers the compiled mutation definition's identity, name, capability, and digest by raw
// SQL. Reconciliation is not usable here: these cases seed the read tool first, and the
// registry still refuses to hold any definition beside the one being reconciled.
auto register_write_definition(const std::filesystem::path& path, std::string_view effect = "conditional_mutation") -> int {
  return insert_definition(
      path, centurion::store::workspace_write_file_definition_id, centurion::store::workspace_write_file_tool_name, effect,
      centurion::store::workspace_write_file_capability, centurion::store::workspace_write_file_definition_sha256);
}

// One mutation call against that definition, frozen to the snapshot's own grant lineage.
auto insert_write_call(const std::filesystem::path& path, const centurion::store::tool_snapshot_authority& authority,
                       std::string_view id, std::string_view call_key, std::string_view effect, std::string_view capability)
    -> int {
  const auto sql = std::format(R"sql(
insert into tool_calls (
  id, session_id, model_attempt_id, call_key, tool_definition_id, tool_snapshot_id, tool_name,
  workspace_id, workspace_revision, workspace_grant_id, grant_revision, effect_class, capability,
  status, arguments_json, arguments_sha256, authorization_json, reconciliation_policy_json, started_at
) values (
  '{}', '019b0000-0000-7000-8000-000000000170', '019b0000-0000-7000-8000-000000000171',
  '{}', '{}', '019b0000-0000-7000-8000-000000000180', 'workspace.write_file.v1',
  '019b0000-0000-7000-8000-000000000001', 1, '{}', {}, '{}', '{}',
  'tool_call_accepted', '{{}}', 'ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff', '{{}}', '{{}}', 310
);
)sql",
                               id, call_key, centurion::store::workspace_write_file_definition_id, authority.workspace_grant_id_,
                               authority.grant_revision_, effect, capability);
  UNSCOPED_INFO(sql);
  return execute(path, sql);
}

} // namespace

TEST_CASE("a mutation call carries the write capability and reads back through the typed projection",
          "[store][workspace][migration][capability]") {
  workspace_fixture fixture("write-call-readback");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path(),
                                          {centurion::store::workspace_capability::filesystem_workspace_read,
                                           centurion::store::workspace_capability::filesystem_workspace_write});
  REQUIRE(snapshot.authority_.has_value());
  REQUIRE(register_write_definition(fixture.database_path()) == SQLITE_OK);
  REQUIRE(execute(fixture.database_path(), std::format(R"sql(
insert into agent_tool_snapshot_entries (snapshot_id, ordinal, tool_definition_id, definition_sha256)
values ('019b0000-0000-7000-8000-000000000180', 2, '{}', '{}');
)sql",
                                                       centurion::store::workspace_write_file_definition_id,
                                                       centurion::store::workspace_write_file_definition_sha256)) == SQLITE_OK);

  constexpr std::string_view call_id = "019b0000-0000-7000-8000-000000000194";
  REQUIRE(insert_write_call(fixture.database_path(), *snapshot.authority_, call_id, "provider-call-write", "conditional_mutation",
                            "filesystem.workspace.write") == SQLITE_OK);

  centurion::store::tool_call_repository calls(database);
  auto                                   durable = calls.get(call_id);
  REQUIRE(durable.has_value());
  REQUIRE(durable->has_value());
  CHECK((**durable).capability_ == "filesystem.workspace.write");
  CHECK((**durable).effect_class_ == centurion::store::tool_effect_class::conditional_mutation);

  // The load-bearing assertion. `mark_pending` reads the row back through the same
  // projection before it advances the status, and that projection pinned the effect class to
  // `idempotent_read` until now -- which is why the consent-gate work had to seed its
  // mutation calls already past this transition instead of driving them through it. A
  // regression that re-pins the projection fails here rather than only in recovery.
  auto pending = calls.mark_pending(call_id, 1U);
  INFO((pending ? std::string_view{} : pending.error().message()));
  REQUIRE(pending.has_value());
  CHECK(pending->status_ == centurion::store::tool_call_status::pending);
  CHECK(pending->effect_class_ == centurion::store::tool_effect_class::conditional_mutation);
}

TEST_CASE("the tool-call coupling survives without the lineage trigger", "[store][workspace][migration][capability]") {
  workspace_fixture fixture("write-call-coupling");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path(),
                                          {centurion::store::workspace_capability::filesystem_workspace_read,
                                           centurion::store::workspace_capability::filesystem_workspace_write});
  REQUIRE(snapshot.authority_.has_value());
  REQUIRE(register_write_definition(fixture.database_path()) == SQLITE_OK);

  // With the lineage trigger dropped, the row's own CHECK is the only thing left that can
  // refuse -- so this isolates the coupling from the trigger that would otherwise refuse the
  // same insert for a different reason and make the assertion prove nothing about the CHECK.
  REQUIRE(execute(fixture.database_path(), "drop trigger tool_calls_validate_lineage;") == SQLITE_OK);

  CHECK(insert_write_call(fixture.database_path(), *snapshot.authority_, "019b0000-0000-7000-8000-000000000195",
                          "provider-call-uncoupled", "idempotent_read", "filesystem.workspace.write") == SQLITE_CONSTRAINT);
  CHECK(insert_write_call(fixture.database_path(), *snapshot.authority_, "019b0000-0000-7000-8000-000000000196",
                          "provider-call-opaque", "opaque_effect", "filesystem.workspace.write") == SQLITE_CONSTRAINT);
  // And the widening is real, not merely a renamed refusal.
  CHECK(insert_write_call(fixture.database_path(), *snapshot.authority_, "019b0000-0000-7000-8000-000000000197",
                          "provider-call-coupled", "conditional_mutation", "filesystem.workspace.write") == SQLITE_OK);
  CHECK(scalar(fixture.database_path(), "select count(*) from tool_calls where capability = 'filesystem.workspace.write'") == 1);
}

TEST_CASE("migration 0026 downgrade refuses durable write authority and changes nothing",
          "[store][workspace][migration][capability]") {
  workspace_fixture fixture("write-capability-refusal");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  // 0027 sits above the migration under test and reverts cleanly here -- no mutation evidence
  // has been recorded -- so it is taken out of the way first. Its own refusal is covered by
  // its own case; leaving it applied would make the revert below succeed for a reason that
  // has nothing to do with 0026's pins.
  REQUIRE(**migrator.revert(database) == 27);

  const auto refusal = [&migrator, &database] {
    const auto refused = migrator.revert(database);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == centurion::store::error_code::sqlite);
    return std::string{refused.error().message()};
  };

  SECTION("a registered write definition") {
    REQUIRE(register_write_definition(fixture.database_path()) == SQLITE_OK);
    const auto message = refusal();
    INFO(message);
    CHECK(message.find("tool_definitions.capability") != std::string::npos);
    CHECK(message.find("cannot be cleared") != std::string::npos);
  }

  SECTION("a recorded write call is reported ahead of the definition it implies") {
    const auto snapshot = seed_tool_lineage(database, fixture.database_path(),
                                            {centurion::store::workspace_capability::filesystem_workspace_read,
                                             centurion::store::workspace_capability::filesystem_workspace_write});
    REQUIRE(snapshot.authority_.has_value());
    REQUIRE(register_write_definition(fixture.database_path()) == SQLITE_OK);
    REQUIRE(execute(fixture.database_path(), std::format(R"sql(
insert into agent_tool_snapshot_entries (snapshot_id, ordinal, tool_definition_id, definition_sha256)
values ('019b0000-0000-7000-8000-000000000180', 2, '{}', '{}');
)sql",
                                                         centurion::store::workspace_write_file_definition_id,
                                                         centurion::store::workspace_write_file_definition_sha256)) == SQLITE_OK);
    REQUIRE(insert_write_call(fixture.database_path(), *snapshot.authority_, "019b0000-0000-7000-8000-000000000198",
                              "provider-call-durable", "conditional_mutation", "filesystem.workspace.write") == SQLITE_OK);
    const auto message = refusal();
    INFO(message);
    // Both pins are violated here; the call is the one an operator is told about, because the
    // definition is merely its precondition and clearing neither is possible anyway.
    CHECK(message.find("tool_calls.capability") != std::string::npos);
    CHECK(scalar(fixture.database_path(), "select count(*) from tool_calls") == 1);
  }

  // Whichever pin refused, the refusal changed nothing: the widened schema and the applied
  // version both survive, so an operator can inspect and retry rather than finding a
  // half-narrowed database.
  CHECK(scalar(fixture.database_path(), "select count(*) from _sqlx_migrations where version = 26") == 1);
  CHECK(scalar(fixture.database_path(), "select count(*) from tool_definitions where capability = "
                                        "'filesystem.workspace.write'") == 1);
}

TEST_CASE("migration 0026 downgrades and reapplies when no write authority was ever recorded",
          "[store][workspace][migration][capability]") {
  workspace_fixture fixture("write-capability-round-trip");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path());
  REQUIRE(snapshot.authority_.has_value());
  centurion::store::tool_call_repository calls(database);
  REQUIRE(calls.admit(logical_call()).has_value());

  REQUIRE(**migrator.revert(database) == 27);
  REQUIRE(**migrator.revert(database) == 26);

  // Every read-tool row survives untouched, and the narrowed pin is back.
  CHECK(scalar(fixture.database_path(), "select count(*) from tool_definitions where name = 'workspace.read_file.v1'") == 1);
  CHECK(scalar(fixture.database_path(), "select count(*) from tool_calls where tool_name = 'workspace.read_file.v1'") == 1);
  CHECK(register_write_definition(fixture.database_path()) == SQLITE_CONSTRAINT);

  REQUIRE(migrator.run(database).value() == 2U);
  CHECK(scalar(fixture.database_path(), "select count(*) from tool_calls where tool_name = 'workspace.read_file.v1'") == 1);
  CHECK(register_write_definition(fixture.database_path()) == SQLITE_OK);
}

// ============================================================================
// Session-level mutation approval (ADR-0040 default, decision 919 binding)
// ============================================================================
//
// Why these live against a hand-seeded mutation call rather than a compiled one:
// no tool definition declares file mutation yet, and advertising one is a later
// task. The gate keys on `conditional_mutation`, the effect class ADR-0040 assigns
// to file mutation and the one migration 0024 already admits, so a raw-SQL call
// carrying that class is precisely the record the gate will meet once a mutation
// tool is compiled. Seeding one here is what lets the consent gate ship *with* the
// authority it gates instead of three milestones behind it.

namespace {

constexpr std::string_view mutation_definition_id     = "019e0000-0000-7000-8000-000000000010";
constexpr std::string_view mutation_definition_sha256 = "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
constexpr std::string_view mutation_call_id           = "019b0000-0000-7000-8000-000000000193";
constexpr std::string_view console_session_id         = "019b0000-0000-7000-8000-000000000130";
constexpr std::string_view owner_principal            = "centurion:test:owner";

auto second_registration() -> centurion::store::workspace_registration {
  auto request                   = registration();
  request.id_                    = "019b0000-0000-7000-8000-00000000000b";
  request.grant_id_              = "019b0000-0000-7000-8000-00000000000c";
  request.workspace_key_         = "registered:test-workspace-b";
  request.display_name_          = "Test workspace B";
  request.canonical_host_path_   = "/tmp/centurion-host-workspace-b";
  request.canonical_daemon_path_ = "/workspaces/019b0000-0000-7000-8000-00000000000b";
  return request;
}

auto write_capabilities() -> std::vector<centurion::store::workspace_capability> {
  return {centurion::store::workspace_capability::filesystem_workspace_read,
          centurion::store::workspace_capability::filesystem_workspace_write};
}

// Presents a conditional_mutation tool on the already-admitted snapshot and records one
// call against it, frozen to the same grant identity and revision the snapshot carries.
auto seed_mutation_call(const std::filesystem::path& path, const centurion::store::tool_snapshot_authority& authority)
    -> void {
  REQUIRE(insert_definition(path, mutation_definition_id, "workspace.write_file.v1", "conditional_mutation",
                            "filesystem.workspace.read", mutation_definition_sha256) == SQLITE_OK);
  REQUIRE(execute(path, std::format(R"sql(
insert into agent_tool_snapshot_entries (snapshot_id, ordinal, tool_definition_id, definition_sha256)
values ('019b0000-0000-7000-8000-000000000180', 2, '{}', '{}');
)sql",
                                    mutation_definition_id, mutation_definition_sha256)) == SQLITE_OK);
  REQUIRE(execute(path, std::format(R"sql(
insert into tool_calls (
  id, session_id, model_attempt_id, call_key, tool_definition_id, tool_snapshot_id, tool_name,
  workspace_id, workspace_revision, workspace_grant_id, grant_revision, effect_class, capability,
  status, arguments_json, arguments_sha256, authorization_json, reconciliation_policy_json, started_at
) values (
  '{}', '019b0000-0000-7000-8000-000000000170', '019b0000-0000-7000-8000-000000000171',
  'provider-call-mutation', '{}', '019b0000-0000-7000-8000-000000000180', 'workspace.write_file.v1',
  '019b0000-0000-7000-8000-000000000001', 1, '{}', {}, 'conditional_mutation',
  'filesystem.workspace.read', 'tool_pending', '{{}}',
  'dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd', '{{}}', '{{}}', 310
);
)sql",
                                    mutation_call_id, mutation_definition_id, authority.workspace_grant_id_,
                                    authority.grant_revision_)) == SQLITE_OK);
}

// The call is seeded already pending rather than advanced through mark_pending, because
// that path reads the row back and its projection still pins tool_calls.effect_class to
// the read tool's -- no compiled definition declares anything else, so nothing has
// needed to parse a mutation row yet. record_dispatch does not read the call row back,
// so the gate under test is exercised exactly as written.
auto dispatch(centurion::store::tool_call_repository& calls, std::string_view id, std::string_view attempt_id,
              std::uint64_t generation = 1U)
    -> std::expected<centurion::store::tool_call_attempt, centurion::store::error> {
  return calls.record_dispatch({
      .id_                     = std::string{attempt_id},
      .tool_call_id_           = std::string{id},
      .expected_generation_    = generation,
      .worker_id_              = "blocking-worker-1",
      .evidence_json_          = "{}",
      .dispatch_evidence_json_ = "{}",
      .started_at_             = at(320),
  });
}

} // namespace

// Requirements 1 and 2: one approval per sitting, then silence.
//
// The idempotence assertion is the whole of "not one per turn, not one per tool call".
// A caller does not have to know whether it is the first to ask; asking twice writes
// one row and keeps the original timestamp, because consent is dated when it was
// given rather than when it was last relied on.
TEST_CASE("the first mutation of a console session raises one approval and later mutations proceed inside it",
          "[store][workspace][mutation][approval]") {
  using centurion::store::workspace_mutation_gate;

  workspace_fixture fixture("mutation-approval-once-per-session");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path(), write_capabilities());
  REQUIRE(snapshot.authority_.has_value());

  centurion::store::workspace_repository workspaces(database);
  REQUIRE(workspaces.probe_mutation_consent().has_value());

  auto first = workspaces.mutation_gate(console_session_id, at(300));
  REQUIRE(first.has_value());
  CHECK(*first == workspace_mutation_gate::approval_required);

  auto approved = workspaces.approve_mutation(console_session_id, at(301));
  INFO((approved ? std::string_view{} : approved.error().message()));
  REQUIRE(approved.has_value());
  CHECK(approved->console_session_id_ == console_session_id);
  CHECK(approved->workspace_id_ == registration().id_);
  CHECK(approved->workspace_grant_id_ == snapshot.authority_->workspace_grant_id_);
  CHECK(approved->grant_revision_ == snapshot.authority_->grant_revision_);

  auto second = workspaces.mutation_gate(console_session_id, at(302));
  REQUIRE(second.has_value());
  CHECK(*second == workspace_mutation_gate::approved);

  // A later mutation in the same sitting neither re-raises nor writes a second row.
  auto again = workspaces.approve_mutation(console_session_id, at(303));
  REQUIRE(again.has_value());
  CHECK(again->approved_at_ == approved->approved_at_);
  CHECK(scalar(fixture.database_path(), "select count(*) from console_workspace_mutation_approvals") == 1);

  auto third = workspaces.mutation_gate(console_session_id, at(304));
  REQUIRE(third.has_value());
  CHECK(*third == workspace_mutation_gate::approved);

  // Consent is durable history: neither editable nor removable.
  CHECK(execute(fixture.database_path(),
                "update console_workspace_mutation_approvals set approved_at = 999") == SQLITE_CONSTRAINT);
  CHECK(execute(fixture.database_path(), "delete from console_workspace_mutation_approvals") == SQLITE_CONSTRAINT);
  CHECK(scalar(fixture.database_path(), "select count(*) from console_workspace_mutation_approvals") == 1);
}

// Requirement 1's other half: authority alone never reaches the gate's approved state.
TEST_CASE("a console_session_id session without write authority is refused rather than asked to approve",
          "[store][workspace][mutation][approval][boundary]") {
  using centurion::store::error_code;
  using centurion::store::workspace_mutation_gate;

  workspace_fixture fixture("mutation-approval-unauthorized");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  // The read-only grant a fresh registration mints: mutation is not authorized at all,
  // so there is nothing for an operator to consent to and nothing to prompt about.
  REQUIRE(seed_tool_lineage(database, fixture.database_path()).authority_.has_value());

  centurion::store::workspace_repository workspaces(database);
  auto                                   gate = workspaces.mutation_gate(console_session_id, at(300));
  REQUIRE(gate.has_value());
  CHECK(*gate == workspace_mutation_gate::unauthorized);

  auto refused = workspaces.approve_mutation(console_session_id, at(301));
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == error_code::invalid_state);
  CHECK(scalar(fixture.database_path(), "select count(*) from console_workspace_mutation_approvals") == 0);

  // A console session that has selected nothing at all is equally unauthorized, and for
  // the same reason: consent is per selection, and there is no selection to bind to.
  centurion::store::console_repository consoles(database);
  REQUIRE(consoles
              .create_session({.id_              = "019b0000-0000-7000-8000-000000000131",
                               .owner_principal_ = std::string{owner_principal},
                               .title_           = "unselected console",
                               .created_at_      = at(302)})
              .has_value());
  auto unselected = workspaces.mutation_gate("019b0000-0000-7000-8000-000000000131", at(303));
  REQUIRE(unselected.has_value());
  CHECK(*unselected == workspace_mutation_gate::unauthorized);
}

// Requirement 3, stated as the two ways one sitting's consent could leak into another.
//
// The interleaving is explicit: both console sessions belong to the same principal and
// both select the same workspace at the same grant revision *concurrently*, so nothing
// but the console identity distinguishes them. The second session is created and
// selected before the first approves, so its later refusal cannot be explained by it
// having arrived afterwards.
TEST_CASE("a mutation approval never leaves the console session it was given in",
          "[store][workspace][mutation][approval][session]") {
  using centurion::store::workspace_mutation_gate;

  workspace_fixture fixture("mutation-approval-session-bound");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path(), write_capabilities());
  REQUIRE(snapshot.authority_.has_value());

  centurion::store::workspace_repository workspaces(database);
  centurion::store::console_repository   consoles(database);

  constexpr std::string_view sibling = "019b0000-0000-7000-8000-000000000132";
  REQUIRE(consoles
              .create_session({.id_              = "019b0000-0000-7000-8000-000000000132",
                               .owner_principal_ = std::string{owner_principal},
                               .title_           = "concurrent console",
                               .created_at_      = at(300)})
              .has_value());
  auto sibling_selection = workspaces.select(owner_principal, sibling, registration().id_, 1U, at(301));
  INFO((sibling_selection ? std::string_view{} : sibling_selection.error().message()));
  REQUIRE(sibling_selection.has_value());
  // Same principal, same workspace, same grant generation as the first console_session_id session.
  CHECK(sibling_selection->workspace_grant_id_ == snapshot.authority_->workspace_grant_id_);
  CHECK(sibling_selection->grant_revision_ == snapshot.authority_->grant_revision_);

  REQUIRE(workspaces.approve_mutation(console_session_id, at(302)).has_value());
  CHECK(*workspaces.mutation_gate(console_session_id, at(303)) == workspace_mutation_gate::approved);

  // Not inferred from a concurrent sitting that shares principal, workspace, and grant.
  CHECK(*workspaces.mutation_gate(sibling, at(304)) == workspace_mutation_gate::approval_required);

  // Nor does it survive into a session created afterwards.
  REQUIRE(consoles.close_session(owner_principal, console_session_id, at(305)).has_value());
  CHECK(*workspaces.mutation_gate(console_session_id, at(306)) == workspace_mutation_gate::unauthorized);
  CHECK(scalar(fixture.database_path(), "select count(*) from console_workspace_mutation_approvals") == 1);

  constexpr std::string_view successor = "019b0000-0000-7000-8000-000000000133";
  REQUIRE(consoles
              .create_session({.id_              = "019b0000-0000-7000-8000-000000000133",
                               .owner_principal_ = std::string{owner_principal},
                               .title_           = "successor console",
                               .created_at_      = at(307)})
              .has_value());
  REQUIRE(workspaces.select(owner_principal, successor, registration().id_, 1U, at(308)).has_value());
  CHECK(*workspaces.mutation_gate(successor, at(309)) == workspace_mutation_gate::approval_required);
}

// Requirement 5. The console session is held fixed and only the workspace moves, so a
// refusal cannot be attributed to anything else.
TEST_CASE("a mutation approval covers one workspace and does not travel to another",
          "[store][workspace][mutation][approval][workspace]") {
  using centurion::store::workspace_mutation_gate;

  workspace_fixture fixture("mutation-approval-per-workspace");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  REQUIRE(seed_tool_lineage(database, fixture.database_path(), write_capabilities()).authority_.has_value());

  centurion::store::workspace_repository workspaces(database);
  centurion::store::console_repository   consoles(database);

  // A second registered root the same principal also holds write on. The console
  // session under test is idle -- it has no turn -- so its selection can move.
  auto second = workspaces.register_root(second_registration());
  REQUIRE(second.has_value());
  REQUIRE(workspaces
              .grant({.workspace_id_      = second_registration().id_,
                      .principal_         = std::string{owner_principal},
                      .grant_id_          = "019b0000-0000-7000-8000-00000000000d",
                      .capabilities_      = write_capabilities(),
                      .expected_revision_ = second->grant_.revision_,
                      .changed_at_        = at(300)})
              .has_value());

  constexpr std::string_view console = "019b0000-0000-7000-8000-000000000134";
  REQUIRE(consoles
              .create_session({.id_              = "019b0000-0000-7000-8000-000000000134",
                               .owner_principal_ = std::string{owner_principal},
                               .title_           = "switching console",
                               .created_at_      = at(301)})
              .has_value());
  REQUIRE(workspaces.select(owner_principal, console, registration().id_, 1U, at(302)).has_value());
  REQUIRE(workspaces.approve_mutation(console, at(303)).has_value());
  CHECK(*workspaces.mutation_gate(console, at(304)) == workspace_mutation_gate::approved);

  // While workspace A is selected, consent for workspace B cannot even be recorded --
  // the durable authority trigger requires the approval to name the live selection.
  CHECK(execute(fixture.database_path(),
                std::format(R"sql(
insert into console_workspace_mutation_approvals (
  console_session_id, workspace_id, workspace_grant_id, grant_revision, approved_at
) values ('{}', '{}', '019b0000-0000-7000-8000-00000000000d', 1, 305);
)sql",
                            console, second_registration().id_)) == SQLITE_CONSTRAINT);

  // The same sitting, moved to the other workspace, is back at the gate.
  REQUIRE(workspaces.release_selection(owner_principal, console, at(306)).has_value());
  REQUIRE(workspaces.select(owner_principal, console, second_registration().id_, 1U, at(307)).has_value());
  CHECK(*workspaces.mutation_gate(console, at(308)) == workspace_mutation_gate::approval_required);
  CHECK(scalar(fixture.database_path(),
               std::format("select count(*) from console_workspace_mutation_approvals where workspace_id = '{}'",
                           second_registration().id_)) == 0);
}

// Requirement 4, both orderings, as one case. A live approval is not authority.
//
// Ordering A -- consent, then revocation, then the next mutation. The approval is
// recorded while the grant is live, so it exists and is valid at the instant it is
// written; the revocation that follows makes it stop answering, without deleting it.
//
// Ordering B -- revocation, then the approval arrives. This is the operator who was
// prompted before the grant was withdrawn and clicks afterwards. It is refused at the
// moment of recording rather than accepted and filtered later, so no row exists to be
// mistaken for standing consent.
//
// The re-grant at the end is the assertion that makes this about consent rather than
// about the grant predicates that already existed: authority is fully restored and the
// selection re-proved, yet the gate is at approval_required, because the consent given
// against the withdrawn generation does not carry into the new one.
TEST_CASE("a mutation approval does not survive revocation of the authority it was given against",
          "[store][workspace][mutation][approval][revocation]") {
  using centurion::store::error_code;
  using centurion::store::workspace_mutation_gate;

  workspace_fixture fixture("mutation-approval-revocation");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path(), write_capabilities());
  REQUIRE(snapshot.authority_.has_value());

  centurion::store::workspace_repository workspaces(database);
  centurion::store::console_repository   consoles(database);

  // An idle console session, so the tail of this case can re-prove its selection
  // against restored authority; the seeded console carries an active turn, which
  // deliberately fences selection changes and is not what is under test here.
  constexpr std::string_view console = "019b0000-0000-7000-8000-000000000135";
  REQUIRE(consoles
              .create_session({.id_              = "019b0000-0000-7000-8000-000000000135",
                               .owner_principal_ = std::string{owner_principal},
                               .title_           = "revocation console",
                               .created_at_      = at(298)})
              .has_value());
  REQUIRE(workspaces.select(owner_principal, console, registration().id_, 1U, at(299)).has_value());

  // Ordering A.
  REQUIRE(workspaces.approve_mutation(console, at(300)).has_value());
  CHECK(*workspaces.mutation_gate(console, at(301)) == workspace_mutation_gate::approved);

  auto revoked = workspaces.revoke_grant(registration().id_, owner_principal, snapshot.authority_->grant_revision_, at(302));
  INFO((revoked ? std::string_view{} : revoked.error().message()));
  REQUIRE(revoked.has_value());
  CHECK(*workspaces.mutation_gate(console, at(303)) == workspace_mutation_gate::unauthorized);
  CHECK(scalar(fixture.database_path(), "select count(*) from console_workspace_mutation_approvals") == 1);

  // Ordering B: the approval arrives after the revocation and is refused outright.
  auto late = workspaces.approve_mutation(console, at(304));
  REQUIRE_FALSE(late.has_value());
  CHECK(late.error().code() == error_code::invalid_state);
  CHECK(scalar(fixture.database_path(), "select count(*) from console_workspace_mutation_approvals") == 1);

  // Authority restored, selection re-proved -- and consent still has to be asked again.
  auto regranted = workspaces.grant({.workspace_id_      = registration().id_,
                                     .principal_         = std::string{owner_principal},
                                     .grant_id_          = "019b0000-0000-7000-8000-0000000001b0",
                                     .capabilities_      = write_capabilities(),
                                     .expected_revision_ = 0U,
                                     .changed_at_        = at(305)});
  INFO((regranted ? std::string_view{} : regranted.error().message()));
  REQUIRE(regranted.has_value());
  CHECK(regranted->grant_.revision_ != snapshot.authority_->grant_revision_);
  REQUIRE(workspaces.release_selection(owner_principal, console, at(306)).has_value());
  REQUIRE(workspaces.select(owner_principal, console, registration().id_, 1U, at(307)).has_value());
  CHECK(*workspaces.mutation_gate(console, at(308)) == workspace_mutation_gate::approval_required);
}

// Requirement 4 at the point that matters: dispatch, not admission.
//
// The three sections share one seeded mutation call and differ only in what consent
// exists when it is dispatched, so the refusal in the first can only be the consent
// gate -- the workspace, the grant, its revision, its capability set, and the console
// owner are identical in all three and already proved by the authority statement that
// runs before it.
TEST_CASE("mutation dispatch revalidates console consent and read dispatch is untouched by it",
          "[store][tool-call][mutation][approval][dispatch]") {
  using centurion::store::error_code;

  workspace_fixture fixture("mutation-dispatch-consent");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path(), write_capabilities());
  REQUIRE(snapshot.authority_.has_value());

  centurion::store::workspace_repository workspaces(database);
  centurion::store::tool_call_repository calls(database);

  // The read call is admitted first, while the snapshot still carries exactly the one
  // compiled tool its admission predicate requires; the mutation tool is presented at
  // ordinal 2 afterwards. Both calls then sit pending against the same console session,
  // the same workspace, and the same grant, differing only in effect class.
  auto read_call = calls.admit(logical_call());
  INFO((read_call ? std::string_view{} : read_call.error().message()));
  REQUIRE(read_call.has_value());
  auto read_pending = calls.mark_pending(read_call->id_, read_call->generation_);
  REQUIRE(read_pending.has_value());
  seed_mutation_call(fixture.database_path(), *snapshot.authority_);

  SECTION("authority alone does not dispatch a mutation") {
    CHECK(*workspaces.mutation_gate(console_session_id, at(310)) ==
          centurion::store::workspace_mutation_gate::approval_required);
    auto refused = dispatch(calls, mutation_call_id, "019b0000-0000-7000-8000-000000000194");
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == error_code::invalid_state);
    CHECK(scalar(fixture.database_path(), "select count(*) from tool_call_attempts") == 0);
    CHECK(scalar(fixture.database_path(),
                 std::format("select count(*) from tool_calls where status = 'tool_pending' and id = '{}'",
                             mutation_call_id)) == 1);
  }

  SECTION("consent recorded in the owning console session dispatches it") {
    REQUIRE(workspaces.approve_mutation(console_session_id, at(311)).has_value());
    auto dispatched = dispatch(calls, mutation_call_id, "019b0000-0000-7000-8000-000000000195");
    INFO((dispatched ? std::string_view{} : dispatched.error().message()));
    REQUIRE(dispatched.has_value());
    CHECK(scalar(fixture.database_path(), "select count(*) from tool_call_attempts") == 1);
  }

  SECTION("consent given and then revoked does not dispatch") {
    REQUIRE(workspaces.approve_mutation(console_session_id, at(311)).has_value());
    REQUIRE(
        workspaces.revoke_grant(registration().id_, owner_principal, snapshot.authority_->grant_revision_, at(312))
            .has_value());
    auto refused = dispatch(calls, mutation_call_id, "019b0000-0000-7000-8000-000000000196");
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == error_code::invalid_state);
    CHECK(scalar(fixture.database_path(), "select count(*) from tool_call_attempts") == 0);
  }

  SECTION("a read dispatch is not gated on mutation consent") {
    // The regression guard for the gate's selector. The read call shares this console
    // session, which holds no approval at all; if the gate keyed on anything broader
    // than conditional_mutation it would refuse here.
    auto dispatched = dispatch(calls, read_pending->id_, "019b0000-0000-7000-8000-000000000197", read_pending->generation_);
    INFO((dispatched ? std::string_view{} : dispatched.error().message()));
    REQUIRE(dispatched.has_value());
    CHECK(scalar(fixture.database_path(), "select count(*) from console_workspace_mutation_approvals") == 0);
  }
}

TEST_CASE("migration 0025 downgrades and reapplies, and the gate fails closed without it",
          "[store][workspace][migration][mutation][approval]") {
  workspace_fixture fixture("mutation-approval-round-trip");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path(), write_capabilities());
  REQUIRE(snapshot.authority_.has_value());

  centurion::store::workspace_repository workspaces(database);
  REQUIRE(workspaces.approve_mutation(console_session_id, at(300)).has_value());

  REQUIRE(**migrator.revert(database) == 27);
  REQUIRE(**migrator.revert(database) == 26);
  REQUIRE(**migrator.revert(database) == 25);
  CHECK(scalar(fixture.database_path(),
               "select count(*) from sqlite_schema where name like 'console_workspace_mutation_approvals%'") == 0);
  // The grant survives the downgrade untouched -- consent is what the downgrade drops,
  // and dropping permission while authority remains is the safe direction.
  CHECK(scalar(fixture.database_path(),
               "select count(*) from workspace_grants where status = 'active' "
               "and scopes_json = '[\"filesystem.workspace.read\",\"filesystem.workspace.write\"]'") == 1);
  // Without the table the gate cannot report approval, so no mutation is admitted.
  CHECK_FALSE(workspaces.probe_mutation_consent().has_value());
  CHECK_FALSE(workspaces.mutation_gate(console_session_id, at(301)).has_value());

  REQUIRE(migrator.run(database).value() == 3U);
  REQUIRE(workspaces.probe_mutation_consent().has_value());
  // Reapplying restores the gate with no approvals, so the sitting is asked once more.
  CHECK(*workspaces.mutation_gate(console_session_id, at(302)) ==
        centurion::store::workspace_mutation_gate::approval_required);
  CHECK(scalar(fixture.database_path(), "select count(*) from console_workspace_mutation_approvals") == 0);
}

// ============================================================================
// Conditional-mutation evidence (migration 0027)
// ============================================================================
//
// The evidence table is what makes ADR-0040's exactly-once-observable-effect claim
// checkable. These cases are organized around the one question the ADR asks of it:
// after process loss, does re-reading the target prove completion, prove non-effect,
// or prove nothing? Every negative case below is preceded by an admitted positive
// control on the same fixture, because a refusal that passes only because everything
// is refused proves nothing about the constraint under test.

namespace {

constexpr std::string_view mutation_evidence_call_id = "019b0000-0000-7000-8000-0000000001a0";
constexpr std::string_view preimage_digest  = "1111111111111111111111111111111111111111111111111111111111111111";
constexpr std::string_view postimage_digest = "2222222222222222222222222222222222222222222222222222222222222222";
constexpr std::string_view foreign_digest   = "3333333333333333333333333333333333333333333333333333333333333333";
constexpr std::string_view path_digest      = "4444444444444444444444444444444444444444444444444444444444444444";

// A write-capable conditional mutation call, advanced to pending, which is the earliest
// state the evidence table admits: a call still merely accepted has not been admitted for
// dispatch and has nothing to be about to write.
auto seed_pending_write_call(const std::filesystem::path& path, const centurion::store::tool_snapshot_authority& authority,
                             std::string_view id, std::string_view call_key) -> void {
  REQUIRE(insert_write_call(path, authority, id, call_key, "conditional_mutation", "filesystem.workspace.write") ==
          SQLITE_OK);
  REQUIRE(execute(path, std::format("update tool_calls set status = 'tool_pending' where id = '{}';", id)) == SQLITE_OK);
}

// Presents the compiled mutation tool at ordinal 2 of the already-frozen snapshot. Kept
// separate from the lineage seed because read-call admission requires the snapshot to still
// carry exactly the one compiled tool, so a case needing both admits the read call first.
auto present_write_tool(const std::filesystem::path& path) -> void {
  REQUIRE(register_write_definition(path) == SQLITE_OK);
  REQUIRE(execute(path, std::format(R"sql(
insert into agent_tool_snapshot_entries (snapshot_id, ordinal, tool_definition_id, definition_sha256)
values ('019b0000-0000-7000-8000-000000000180', 2, '{}', '{}');
)sql",
                                    centurion::store::workspace_write_file_definition_id,
                                    centurion::store::workspace_write_file_definition_sha256)) == SQLITE_OK);
}

auto write_lineage(centurion::store::database& database, const std::filesystem::path& path)
    -> centurion::store::tool_snapshot_authority {
  const auto snapshot = seed_tool_lineage(database, path, write_capabilities());
  REQUIRE(snapshot.authority_.has_value());
  present_write_tool(path);
  return *snapshot.authority_;
}

auto replacement(std::string_view call_id = mutation_evidence_call_id) -> centurion::store::workspace_mutation_intent {
  return {
      .tool_call_id_      = std::string{call_id},
      .operation_         = centurion::store::workspace_mutation_operation::replace_with_expected_digest,
      .path_sha256_       = std::string{path_digest},
      .preimage_sha256_   = std::string{preimage_digest},
      .postimage_sha256_  = std::string{postimage_digest},
      .recorded_at_       = at(400),
  };
}

} // namespace

// The attachment itself. Evidence is a projection of one live write call, and every value it
// carries about authority comes from that call rather than from its caller.
TEST_CASE("mutation evidence is recorded against a live write call and projects its frozen lineage",
          "[store][workspace][mutation][evidence]") {
  using centurion::store::error_code;

  workspace_fixture fixture("mutation-evidence-attachment");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto snapshot = seed_tool_lineage(database, fixture.database_path(), write_capabilities());
  REQUIRE(snapshot.authority_.has_value());
  const auto authority = *snapshot.authority_;

  // The read control is admitted while the snapshot still carries only the compiled read
  // tool, which is what its admission predicate requires; the mutation tool follows.
  centurion::store::tool_call_repository calls(database);
  auto                                   read_call = calls.admit(logical_call());
  INFO((read_call ? std::string_view{} : read_call.error().message()));
  REQUIRE(read_call.has_value());
  REQUIRE(calls.mark_pending(read_call->id_, read_call->generation_).has_value());
  present_write_tool(fixture.database_path());

  centurion::store::workspace_repository workspaces(database);
  REQUIRE(workspaces.probe_mutation_evidence().has_value());
  seed_pending_write_call(fixture.database_path(), authority, mutation_evidence_call_id, "provider-call-evidence");

  // Positive control first: the ordinary path succeeds, so every refusal below is about the
  // constraint named rather than about a fixture that cannot record anything at all.
  auto recorded = workspaces.record_mutation(replacement());
  INFO((recorded ? std::string_view{} : recorded.error().message()));
  REQUIRE(recorded.has_value());
  CHECK(recorded->dispatch_generation_ == 1U);
  CHECK(recorded->workspace_id_ == registration().id_);
  CHECK(recorded->workspace_revision_ == 1U);
  CHECK(recorded->workspace_grant_id_ == authority.workspace_grant_id_);
  CHECK(recorded->grant_revision_ == authority.grant_revision_);
  CHECK(recorded->operation_ == centurion::store::workspace_mutation_operation::replace_with_expected_digest);
  CHECK(recorded->preimage_sha256_ == std::optional<std::string>{std::string{preimage_digest}});
  CHECK(recorded->postimage_sha256_ == postimage_digest);
  CHECK_FALSE(recorded->resolution_.has_value());
  CHECK_FALSE(recorded->observed_sha256_.has_value());

  auto found = workspaces.find_mutation(mutation_evidence_call_id);
  REQUIRE(found.has_value());
  REQUIRE(found->has_value());
  CHECK((*found)->recorded_at_ == at(400));

  // No path column exists to hold one, which is the point: the normalized relative path has
  // exactly one durable home, in the call's own arguments.
  CHECK(scalar(fixture.database_path(),
               "select count(*) from pragma_table_info('workspace_mutations') where name like '%path%'") == 1);
  CHECK(scalar(fixture.database_path(),
               "select count(*) from pragma_table_info('workspace_mutations') where name = 'path_sha256'") == 1);

  SECTION("a read call cannot carry mutation evidence") {
    // The compiled read tool, pending on the same console session, workspace, and grant as
    // the mutation above. Only its effect class and capability differ, so the refusal cannot
    // be attributed to anything else.
    auto refused = workspaces.record_mutation(replacement(read_call->id_));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == error_code::invalid_state);
    CHECK(scalar(fixture.database_path(), "select count(*) from workspace_mutations") == 1);
  }

  SECTION("evidence cannot be back-filled onto a terminal call") {
    constexpr std::string_view done = "019b0000-0000-7000-8000-0000000001a2";
    seed_pending_write_call(fixture.database_path(), authority, done, "provider-call-terminal");
    REQUIRE(execute(fixture.database_path(),
                    std::format("update tool_calls set status = 'tool_dispatched', dispatch_evidence_json = '{{}}' "
                                "where id = '{}';",
                                done)) == SQLITE_OK);
    // Dispatched still admits evidence -- that is the ordinary in-flight state.
    REQUIRE(workspaces.record_mutation(replacement(done)).has_value());
    REQUIRE(execute(fixture.database_path(),
                    std::format("update tool_calls set status = 'tool_failed', error_json = '{{}}', completed_at = 500 "
                                "where id = '{}';",
                                done)) == SQLITE_OK);
    // Terminal does not, and the call's own fence cannot even be advanced to make room for a
    // successor, so a completed write can never be described after the fact.
    CHECK(execute(fixture.database_path(), std::format("update tool_calls set generation = 2 where id = '{}';", done)) ==
          SQLITE_CONSTRAINT);
    auto refused = workspaces.record_mutation(replacement(done));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == error_code::invalid_state);
    CHECK(scalar(fixture.database_path(),
                 std::format("select count(*) from workspace_mutations where tool_call_id = '{}'", done)) == 1);
  }

  SECTION("a hand-written row cannot claim a lineage its call does not carry") {
    // The store projects lineage from the call, so this is the only way to attempt a
    // divergence at all -- and the durable trigger is what refuses it for any other writer.
    constexpr std::string_view other = "019b0000-0000-7000-8000-0000000001a3";
    seed_pending_write_call(fixture.database_path(), authority, other, "provider-call-lineage");
    const auto insert = [&](std::uint64_t revision, std::uint64_t generation) {
      return execute(fixture.database_path(), std::format(R"sql(
insert into workspace_mutations (
  tool_call_id, dispatch_generation, workspace_id, workspace_revision, workspace_grant_id,
  grant_revision, operation, path_sha256, preimage_sha256, postimage_sha256, recorded_at
) values ('{}', {}, '{}', {}, '{}', {}, 'replace_with_expected_digest', '{}', '{}', '{}', 400);
)sql",
                                                          other, generation, registration().id_, revision,
                                                          authority.workspace_grant_id_, authority.grant_revision_,
                                                          path_digest, preimage_digest, postimage_digest));
    };
    // Positive control: the same raw insert at the call's own revision and generation lands.
    REQUIRE(insert(1U, 1U) == SQLITE_OK);
    REQUIRE(execute(fixture.database_path(), std::format("delete from workspace_mutations where tool_call_id = '{}';",
                                                         other)) == SQLITE_CONSTRAINT);
    CHECK(insert(2U, 1U) == SQLITE_CONSTRAINT);
    CHECK(insert(1U, 2U) == SQLITE_CONSTRAINT);
  }
}

// The four recovery outcomes ADR-0040 enumerates, including the benign one it calls out by
// name. The classifier and the durable CHECKs are asserted together, because a defect could
// live in either and only the pair is the guarantee.
TEST_CASE("re-reading a mutation target proves completion, non-effect, or nothing",
          "[store][workspace][mutation][evidence][recovery]") {
  using centurion::store::workspace_mutation_operation;
  using centurion::store::workspace_mutation_resolution;

  workspace_fixture fixture("mutation-evidence-recovery");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto authority = write_lineage(database, fixture.database_path());

  centurion::store::workspace_repository workspaces(database);

  struct recovery_case {
    std::string_view                        description_;
    workspace_mutation_operation            operation_;
    std::optional<std::string_view>         preimage_;
    std::string_view                        postimage_;
    std::optional<std::string_view>         observed_;
    workspace_mutation_resolution           expected_;
  };

  static constexpr auto cases = std::array{
      recovery_case{"a replacement whose target holds the intended content completed",
                    workspace_mutation_operation::replace_with_expected_digest, preimage_digest, postimage_digest,
                    postimage_digest, workspace_mutation_resolution::postimage_proved_complete},
      recovery_case{"a replacement whose target is unchanged did not take effect",
                    workspace_mutation_operation::replace_with_expected_digest, preimage_digest, postimage_digest,
                    preimage_digest, workspace_mutation_resolution::preimage_proved_unattempted},
      recovery_case{"a replacement whose target holds something else is ambiguous",
                    workspace_mutation_operation::replace_with_expected_digest, preimage_digest, postimage_digest,
                    foreign_digest, workspace_mutation_resolution::ambiguous},
      recovery_case{"a replacement whose target is missing or unreadable is ambiguous",
                    workspace_mutation_operation::replace_with_expected_digest, preimage_digest, postimage_digest,
                    std::nullopt, workspace_mutation_resolution::ambiguous},
      recovery_case{"a creation whose target is still absent did not take effect",
                    workspace_mutation_operation::create_if_absent, std::nullopt, postimage_digest, std::nullopt,
                    workspace_mutation_resolution::preimage_proved_unattempted},
      recovery_case{"a creation whose target holds the intended content completed",
                    workspace_mutation_operation::create_if_absent, std::nullopt, postimage_digest, postimage_digest,
                    workspace_mutation_resolution::postimage_proved_complete},
      recovery_case{"a creation whose target holds something else is ambiguous",
                    workspace_mutation_operation::create_if_absent, std::nullopt, postimage_digest, foreign_digest,
                    workspace_mutation_resolution::ambiguous},
      // THE BENIGN CASE. Equal digests make the observation match both, so nothing is proven
      // and ADR-0040 resolves it as unattempted and re-dispatches. An implementation that
      // tested the postimage first would report a completion here and pass every other row
      // in this table, which is exactly why this row exists.
      recovery_case{"a mutation writing the content the file already has is undecidable and resolves as unattempted",
                    workspace_mutation_operation::replace_with_expected_digest, postimage_digest, postimage_digest,
                    postimage_digest, workspace_mutation_resolution::preimage_proved_unattempted},
  };

  auto ordinal = 0;
  for (const auto& scenario : cases) {
    ordinal += 1;
    INFO(scenario.description_);
    const auto call = std::format("019b0000-0000-7000-8000-0000000001b{:01x}", ordinal);
    seed_pending_write_call(fixture.database_path(), authority, call, std::format("provider-call-recovery-{}", ordinal));

    centurion::store::workspace_mutation_intent intent{
        .tool_call_id_     = call,
        .operation_        = scenario.operation_,
        .path_sha256_      = std::string{path_digest},
        .preimage_sha256_  = scenario.preimage_.transform([](auto value) { return std::string{value}; }),
        .postimage_sha256_ = std::string{scenario.postimage_},
        .recorded_at_      = at(400),
    };
    auto recorded = workspaces.record_mutation(intent);
    INFO((recorded ? std::string_view{} : recorded.error().message()));
    REQUIRE(recorded.has_value());

    // The classifier and the stored row must agree; asserting only the return value would
    // pass against a store that wrote a different resolution than it reported.
    CHECK(centurion::store::classify_mutation_recovery(*recorded, scenario.observed_) == scenario.expected_);
    auto resolved = workspaces.resolve_mutation(call, 1U, scenario.observed_, at(401));
    INFO((resolved ? std::string_view{} : resolved.error().message()));
    REQUIRE(resolved.has_value());
    CHECK(resolved->resolution_ == scenario.expected_);
    CHECK(resolved->resolved_at_ == at(401));

    auto reread = workspaces.find_mutation(call);
    REQUIRE(reread.has_value());
    REQUIRE(reread->has_value());
    CHECK((*reread)->resolution_ == scenario.expected_);
    CHECK((*reread)->observed_sha256_ ==
          scenario.observed_.transform([](auto value) { return std::string{value}; }));
  }
}

// The schema's own position on the benign case, independent of any C++ that classifies it.
TEST_CASE("the schema refuses to record a completion that equal digests cannot prove",
          "[store][workspace][mutation][evidence][recovery]") {
  workspace_fixture fixture("mutation-evidence-benign");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto authority = write_lineage(database, fixture.database_path());
  centurion::store::workspace_repository workspaces(database);

  const auto seed = [&](std::string_view call, std::string_view key, std::string_view preimage) {
    seed_pending_write_call(fixture.database_path(), authority, call, key);
    REQUIRE(workspaces
                .record_mutation({
                    .tool_call_id_     = std::string{call},
                    .operation_        = centurion::store::workspace_mutation_operation::replace_with_expected_digest,
                    .path_sha256_      = std::string{path_digest},
                    .preimage_sha256_  = std::string{preimage},
                    .postimage_sha256_ = std::string{postimage_digest},
                    .recorded_at_      = at(400),
                })
                .has_value());
  };
  const auto resolve = [&](std::string_view call, std::string_view resolution, std::string_view observed) {
    return execute_message(fixture.database_path(),
                           std::format("update workspace_mutations set recovery_resolution = '{}', observed_sha256 = '{}', "
                                       "resolved_at = 401 where tool_call_id = '{}';",
                                       resolution, observed, call));
  };
  // Each refusal below asserts the constraint SQLite names, not merely that something refused.
  // Three named rules overlap on this one UPDATE, so a case that checked only the status code
  // would pass while tripping a different rule than it claims -- including the enum vocabulary,
  // which any mistyped resolution literal trips first and which proves nothing about the rules
  // under test here.
  const auto refused_by = [](const std::pair<int, std::string>& outcome, std::string_view constraint) {
    INFO(outcome.second);
    CHECK(outcome.first == SQLITE_CONSTRAINT);
    CHECK(outcome.second == std::format("CHECK constraint failed: {}", constraint));
  };

  constexpr std::string_view differing = "019b0000-0000-7000-8000-0000000001c1";
  constexpr std::string_view equal     = "019b0000-0000-7000-8000-0000000001c2";
  constexpr std::string_view equal_alt = "019b0000-0000-7000-8000-0000000001c3";
  seed(differing, "provider-call-benign-1", preimage_digest);
  seed(equal, "provider-call-benign-2", postimage_digest);
  seed(equal_alt, "provider-call-benign-3", postimage_digest);

  // Positive control: where the digests differ, a proven completion is recordable by raw SQL.
  CHECK(resolve(differing, "postimage_proved_complete", postimage_digest).first == SQLITE_OK);
  // The same statement on an equal-digest row is refused, and by the benign rule specifically
  // rather than by anything about the observation, which is identical to the accepted one above.
  refused_by(resolve(equal, "postimage_proved_complete", postimage_digest),
             "workspace_mutations_equal_digests_prove_nothing");
  // And the resolution ADR-0040 actually prescribes for it is accepted on that same row.
  CHECK(resolve(equal_alt, "preimage_proved_unattempted", postimage_digest).first == SQLITE_OK);

  // An observation that supports neither recorded digest cannot be dressed up as a proof. Both
  // proofs are attempted, because only asserting one leaves the other direction unpinned.
  refused_by(resolve(equal, "preimage_proved_unattempted", foreign_digest),
             "workspace_mutations_resolution_follows_observation");
  refused_by(resolve(equal, "postimage_proved_complete", foreign_digest),
             "workspace_mutations_resolution_follows_observation");
  // A mistyped resolution is refused by the vocabulary rule and by nothing else, which is what
  // makes the two assertions above meaningful: they name a different constraint than this one.
  refused_by(resolve(equal, "postimage_proved_unattempted", foreign_digest),
             "workspace_mutations_resolution_vocabulary");
  CHECK(scalar(fixture.database_path(),
               std::format("select count(*) from workspace_mutations where tool_call_id = '{}' "
                           "and recovery_resolution is null",
                           equal)) == 1);
}

// "One fenced dispatch may proceed", and nothing else may.
TEST_CASE("a re-dispatched mutation is fenced on a proven non-effect at a newer generation",
          "[store][workspace][mutation][evidence][fence]") {
  using centurion::store::error_code;

  workspace_fixture fixture("mutation-evidence-fence");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto authority = write_lineage(database, fixture.database_path());
  centurion::store::workspace_repository workspaces(database);

  seed_pending_write_call(fixture.database_path(), authority, mutation_evidence_call_id, "provider-call-fence");
  REQUIRE(workspaces.record_mutation(replacement()).has_value());

  const auto advance = [&](std::uint64_t generation) {
    REQUIRE(execute(fixture.database_path(),
                    std::format("update tool_calls set generation = {} where id = '{}';", generation,
                                mutation_evidence_call_id)) == SQLITE_OK);
  };

  SECTION("an unresolved attempt admits no successor") {
    advance(2U);
    auto refused = workspaces.record_mutation(replacement());
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == error_code::conflict);
    CHECK(scalar(fixture.database_path(), "select count(*) from workspace_mutations") == 1);
  }

  SECTION("a proven non-effect admits exactly one successor, at a newer generation") {
    REQUIRE(workspaces.resolve_mutation(mutation_evidence_call_id, 1U, preimage_digest, at(401)).has_value());

    // Still fenced while the call's own generation has not advanced: the fence is the
    // existing tool-call generation, not a counter this table keeps.
    auto stale = workspaces.record_mutation(replacement());
    REQUIRE_FALSE(stale.has_value());
    CHECK(stale.error().code() == error_code::conflict);

    advance(2U);
    auto second = workspaces.record_mutation(replacement());
    INFO((second ? std::string_view{} : second.error().message()));
    REQUIRE(second.has_value());
    CHECK(second->dispatch_generation_ == 2U);
    CHECK(scalar(fixture.database_path(), "select count(*) from workspace_mutations") == 2);

    // The newest row is what recovery decides, and it is unresolved, so a third attempt is
    // fenced again on exactly the rule that admitted the second.
    auto newest = workspaces.find_mutation(mutation_evidence_call_id);
    REQUIRE(newest.has_value());
    REQUIRE(newest->has_value());
    CHECK((*newest)->dispatch_generation_ == 2U);
    CHECK_FALSE((*newest)->resolution_.has_value());
    advance(3U);
    CHECK_FALSE(workspaces.record_mutation(replacement()).has_value());
  }

  SECTION("a proven completion admits no successor") {
    REQUIRE(workspaces.resolve_mutation(mutation_evidence_call_id, 1U, postimage_digest, at(401)).has_value());
    advance(2U);
    auto refused = workspaces.record_mutation(replacement());
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == error_code::conflict);
  }

  SECTION("an ambiguous attempt admits no successor") {
    REQUIRE(workspaces.resolve_mutation(mutation_evidence_call_id, 1U, foreign_digest, at(401)).has_value());
    advance(2U);
    auto refused = workspaces.record_mutation(replacement());
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == error_code::conflict);
  }

  SECTION("a successor may not change what is being written") {
    REQUIRE(workspaces.resolve_mutation(mutation_evidence_call_id, 1U, preimage_digest, at(401)).has_value());
    advance(2U);

    // All four columns the trigger pins, not a sample of them: the call's arguments are
    // immutable, so a successor differing in any of them would be evidence for something the
    // call never asked for.
    auto moved         = replacement();
    moved.path_sha256_ = std::string{foreign_digest};
    auto refused       = workspaces.record_mutation(moved);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == error_code::conflict);

    auto rewritten              = replacement();
    rewritten.postimage_sha256_ = std::string{foreign_digest};
    CHECK_FALSE(workspaces.record_mutation(rewritten).has_value());

    auto regated             = replacement();
    regated.preimage_sha256_ = std::string{foreign_digest};
    CHECK_FALSE(workspaces.record_mutation(regated).has_value());

    // A changed operation drops the preimage with it, so this also covers the null arm of the
    // trigger's null-safe `is not` comparison.
    auto recreated             = replacement();
    recreated.operation_       = centurion::store::workspace_mutation_operation::create_if_absent;
    recreated.preimage_sha256_ = std::nullopt;
    CHECK_FALSE(workspaces.record_mutation(recreated).has_value());

    // Positive control on the same fenced state: the unchanged intent is admitted, so the
    // four refusals above are about the target rather than about the fence.
    CHECK(workspaces.record_mutation(replacement()).has_value());
  }
}

// Evidence is write-once, and it has no lifecycle of its own to be moved through.
TEST_CASE("mutation evidence is single-assignment and is removed only with its call",
          "[store][workspace][mutation][evidence][retention]") {
  using centurion::store::error_code;

  workspace_fixture fixture("mutation-evidence-immutability");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto authority = write_lineage(database, fixture.database_path());
  centurion::store::workspace_repository workspaces(database);

  seed_pending_write_call(fixture.database_path(), authority, mutation_evidence_call_id, "provider-call-immutable");
  REQUIRE(workspaces.record_mutation(replacement()).has_value());

  // Positive control: the one legal update lands.
  auto resolved = workspaces.resolve_mutation(mutation_evidence_call_id, 1U, preimage_digest, at(401));
  REQUIRE(resolved.has_value());
  CHECK(resolved->resolution_ == centurion::store::workspace_mutation_resolution::preimage_proved_unattempted);

  auto again = workspaces.resolve_mutation(mutation_evidence_call_id, 1U, postimage_digest, at(402));
  REQUIRE_FALSE(again.has_value());
  CHECK(again.error().code() == error_code::conflict);
  CHECK(execute(fixture.database_path(),
                "update workspace_mutations set recovery_resolution = 'postimage_proved_complete'") == SQLITE_CONSTRAINT);
  CHECK(execute(fixture.database_path(), "update workspace_mutations set postimage_sha256 = "
                                         "'3333333333333333333333333333333333333333333333333333333333333333'") ==
        SQLITE_CONSTRAINT);
  CHECK(execute(fixture.database_path(), "update workspace_mutations set recorded_at = 999") == SQLITE_CONSTRAINT);
  CHECK(scalar(fixture.database_path(),
               "select count(*) from workspace_mutations where recovery_resolution = 'preimage_proved_unattempted' "
               "and resolved_at = 401") == 1);

  // There is no retention column to advance and no way to drop the evidence out from under a
  // call that still claims it; the only route is the call's own 0012 retention contract.
  CHECK(scalar(fixture.database_path(), "select count(*) from pragma_table_info('workspace_mutations') where name in "
                                        "('retention_status', 'audit_hold', 'status')") == 0);
  CHECK(execute(fixture.database_path(), "delete from workspace_mutations") == SQLITE_CONSTRAINT);
  CHECK(scalar(fixture.database_path(), "select count(*) from workspace_mutations") == 1);

  // Cascade, exercised through the one deletion the call's own retention permits. The guard
  // above sees no call by the time it fires, so the evidence goes with it rather than
  // outliving it or blocking the archive path.
  REQUIRE(execute(fixture.database_path(),
                  std::format("update tool_calls set status = 'tool_failed', error_json = '{{}}', completed_at = 500 "
                              "where id = '{}';",
                              mutation_evidence_call_id)) == SQLITE_OK);
  REQUIRE(execute(fixture.database_path(),
                  "update agent_sessions set status = 'completed', completed_at = 501 "
                  "where id = '019b0000-0000-7000-8000-000000000170';") ==
          SQLITE_OK);
  REQUIRE(execute(fixture.database_path(),
                  "update workflow_runs set status = 'completed', completed_at = 502, updated_at = 502 "
                  "where id = '019b0000-0000-7000-8000-000000000110';") ==
          SQLITE_OK);
  using centurion::store::tool_call_retention;
  centurion::store::tool_call_repository calls(database);
  REQUIRE(calls.advance_retention(mutation_evidence_call_id, tool_call_retention::retained,
                                  tool_call_retention::archive_eligible)
              .has_value());
  REQUIRE(calls.advance_retention(mutation_evidence_call_id, tool_call_retention::archive_eligible,
                                  tool_call_retention::archived)
              .has_value());
  REQUIRE(execute(fixture.database_path(),
                  std::format("delete from tool_calls where id = '{}';", mutation_evidence_call_id)) == SQLITE_OK);
  CHECK(scalar(fixture.database_path(), "select count(*) from workspace_mutations") == 0);
}

TEST_CASE("migration 0027 downgrade refuses recorded mutation evidence and changes nothing",
          "[store][workspace][migration][mutation][evidence]") {
  workspace_fixture fixture("mutation-evidence-refusal");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto authority = write_lineage(database, fixture.database_path());
  centurion::store::workspace_repository workspaces(database);

  seed_pending_write_call(fixture.database_path(), authority, mutation_evidence_call_id, "provider-call-refusal");
  REQUIRE(workspaces.record_mutation(replacement()).has_value());

  const auto refusal = [&] {
    const auto refused = migrator.revert(database);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == centurion::store::error_code::sqlite);
    return std::string{refused.error().message()};
  };

  // In flight: the call is still pending, so a downgrade would convert a mutation recovery
  // could prove into one that fails closed forever. That guard is reported first.
  {
    const auto message = refusal();
    INFO(message);
    CHECK(message.find("in-flight") != std::string::npos);
  }

  // Terminal: the live regression is gone, but the history is still unreconstructable, so the
  // second guard refuses with its own diagnostic rather than letting the row be dropped.
  REQUIRE(execute(fixture.database_path(),
                  std::format("update tool_calls set status = 'tool_failed', error_json = '{{}}', completed_at = 500 "
                              "where id = '{}';",
                              mutation_evidence_call_id)) == SQLITE_OK);
  {
    const auto message = refusal();
    INFO(message);
    CHECK(message.find("unreconstructable") != std::string::npos);
  }

  // Neither refusal changed anything: the schema and the applied version both survive.
  CHECK(scalar(fixture.database_path(), "select count(*) from _sqlx_migrations where version = 27") == 1);
  CHECK(scalar(fixture.database_path(), "select count(*) from workspace_mutations") == 1);
  CHECK(workspaces.probe_mutation_evidence().has_value());
}

TEST_CASE("migration 0027 downgrades and reapplies when no mutation was ever recorded",
          "[store][workspace][migration][mutation][evidence]") {
  workspace_fixture fixture("mutation-evidence-round-trip");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto authority = write_lineage(database, fixture.database_path());
  centurion::store::workspace_repository workspaces(database);

  // A write call exists and is admitted; only its evidence is absent. The downgrade is about
  // recorded mutations, not about write authority, which 0026 owns and which survives here.
  seed_pending_write_call(fixture.database_path(), authority, mutation_evidence_call_id, "provider-call-round-trip");

  REQUIRE(**migrator.revert(database) == 27);
  CHECK(scalar(fixture.database_path(), "select count(*) from sqlite_schema where name like 'workspace_mutations%'") == 0);
  CHECK(scalar(fixture.database_path(), "select count(*) from tool_calls where capability = "
                                        "'filesystem.workspace.write'") == 1);
  // Without the table nothing can be recorded, so no mutation may be performed at all.
  CHECK_FALSE(workspaces.probe_mutation_evidence().has_value());
  CHECK_FALSE(workspaces.record_mutation(replacement()).has_value());

  REQUIRE(migrator.run(database).value() == 1U);
  REQUIRE(workspaces.probe_mutation_evidence().has_value());
  CHECK(workspaces.record_mutation(replacement()).has_value());
}

namespace {

// A replica of the frozen-snapshot manifest, used only after the control below proves it
// still agrees with a snapshot the repository itself froze. Without that control this would
// be a hand-written digest asserting nothing: any manifest change would silently make both
// the replica and the expectation wrong together.
auto snapshot_manifest_replica(std::string_view session_id, const centurion::store::tool_snapshot_authority& authority,
                               const centurion::store::workspace_read_tool_limits&                     limits,
                               std::span<const std::pair<std::string_view, std::string_view>> ordered_entries) -> std::string {
  std::string entries{"["};
  for (std::size_t index = 0; index < ordered_entries.size(); ++index) {
    if (index != 0U)
      entries.push_back(',');
    entries += std::format(R"json({{"definition_sha256":"{}","ordinal":{},"tool_definition_id":"{}"}})json",
                           ordered_entries[index].second, index + 1U, ordered_entries[index].first);
  }
  entries.push_back(']');
  const auto limits_json =
      std::format(R"json({{"blocking_queue_admission_ms":{},"maximum_continuations_per_turn":{},"maximum_path_bytes":{},)json"
                  R"json("maximum_read_bytes":{},"maximum_result_bytes":{},"maximum_sequential_calls_per_turn":{},)json"
                  R"json("read_deadline_ms":{}}})json",
                  limits.blocking_queue_admission_.count(), limits.maximum_continuations_per_turn_, limits.maximum_path_bytes_,
                  limits.maximum_read_bytes_, limits.maximum_result_bytes_, limits.maximum_sequential_calls_per_turn_,
                  limits.read_deadline_.count());
  return std::format(
      R"json({{"authority":{{"grant_revision":{},"workspace_grant_id":"{}","workspace_id":"{}","workspace_revision":{}}},)json"
      R"json("entries":{},"limits":{},"session_id":"{}"}})json",
      authority.grant_revision_, authority.workspace_grant_id_, authority.workspace_id_, authority.workspace_revision_, entries,
      limits_json, session_id);
}

// Freezes one snapshot by raw SQL against a fresh sibling agent session, cloning the whole
// interactive-turn lineage the admission triggers require. Written this way because the
// admission path deliberately selects the read tool alone: the surface mechanism has to be
// exercisable independently of the policy that decides what to put in it.
auto freeze_raw_snapshot(const std::filesystem::path& path, unsigned index,
                         const centurion::store::agent_tool_snapshot&                  reference,
                         std::span<const std::pair<std::string_view, std::string_view>> ordered_entries,
                         std::string_view digest) -> int {
  const auto tag         = std::format("{:03}", index);
  const auto run_id      = std::format("019b0000-0000-7000-8000-00000000c{}", tag);
  const auto entry_id    = std::format("019b0000-0000-7000-8000-00000000d{}", tag);
  const auto turn_id     = std::format("019b0000-0000-7000-8000-00000000e{}", tag);
  const auto activity_id = std::format("019b0000-0000-7000-8000-00000000a{}", tag);
  const auto context_id  = std::format("019b0000-0000-7000-8000-00000000b{}", tag);
  const auto console_id  = std::format("019b0000-0000-7000-8000-000000008{}", tag);
  const auto session_id  = std::format("019b0000-0000-7000-8000-00000000f{}", tag);
  const auto snapshot_id = std::format("019b0000-0000-7000-8000-000000009{}", tag);
  auto       sql         = std::format(R"sql(
insert into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('{16}', 'centurion:test:owner', 'open', 200, 200);
insert into workflow_runs (
  id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
  budget_snapshot_json, auto_resume, created_at, updated_at
) values (
  '{0}', '00000000-0000-7000-8000-0000000000c3', '{0}', 'runnable', '{{}}', '{{}}', '{{}}', 1, 201, 201
);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
values ('{1}', '{16}', 1, 'user_input', '{{}}', 202);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values ('{16}', '{0}', '{1}', 'chat_turn', 203);
insert into console_turns (
  id, console_session_id, input_entry_id, run_id, response_commit_key,
  terminal_notice_commit_key, status, created_at, updated_at
) values (
  '{2}', '{16}', '{1}', '{0}',
  'tool-response-{7}', 'tool-notice-{7}', 'accepted', 204, 204
);
insert into activities (
  id, run_id, command_key, activity_type, effect_class, reconciliation_policy_json,
  late_result_policy_json, status, input_json, input_sha256, retry_policy_json, created_at
) values (
  '{3}', '{0}', 'interactive.chat.turn.agent', 'agent.run', 'idempotent', '{{}}', '{{}}', 'pending', '{{}}',
  'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb', '{{}}', 205
);
insert into agent_context_snapshots (
  id, context_kind, console_session_id, turn_id, run_id, activity_id, workflow_input_sha256, model_profile,
  compiler_name, compiler_version, tokenizer_version, maximum_entries, maximum_bytes,
  maximum_tokens, selected_entry_count, selected_bytes, selected_tokens, truncated,
  snapshot_sha256, created_at
) values (
  '{4}', 'interactive_turn', '{16}', '{2}', '{0}', '{3}', null,
  'interactive.chat.default', 'fixture', '1', '1', 1, 2, 1, 1, 2, 1, 0,
  'cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc', 206
);
insert into agent_sessions (
  id, run_id, activity_id, context_snapshot_id, model_profile, status,
  maximum_model_attempts, maximum_model_tokens, started_at
) values ('{5}', '{0}', '{3}', '{4}', 'interactive.chat.default', 'running', 3, 4096, 207);
insert into agent_tool_snapshots (
  id, session_id, workspace_id, workspace_revision, workspace_grant_id, grant_revision,
  limits_json, snapshot_sha256, created_at
) values (
  '{8}', '{5}', '{9}', {10}, '{11}', {12},
  (select limits_json from agent_tool_snapshots where id = '{13}'), '{14}', {15}
);
)sql",
                                       run_id, entry_id, turn_id, activity_id, context_id, session_id, 0U, tag, snapshot_id, reference.authority_->workspace_id_,
                                       reference.authority_->workspace_revision_, reference.authority_->workspace_grant_id_,
                                       reference.authority_->grant_revision_, reference.id_, digest,
                                       reference.created_at_.time_since_epoch().count(), console_id);
  for (std::size_t entry = 0; entry < ordered_entries.size(); ++entry)
    sql += std::format(R"sql(
insert into agent_tool_snapshot_entries (snapshot_id, ordinal, tool_definition_id, definition_sha256)
values ('{}', {}, '{}', '{}');
)sql",
                       snapshot_id, entry + 1U, ordered_entries[entry].first, ordered_entries[entry].second);
  UNSCOPED_INFO(sql);
  auto outcome = execute_message(path, sql);
  UNSCOPED_INFO(outcome.second);
  return outcome.first;
}

auto raw_session_id(unsigned index) -> std::string {
  return std::format("019b0000-0000-7000-8000-00000000f{:03}", index);
}


constexpr std::pair<std::string_view, std::string_view> read_entry{centurion::store::workspace_read_file_definition_id,
                                                                  centurion::store::workspace_read_file_definition_sha256};
constexpr std::pair<std::string_view, std::string_view> write_entry{centurion::store::workspace_write_file_definition_id,
                                                                    centurion::store::workspace_write_file_definition_sha256};

} // namespace

TEST_CASE("the compiled registry holds the whole catalog at once and still refuses anything outside it",
          "[store][workspace][tool][registry][multi-tool]") {
  workspace_fixture fixture("registry-catalog");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);

  centurion::store::tool_registry_repository registry(database);
  // Admitted positive control first: both compiled definitions coexist. This is the exact
  // shape the previous single-definition rule refused, so it fails against the old rule and
  // cannot pass for an unrelated reason.
  REQUIRE(registry.reconcile(centurion::store::compiled_workspace_read_file_definition(at(400))).has_value());
  REQUIRE(registry.reconcile(centurion::store::compiled_workspace_write_file_definition(at(401))).has_value());
  auto read = registry.definition(centurion::store::workspace_read_file_definition_id);
  auto write = registry.definition(centurion::store::workspace_write_file_definition_id);
  REQUIRE(read.has_value());
  REQUIRE(write.has_value());
  REQUIRE(read->has_value());
  REQUIRE(write->has_value());
  CHECK((**read).capability_ == centurion::store::workspace_read_file_capability);
  CHECK((**write).capability_ == centurion::store::workspace_write_file_capability);
  // Reconciling either one again is still an exact replay, not a conflict, now that the other
  // is present.
  CHECK(registry.reconcile(centurion::store::compiled_workspace_read_file_definition(at(400))).has_value());

  // The set is closed, not open: an identity this build does not compile is still refused,
  // and the refusal is the unknown-definition conflict rather than the invalid-metadata one.
  REQUIRE(insert_definition(fixture.database_path(), "019b0000-0000-7000-8000-000000000191", "workspace.unknown.v1",
                            "idempotent_read", "filesystem.workspace.read", std::string(64U, 'e')) == SQLITE_OK);
  auto refused = registry.reconcile(centurion::store::compiled_workspace_read_file_definition(at(400)));
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == centurion::store::error_code::conflict);
  CHECK(refused.error().message() == "durable tool registry contains an unknown definition");
}

TEST_CASE("a frozen snapshot carries an ordered multi-tool surface and its digest covers that order",
          "[store][workspace][tool][snapshot][multi-tool]") {
  workspace_fixture fixture("snapshot-multi-tool");
  auto              database = open_database(fixture.database_path());
  auto              migrator = migrations();
  REQUIRE(migrator.run(database).value() == 27U);
  const auto frozen = seed_tool_lineage(database, fixture.database_path());
  REQUIRE(frozen.authority_.has_value());
  REQUIRE(frozen.entries_.size() == 1U);

  // Control on the replica, not on the system: if the manifest ever changes shape, this
  // fails here rather than letting every expectation below drift with it.
  constexpr std::array read_only{read_entry};
  CHECK(centurion::crypto::sha256_hex(
            snapshot_manifest_replica(frozen.session_id_, *frozen.authority_, frozen.limits_, read_only)) ==
        frozen.snapshot_sha256_);

  centurion::store::tool_registry_repository registry(database);
  REQUIRE(registry.reconcile(centurion::store::compiled_workspace_write_file_definition(at(200))).has_value());

  constexpr std::array read_then_write{read_entry, write_entry};
  constexpr std::array write_then_read{write_entry, read_entry};
  const auto           forward_digest = centurion::crypto::sha256_hex(
      snapshot_manifest_replica(raw_session_id(1), *frozen.authority_, frozen.limits_, read_then_write));
  const auto reversed_digest = centurion::crypto::sha256_hex(
      snapshot_manifest_replica(raw_session_id(2), *frozen.authority_, frozen.limits_, write_then_read));

  SECTION("an ordered two-tool surface is admitted and read back in ordinal order") {
    REQUIRE(freeze_raw_snapshot(fixture.database_path(), 1, frozen, read_then_write, forward_digest) == SQLITE_OK);
    auto loaded = registry.snapshot_for_session(raw_session_id(1));
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->has_value());
    REQUIRE((**loaded).entries_.size() == 2U);
    CHECK((**loaded).entries_[0].ordinal_ == 1U);
    CHECK((**loaded).entries_[0].tool_definition_id_ == centurion::store::workspace_read_file_definition_id);
    CHECK((**loaded).entries_[1].ordinal_ == 2U);
    CHECK((**loaded).entries_[1].tool_definition_id_ == centurion::store::workspace_write_file_definition_id);
  }

  SECTION("the reversed surface is a different frozen surface with a different digest") {
    CHECK(forward_digest != reversed_digest);
    // Admitted positive control for the reversed order under its *own* digest, so the
    // refusal below pins the digest rule rather than some hidden read-tool-first rule.
    REQUIRE(freeze_raw_snapshot(fixture.database_path(), 2, frozen, write_then_read, reversed_digest) == SQLITE_OK);
    auto loaded = registry.snapshot_for_session(raw_session_id(2));
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->has_value());
    REQUIRE((**loaded).entries_.size() == 2U);
    CHECK((**loaded).entries_[0].tool_definition_id_ == centurion::store::workspace_write_file_definition_id);
  }

  SECTION("a surface digested as if it held one tool is refused") {
    const auto understated = centurion::crypto::sha256_hex(
        snapshot_manifest_replica(raw_session_id(3), *frozen.authority_, frozen.limits_, read_only));
    REQUIRE(freeze_raw_snapshot(fixture.database_path(), 3, frozen, read_then_write, understated) == SQLITE_OK);
    auto refused = registry.snapshot_for_session(raw_session_id(3));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == centurion::store::error_code::invalid_data);
    CHECK(refused.error().message() == "agent tool snapshot digest is invalid");
  }

  SECTION("an entry naming a definition outside the compiled catalog is refused before the digest is even checked") {
    REQUIRE(insert_definition(fixture.database_path(), "019b0000-0000-7000-8000-000000000192", "workspace.probe.v2",
                              "idempotent_read", "filesystem.workspace.read", std::string(64U, 'f')) == SQLITE_OK);
    constexpr std::pair<std::string_view, std::string_view> uncompiled{"019b0000-0000-7000-8000-000000000192",
                                                                       "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"};
    const std::array                                        smuggled{read_entry, uncompiled};
    const auto                                              digest = centurion::crypto::sha256_hex(
        snapshot_manifest_replica(raw_session_id(4), *frozen.authority_, frozen.limits_, smuggled));
    REQUIRE(freeze_raw_snapshot(fixture.database_path(), 4, frozen, smuggled, digest) == SQLITE_OK);
    // The digest is internally consistent — the row would verify if the catalog check were
    // absent — so this pins the catalog rule, not the digest rule.
    auto refused = registry.snapshot_for_session(raw_session_id(4));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == centurion::store::error_code::invalid_data);
    CHECK(refused.error().message() == "agent tool snapshot shape or exact definition is invalid");
  }
}
