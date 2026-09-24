// @file command_execution_ledger_tests.cpp
// @brief The command execution ledger and the per-workspace lease (migration
// 0029, plan 1047 tasks 6583/5805).
//
// A migration test that only proves "up, down and up again did not error"
// proves very little. These constraints exist so nobody ever has to interpret
// a row that should not exist, so each one is exercised against a row that
// tries to break it — and every such row is inserted over REAL lineage, since
// a row rejected by a foreign key would satisfy a CHECK assertion without ever
// reaching the CHECK.

#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

/** @brief A temp database directory removed with the case. */
class ledger_workspace {
  std::filesystem::path _root;

public:
  explicit ledger_workspace(std::string_view tag)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-ledger-{}-{}", tag,
                          std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
  }

  ~ledger_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }

  ledger_workspace(const ledger_workspace&)                    = delete;
  auto operator=(const ledger_workspace&) -> ledger_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _root / "centurion.db";
  }
};

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto load_migrations() -> centurion::store::migrator {
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  return std::move(*migrations);
}

auto ledger_uuid(std::uint64_t value) -> std::string {
  return std::format("019d0000-0000-7000-8000-{:012x}", value);
}

/**
 * @brief Run one statement with foreign keys ON, reporting whether SQLite took it.
 * @return true when the row was accepted, false when any constraint refused it.
 */
auto execute(const std::filesystem::path& path, std::string_view sql, std::string* why = nullptr) -> bool {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_exec(connection, "pragma foreign_keys = on", nullptr, nullptr, nullptr) == SQLITE_OK);
  const auto status = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, nullptr);
  if (why != nullptr) {
    // Carried OUT to the caller rather than INFO'd here: an INFO in this scope
    // is gone by the time the caller's REQUIRE fails, which is exactly when
    // the message is worth having.
    *why = status == SQLITE_OK ? "" : sqlite3_errmsg(connection);
  }
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return status == SQLITE_OK;
}

/** @brief Insert a statement that MUST be accepted, failing the case here if it is not. */
void seed(const std::filesystem::path& path, std::string_view sql) {
  std::string why;
  const auto  accepted = execute(path, sql, &why);
  INFO(sql);
  INFO(why);
  REQUIRE(accepted);
}

auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query{};
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  const auto value = sqlite3_column_int64(query, 0);
  sqlite3_finalize(query);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return value;
}

auto table_exists(const std::filesystem::path& path, std::string_view name) -> bool {
  return scalar(path, std::format("select count(*) from sqlite_master where type = 'table' and name = '{}'", name)) ==
         1;
}

constexpr std::string_view sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
constexpr std::int64_t     now = 1'790'000'000'000;

/** @brief The identifiers a command execution and a lease must reference. */
struct lineage {
  std::string definition_id = ledger_uuid(0x01);
  std::string run_id        = ledger_uuid(0x02);
  std::string activity_id   = ledger_uuid(0x03);
  std::string attempt_id    = ledger_uuid(0x04);
  std::string second_attempt_id = ledger_uuid(0x05);
  std::string workspace_id  = ledger_uuid(0x06);
};

/**
 * @brief Create the definition, run, activity, attempts and workspace an
 *        execution row points at.
 *
 * Written as raw SQL rather than through the repositories because this is a
 * schema test: it must keep working if a repository's shape changes, and it
 * must not depend on a writer that does not exist yet for this table.
 */
