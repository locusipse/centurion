// @file command_network_access_tests.cpp
// @brief The network posture a supervised command is admitted under (task 6586).
//
// What is under test is a RECORD of authorization, not a containment boundary.
// Host-native the child runs as the daemon's uid on the daemon's network
// namespace, so `none` means nobody granted it network access — not that the
// kernel would refuse it a socket. The cases below assert what the ledger says
// and deliberately assert nothing about what a command could reach, because
// asserting containment this layer does not provide is how a reader ends up
// trusting a guarantee that was never there.

#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

using centurion::store::command_execution_repository;
using centurion::store::command_execution_request;
using centurion::store::command_kind;
using centurion::store::default_network_access;
using centurion::store::network_access;
using centurion::store::network_capability;

class network_workspace {
  std::filesystem::path _path;

public:
  explicit network_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-network-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }
  ~network_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }
  network_workspace(const network_workspace&)                    = delete;
  auto operator=(const network_workspace&) -> network_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto network_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'790'000'000'000 + offset));
}

auto network_uuid(std::uint64_t value) -> std::string {
  return std::format("019d0000-0000-7000-8000-{:012x}", value);
}

constexpr std::string_view sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

void seed(const std::filesystem::path& path, std::string_view sql) {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_exec(connection, "pragma foreign_keys = on", nullptr, nullptr, nullptr) == SQLITE_OK);
  char*      message{};
  const auto status   = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  const auto reported = message == nullptr ? std::string{} : std::string(message);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  INFO(reported);
  REQUIRE(status == SQLITE_OK);
}

auto scalar_text(const std::filesystem::path& path, std::string_view sql) -> std::string {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query{};
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(query, 0));
  std::string value(text == nullptr ? "" : text);
  sqlite3_finalize(query);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return value;
}

/** @brief A migrated database with the lineage a command execution references. */
struct fixture {
  network_workspace          workspace;
  centurion::store::database connection;
  std::string                activity_id = network_uuid(0x03);
  std::string                attempt_id  = network_uuid(0x04);

  explicit fixture(std::string_view name) : workspace(name), connection(open()) {
    auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
    REQUIRE(migrations.has_value());
    REQUIRE(migrations->run(connection).has_value());
    const auto path = workspace.database_path();
    const auto now  = network_time().time_since_epoch().count();
    seed(path, std::format(R"sql(
insert into workflow_definitions (
  id, name, version, source, source_sha256, lua_version, engine_version, origin, created_at
) values ('{}', 'network-tests', 1, 'return 1\n', '{}', '5.5', '1', 'builtin', {});
)sql",
                           network_uuid(0x01), sha, now));
    seed(path, std::format(R"sql(
insert into workflow_runs (
  id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
  budget_snapshot_json, auto_resume, created_at, updated_at
) values ('{0}', '{1}', '{0}', 'running', '{{}}', '{{}}', '{{}}', 1, {2}, {2});
)sql",
                           network_uuid(0x02), network_uuid(0x01), now));
    seed(path, std::format(R"sql(
insert into activities (
  id, run_id, command_key, activity_type, effect_class, reconciliation_policy_json,
  late_result_policy_json, status, input_json, input_sha256, retry_policy_json, created_at
) values ('{}', '{}', 'exec-1', 'command.exec', 'at_most_once', '{{}}', '{{}}', 'pending',
          '{{}}', '{}', '{{}}', {});
)sql",
                           activity_id, network_uuid(0x02), sha, now));
    // Migration 0031: an execution may not name an unprojected policy revision.
    seed(path, std::format(R"sql(
insert into command_policies (id, entry_name, revision, digest, content_json, recorded_at)
values ('{}', 'planar.cli', 1, '{}', '{{}}', {});
)sql",
                           network_uuid(0x05), sha, now));
    seed(path, std::format(R"sql(
insert into activity_attempts (
  id, activity_id, ordinal, worker_id, lease_generation, dispatch_state, status, started_at
) values ('{}', '{}', 1, 'worker-1', 1, 'dispatched', 'running', {});
)sql",
                           attempt_id, activity_id, now));
  }

  [[nodiscard]] auto path() const -> std::filesystem::path {
    return workspace.database_path();
  }

  [[nodiscard]] auto request(std::string_view id, command_kind kind) const -> command_execution_request {
    return command_execution_request{
        .id_                   = std::string(id),
        .activity_id_          = activity_id,
        .attempt_id_           = attempt_id,
        .workspace_id_         = std::nullopt,
        .kind_                 = kind,
        .policy_entry_name_    = "planar.cli",
        .policy_digest_        = std::string(sha),
        .executable_path_      = "/bin/echo",
        .argument_digest_      = std::string(sha),
        .intent_operation_key_ = "exec-1/attempt-1",
        .network_access_       = default_network_access(kind),
        .started_at_           = network_time(),
    };
  }

private:
  auto open() -> centurion::store::database {
    auto opened = centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path()});
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }
};

} // namespace

TEST_CASE("a workflow's own command is network-off by default", "[store][exec][network][6586]") {
  // Plan 983 task 5801: a command has no business reaching the network unless
  // something says so, so the default is the restrictive one.
  CHECK(default_network_access(command_kind::command) == network_access::none);
  CHECK(network_capability(network_access::none).empty());
}