auto seed_lineage(const std::filesystem::path& path) -> lineage {
  const lineage ids;

  seed(path, std::format(R"sql(
insert into workflow_definitions (
  id, name, version, source, source_sha256, lua_version, engine_version, origin, created_at
) values ('{}', 'command-execution-ledger-tests', 1, 'return 1\n', '{}', '5.5', '1', 'builtin', {});
)sql",
                         ids.definition_id, sha, now));

  seed(path, std::format(R"sql(
insert into workflow_runs (
  id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
  budget_snapshot_json, auto_resume, created_at, updated_at
) values ('{0}', '{1}', '{0}', 'running', '{{}}', '{{}}', '{{}}', 1, {2}, {2});
)sql",
                         ids.run_id, ids.definition_id, now));

  seed(path, std::format(R"sql(
insert into activities (
  id, run_id, command_key, activity_type, effect_class, reconciliation_policy_json,
  late_result_policy_json, status, input_json, input_sha256, retry_policy_json, created_at
) values ('{}', '{}', 'exec-1', 'command.exec', 'at_most_once', '{{}}', '{{}}', 'pending',
          '{{}}', '{}', '{{}}', {});
)sql",
                         ids.activity_id, ids.run_id, sha, now));

  for (const auto& [attempt, ordinal] :
       {std::pair{std::cref(ids.attempt_id), 1}, std::pair{std::cref(ids.second_attempt_id), 2}}) {
    seed(path, std::format(R"sql(
insert into activity_attempts (
  id, activity_id, ordinal, worker_id, lease_generation, dispatch_state, status, started_at
) values ('{}', '{}', {}, 'worker-1', {}, 'dispatched', 'running', {});
)sql",
                           attempt.get(), ids.activity_id, ordinal, ordinal, now));
  }

  // The policy revision every execution below is admitted against. Migration
  // 0031 requires one: an execution may not name a revision nobody projected.
  seed(path, std::format(R"sql(
insert into command_policies (id, entry_name, revision, digest, content_json, recorded_at)
values ('{}', 'planar.cli', 1, '{}', '{{}}', {});
)sql",
                         ledger_uuid(0x07), sha, now));

  seed(path, std::format(R"sql(
insert into workspaces (
  id, kind, workspace_key, canonical_host_path, canonical_daemon_path, mount_mode,
  registration_mode, status, created_at, updated_at
) values ('{0}', 'registered_root', 'ledger-tests', '/tmp/ledger', '/tmp/ledger', 'read_write',
          'host_native', 'active', {1}, {1});
)sql",
                         ids.workspace_id, now));

  return ids;
}

/** @brief The fields a ledger row varies over, so each case states only what it is about. */
struct execution_row {
  std::string      id;
  std::string_view kind            = "command";
  std::string_view terminal_class  = "completed";
  std::string_view exit_status     = "0";
  std::string_view signal          = "null";
  std::string_view argument_digest = sha;
  std::string_view policy_digest   = sha;
};

auto insert_execution(const std::filesystem::path& path, const lineage& ids, const execution_row& row) -> bool {
  return execute(path, std::format(R"sql(
insert into command_executions (
  id, activity_id, attempt_id, workspace_id, kind, policy_entry_name, policy_digest,
  executable_path, argument_digest, intent_operation_key, terminal_class,
  exit_status, termination_signal, started_at, completed_at
) values ('{}', '{}', '{}', '{}', '{}', 'planar.cli', '{}', '/bin/echo', '{}', 'exec-1/attempt-1',
          '{}', {}, {}, {}, {});
)sql",
                                   row.id, ids.activity_id, ids.attempt_id, ids.workspace_id, row.kind,
                                   row.policy_digest, row.argument_digest, row.terminal_class, row.exit_status,
                                   row.signal, now, now + 50));
}

} // namespace

TEST_CASE("the command execution ledger survives an up, down and up roundtrip over populated lineage",
          "[store][migration][exec][6583]") {
  const ledger_workspace workspace("roundtrip");
  const auto             path       = workspace.database_path();
  auto                   connection = open_database(path);
  auto                   migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());

  REQUIRE(table_exists(path, "command_executions"));
  REQUIRE(table_exists(path, "workspace_execution_leases"));

  const auto ids = seed_lineage(path);
  REQUIRE(insert_execution(path, ids, execution_row{.id = ledger_uuid(0x101)}));
  seed(path, std::format(R"sql(
insert into workspace_execution_leases (workspace_id, execution_id, owning_attempt_id, acquired_at, expires_at)
values ('{}', '{}', '{}', {}, {});
)sql",
                         ids.workspace_id, ledger_uuid(0x101), ids.attempt_id, now, now + 30'000));

  const auto tables_before = scalar(path, "select count(*) from sqlite_master where type = 'table'");

  // Reverting drops both tables — that is what reversing a create-table means,
  // and the rows in them go with it. The lineage they hung off is a different
  // migration's and must be untouched, which is the interesting half: a down
  // that took activities or workspaces with it would destroy history the
  // ledger merely referenced.
  // 0032, 0031 and 0030 sit above 0029 — recorded columns, a policy table and
  // another column — so all step down first and leave 0029 under test. Prepended
  // rather than renumbered, per this repository's convention for a ladder.
  REQUIRE(migrations.revert(connection).has_value());
  REQUIRE(migrations.revert(connection).has_value());
  REQUIRE(migrations.revert(connection).has_value());
  REQUIRE(migrations.revert(connection).has_value());
  CHECK_FALSE(table_exists(path, "command_executions"));
  CHECK_FALSE(table_exists(path, "workspace_execution_leases"));
  CHECK(scalar(path, "select count(*) from activities") == 1);
  CHECK(scalar(path, "select count(*) from activity_attempts") == 2);
  CHECK(scalar(path, "select count(*) from workspaces") == 1);

  // Up again: the schema comes back whole, and still accepts the same row.
  REQUIRE(migrations.run(connection).has_value());
  CHECK(table_exists(path, "command_executions"));
  CHECK(table_exists(path, "workspace_execution_leases"));
  CHECK(scalar(path, "select count(*) from sqlite_master where type = 'table'") == tables_before);

  // 0031's down dropped `command_policies` with everything in it, so the
  // policy has to be projected again before an execution may name it. That is
  // the rule working, not an inconvenience: an execution must never reference
  // a revision that is not there.
  seed(path, std::format(R"sql(
insert into command_policies (id, entry_name, revision, digest, content_json, recorded_at)
values ('{}', 'planar.cli', 1, '{}', '{{}}', {});
)sql",
                         ledger_uuid(0x09), sha, now));
  CHECK(insert_execution(path, ids, execution_row{.id = ledger_uuid(0x102)}));
}