TEST_CASE("a provider agent declares outbound network as a capability", "[store][exec][network][6586]") {
  // Reaching a model endpoint is the whole point of that process, so its
  // posture is declared rather than assumed — and it names the same capability
  // string the rest of the contract vocabulary uses.
  CHECK(default_network_access(command_kind::provider_agent) == network_access::outbound);
  CHECK(network_capability(network_access::outbound) == "network.outbound");
}

TEST_CASE("the ledger records the posture each command was admitted under", "[store][exec][network][6586]") {
  fixture                      fx("recorded");
  command_execution_repository executions(fx.connection);

  auto plain = executions.begin(fx.request(network_uuid(0x100), command_kind::command), network_time(1));
  INFO((plain.has_value() ? std::string_view{} : plain.error().message()));
  REQUIRE(plain.has_value());
  REQUIRE(plain->admitted_);

  auto agent = executions.begin(fx.request(network_uuid(0x101), command_kind::provider_agent), network_time(1));
  REQUIRE(agent.has_value());
  REQUIRE(agent->admitted_);

  auto recorded_plain = executions.network_access_of(network_uuid(0x100));
  REQUIRE(recorded_plain.has_value());
  REQUIRE(recorded_plain->has_value());
  CHECK(**recorded_plain == network_access::none);

  auto recorded_agent = executions.network_access_of(network_uuid(0x101));
  REQUIRE(recorded_agent.has_value());
  REQUIRE(recorded_agent->has_value());
  CHECK(**recorded_agent == network_access::outbound);

  SECTION("an unknown execution has no posture rather than a default one") {
    // Returning `none` for a row that does not exist would be indistinguishable
    // from a real network-off command, which is the one confusion this column
    // must not create.
    auto absent = executions.network_access_of(network_uuid(0x1ff));
    REQUIRE(absent.has_value());
    CHECK_FALSE(absent->has_value());
  }
}

TEST_CASE("an execution stored without a posture reads as network-off", "[store][exec][network][6586]") {
  // Rows written before migration 0030, and any writer that omits the column,
  // must land on the restrictive value. An unknown posture that read as
  // `outbound` would silently widen what the record claims was authorized.
  fixture fx("default");
  seed(fx.path(), std::format(R"sql(
insert into command_executions (
  id, activity_id, attempt_id, kind, policy_entry_name, policy_digest, executable_path,
  argument_digest, intent_operation_key, started_at
) values ('{}', '{}', '{}', 'command', 'planar.cli', '{}', '/bin/echo', '{}', 'exec-1/attempt-1', {});
)sql",
                              network_uuid(0x110), fx.activity_id, fx.attempt_id, sha, sha,
                              network_time().time_since_epoch().count()));

  CHECK(scalar_text(fx.path(), std::format("select network_access from command_executions where id = '{}'",
                                           network_uuid(0x110))) == "none");
}

TEST_CASE("the ledger refuses a network posture nobody defined", "[store][exec][network][6586]") {
  // Constrained rather than free text, so a reader never has to interpret a
  // value that was never a posture.
  fixture    fx("constraint");
  sqlite3*   connection{};
  const auto path = fx.path();
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  const auto statement = std::format(R"sql(
insert into command_executions (
  id, activity_id, attempt_id, kind, policy_entry_name, policy_digest, executable_path,
  argument_digest, intent_operation_key, started_at, network_access
) values ('{}', '{}', '{}', 'command', 'planar.cli', '{}', '/bin/echo', '{}', 'exec-1/attempt-1', {}, 'everything');
)sql",
                                     network_uuid(0x120), fx.activity_id, fx.attempt_id, sha, sha,
                                     network_time().time_since_epoch().count());
  CHECK(sqlite3_exec(connection, statement.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

TEST_CASE("migration 0030 survives an up, down and up roundtrip", "[store][exec][network][migration][6586]") {
  fixture fx("roundtrip");
  auto    migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());

  const auto column_count = [&] {
    sqlite3* connection{};
    REQUIRE(sqlite3_open_v2(fx.path().c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt* query{};
    REQUIRE(sqlite3_prepare_v2(connection,
                               "select count(*) from pragma_table_info('command_executions') where name = 'network_access'",
                               -1, &query, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(query) == SQLITE_ROW);
    const auto value = sqlite3_column_int64(query, 0);
    sqlite3_finalize(query);
    REQUIRE(sqlite3_close(connection) == SQLITE_OK);
    return value;
  };

  CHECK(column_count() == 1);

  // Reverting drops the column; the lineage that has nothing to do with it
  // must survive, which is the half worth asserting.
  // 0032 and 0031 sit above 0030, so both step down first.
  REQUIRE(migrations->revert(fx.connection).has_value());
  REQUIRE(migrations->revert(fx.connection).has_value());
  REQUIRE(migrations->revert(fx.connection).has_value());
  CHECK(column_count() == 0);
  CHECK(scalar_text(fx.path(), "select count(*) from activity_attempts") == "1");

  REQUIRE(migrations->run(fx.connection).has_value());
  CHECK(column_count() == 1);
  CHECK(scalar_text(fx.path(), "select count(*) from activity_attempts") == "1");
}