TEST_CASE("the ledger refuses executions no reader could interpret", "[store][migration][exec][6583]") {
  const ledger_workspace workspace("constraints");
  const auto             path       = workspace.database_path();
  auto                   connection = open_database(path);
  auto                   migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  const auto ids = seed_lineage(path);

  // The control: the row every section below mutates one field of is accepted
  // as written. Without this, a section could pass because of the field it did
  // not touch.
  REQUIRE(insert_execution(path, ids, execution_row{.id = ledger_uuid(0x200)}));

  SECTION("an unknown kind is refused") {
    // Ceilings and network posture are chosen per kind (tasks 6585/6586), so a
    // kind nobody defined is a row those decisions cannot be applied to.
    CHECK_FALSE(insert_execution(path, ids, execution_row{.id = ledger_uuid(0x201), .kind = "sorcery"}));
    CHECK(insert_execution(path, ids, execution_row{.id = ledger_uuid(0x202), .kind = "provider_agent"}));
  }

  SECTION("an unknown terminal class is refused") {
    CHECK_FALSE(
        insert_execution(path, ids, execution_row{.id = ledger_uuid(0x203), .terminal_class = "mysteriously-gone"}));
  }

  SECTION("a digest that is not a lowercase sha256 is refused") {
    CHECK_FALSE(
        insert_execution(path, ids, execution_row{.id = ledger_uuid(0x204), .argument_digest = "not-a-digest"}));
    CHECK_FALSE(insert_execution(
        path, ids,
        execution_row{.id              = ledger_uuid(0x205),
                      .argument_digest = "0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef"}));
    CHECK_FALSE(insert_execution(path, ids, execution_row{.id = ledger_uuid(0x206), .policy_digest = "short"}));
  }

  SECTION("a command that never started carries no exit status and no signal") {
    // `spawn_failed` and `workspace_busy` mean no child ever existed. A status
    // next to either would be a number with nothing behind it.
    for (const auto never_ran : {"spawn_failed", "workspace_busy"}) {
      INFO(never_ran);
      CHECK_FALSE(insert_execution(
          path, ids, execution_row{.id = ledger_uuid(0x210), .terminal_class = never_ran, .exit_status = "0"}));
      CHECK_FALSE(insert_execution(path, ids,
                                   execution_row{.id             = ledger_uuid(0x211),
                                                 .terminal_class = never_ran,
                                                 .exit_status    = "null",
                                                 .signal         = "9"}));
    }
    CHECK(insert_execution(path, ids,
                           execution_row{.id             = ledger_uuid(0x212),
                                         .terminal_class = "spawn_failed",
                                         .exit_status    = "null",
                                         .signal         = "null"}));
  }

  SECTION("a command that ran ended exactly one way") {
    // A child either exited with a status or died of a signal. Both at once,
    // or neither, describes no process that ever existed.
    CHECK_FALSE(insert_execution(
        path, ids, execution_row{.id = ledger_uuid(0x218), .exit_status = "0", .signal = "9"}));
    CHECK_FALSE(insert_execution(
        path, ids, execution_row{.id = ledger_uuid(0x219), .exit_status = "null", .signal = "null"}));
  }

  SECTION("a command that ran records how it ended") {
    CHECK(insert_execution(path, ids, execution_row{.id = ledger_uuid(0x220), .terminal_class = "failed", .exit_status = "3"}));
    CHECK(insert_execution(path, ids,
                           execution_row{.id             = ledger_uuid(0x221),
                                         .terminal_class = "timed_out",
                                         .exit_status    = "null",
                                         .signal         = "15"}));
    CHECK(scalar(path, "select count(*) from command_executions") == 3);
  }

  SECTION("an execution must name lineage that exists") {
    // Referenced `on delete restrict`, so a ledger row can never be orphaned
    // from — or outlive — the work it describes.
    CHECK_FALSE(execute(path, std::format(R"sql(
insert into command_executions (
  id, activity_id, attempt_id, kind, policy_entry_name, policy_digest, executable_path,
  argument_digest, intent_operation_key, terminal_class, exit_status, started_at
) values ('{}', '{}', '{}', 'command', 'planar.cli', '{}', '/bin/echo', '{}', 'exec-1/attempt-1',
          'completed', 0, {});
)sql",
                                          ledger_uuid(0x230), ledger_uuid(0xdead), ids.attempt_id, sha, sha, now)));
    CHECK_FALSE(execute(path, "delete from activities"));
  }

  SECTION("an execution is running or it is over, never half of each") {
    // `completed_at` alone separates the two states. A row with an outcome and
    // no completion time, or a completion time and no outcome, is neither one
    // nor the other, and a reader would have to guess.
    // `spawn_failed` is the terminal class here because it needs neither an
    // exit status nor a signal, so only the pairing under test decides the
    // outcome of each insert.
    const auto row = [&](std::string_view id, std::string_view terminal, const std::string& completed) {
      return execute(path, std::format(R"sql(
insert into command_executions (
  id, activity_id, attempt_id, kind, policy_entry_name, policy_digest, executable_path,
  argument_digest, intent_operation_key, terminal_class, started_at, completed_at
) values ('{}', '{}', '{}', 'command', 'planar.cli', '{}', '/bin/echo', '{}', 'exec-1/attempt-1',
          {}, {}, {});
)sql",
                                       id, ids.activity_id, ids.attempt_id, sha, sha, terminal, now, completed));
    };
    const auto ended = std::format("{}", now + 10);

    // Running: no class, no completion.
    CHECK(row(ledger_uuid(0x240), "null", "null"));
    // Over: both.
    CHECK(row(ledger_uuid(0x241), "'spawn_failed'", ended));
    // Neither.
    CHECK_FALSE(row(ledger_uuid(0x242), "'spawn_failed'", "null"));
    CHECK_FALSE(row(ledger_uuid(0x243), "null", ended));
  }

  SECTION("a running execution carries no exit status and no signal") {
    CHECK_FALSE(execute(path, std::format(R"sql(
insert into command_executions (
  id, activity_id, attempt_id, kind, policy_entry_name, policy_digest, executable_path,
  argument_digest, intent_operation_key, terminal_class, exit_status, started_at
) values ('{}', '{}', '{}', 'command', 'planar.cli', '{}', '/bin/echo', '{}', 'exec-1/attempt-1',
          null, 0, {});
)sql",
                                          ledger_uuid(0x244), ids.activity_id, ids.attempt_id, sha, sha, now)));
  }

  SECTION("arguments are never stored, only their digest") {
    // Task 5808 redacts an argument tail at the telemetry surface because it
    // can carry a secret; the same reasoning is why there is no column for it
    // here. If one is ever added, this fails and the redaction question gets
    // asked again.
    CHECK(scalar(path, "select count(*) from pragma_table_info('command_executions') where name in "
                       "('arguments', 'arguments_json', 'argv', 'command_line')") == 0);
  }

  SECTION("process identity is not duplicated into this ledger") {
    // It lives in `activity_effect_records` (ADR-0045/0046). A second copy
    // would give recovery two answers and no rule for choosing between them.
    CHECK(scalar(path, "select count(*) from pragma_table_info('command_executions') where name in "
                       "('process_pid', 'process_start_token', 'process_group')") == 0);
  }
}

TEST_CASE("a workspace holds at most one execution lease", "[store][migration][exec][5805][6583]") {
  const ledger_workspace workspace("lease");
  const auto             path       = workspace.database_path();
  auto                   connection = open_database(path);
  auto                   migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  const auto ids = seed_lineage(path);
  REQUIRE(insert_execution(path, ids, execution_row{.id = ledger_uuid(0x300)}));
  REQUIRE(insert_execution(path, ids, execution_row{.id = ledger_uuid(0x301)}));

  const auto take = [&](std::string_view execution, std::string_view attempt) {
    return execute(path, std::format(R"sql(
insert into workspace_execution_leases (workspace_id, execution_id, owning_attempt_id, acquired_at, expires_at)
values ('{}', '{}', '{}', {}, {});
)sql",
                                     ids.workspace_id, execution, attempt, now, now + 30'000));
  };

  REQUIRE(take(ledger_uuid(0x300), ids.attempt_id));

  // The exclusivity IS the primary key: a second holder cannot be inserted at
  // all, so no counter or advisory convention can drift out of agreement with
  // what the table says. A different execution and a different attempt still
  // cannot get in.
  CHECK_FALSE(take(ledger_uuid(0x301), ids.second_attempt_id));
  CHECK(scalar(path, "select count(*) from workspace_execution_leases") == 1);

  SECTION("the lease is released by deleting it, and then the next holder may take it") {
    seed(path, std::format("delete from workspace_execution_leases where workspace_id = '{}';", ids.workspace_id));
    CHECK(take(ledger_uuid(0x301), ids.second_attempt_id));
  }

  SECTION("an expiry earlier than its acquisition is refused") {
    // Expiry is advisory — it bounds a wait, it never authorizes stealing —
    // but a window that closes before it opens is not a bound at all.
    seed(path, std::format("delete from workspace_execution_leases where workspace_id = '{}';", ids.workspace_id));
    CHECK_FALSE(execute(path, std::format(R"sql(
insert into workspace_execution_leases (workspace_id, execution_id, owning_attempt_id, acquired_at, expires_at)
values ('{}', '{}', '{}', {}, {});
)sql",
                                          ids.workspace_id, ledger_uuid(0x300), ids.attempt_id, now, now - 1)));
  }

  SECTION("the owner and the execution behind a held lease cannot be deleted") {
    // Reconciliation keys on the owner when a daemon dies holding a lease, so
    // the owner must still be there to key on.
    //
    // The owner is deliberately the SECOND attempt, which no execution row
    // references: deleting the first would be refused by
    // `command_executions.attempt_id` no matter what the lease says, so a case
    // written against it would pass with the lease's own restrict removed.
    seed(path, std::format("delete from workspace_execution_leases where workspace_id = '{}';", ids.workspace_id));
    REQUIRE(take(ledger_uuid(0x300), ids.second_attempt_id));
    CHECK_FALSE(execute(path, std::format("delete from activity_attempts where id = '{}';", ids.second_attempt_id)));

    CHECK_FALSE(execute(path, std::format("delete from command_executions where id = '{}';", ledger_uuid(0x300))));
    CHECK_FALSE(execute(path, std::format("delete from workspaces where id = '{}';", ids.workspace_id)));
  }
}
