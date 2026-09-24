// @file command_policy_tests.cpp
// @brief Projecting the validated command policy durably (task 5793).
//
// The reason this table exists is that an execution must be able to say what
// the rules WERE when it ran, not what they are now. So the cases that matter
// are the ones where the policy CHANGES afterwards: the old revision has to
// survive, stay immutable, and stay reachable from the executions that ran
// under it.

#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

using centurion::store::command_execution_repository;
using centurion::store::command_execution_request;
using centurion::store::command_kind;
using centurion::store::command_policy_repository;
using centurion::store::error_code;

class policy_workspace {
  std::filesystem::path _path;

public:
  explicit policy_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-policy-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }
  ~policy_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }
  policy_workspace(const policy_workspace&)                    = delete;
  auto operator=(const policy_workspace&) -> policy_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto policy_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'790'000'000'000 + offset));
}

auto policy_uuid(std::uint64_t value) -> std::string {
  return std::format("019d0000-0000-7000-8000-{:012x}", value);
}

auto digest_of(char fill) -> std::string {
  return std::string(64, fill);
}

void run_sql(const std::filesystem::path& path, std::string_view sql, bool must_succeed = true) {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_exec(connection, "pragma foreign_keys = on", nullptr, nullptr, nullptr) == SQLITE_OK);
  char*      message{};
  const auto status   = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  const auto reported = message == nullptr ? std::string{} : std::string(message);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  INFO(reported);
  if (must_succeed) {
    REQUIRE(status == SQLITE_OK);
  } else {
    REQUIRE(status != SQLITE_OK);
  }
}

/** @brief A migrated database with the lineage an execution references. */
struct fixture {
  policy_workspace           workspace;
  centurion::store::database connection;
  std::string                activity_id = policy_uuid(0x03);
  std::string                attempt_id  = policy_uuid(0x04);

  explicit fixture(std::string_view name) : workspace(name), connection(open()) {
    auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
    REQUIRE(migrations.has_value());
    REQUIRE(migrations->run(connection).has_value());
    const auto path = workspace.database_path();
    const auto now  = policy_time().time_since_epoch().count();
    const auto sha  = digest_of('a');
    run_sql(path, std::format(R"sql(
insert into workflow_definitions (id, name, version, source, source_sha256, lua_version, engine_version, origin, created_at)
values ('{}', 'policy-tests', 1, 'return 1', '{}', '5.5', '1', 'builtin', {});
)sql",
                              policy_uuid(0x01), sha, now));
    run_sql(path, std::format(R"sql(
insert into workflow_runs (id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
  budget_snapshot_json, auto_resume, created_at, updated_at)
values ('{0}', '{1}', '{0}', 'running', '{{}}', '{{}}', '{{}}', 1, {2}, {2});
)sql",
                              policy_uuid(0x02), policy_uuid(0x01), now));
    run_sql(path, std::format(R"sql(
insert into activities (id, run_id, command_key, activity_type, effect_class, reconciliation_policy_json,
  late_result_policy_json, status, input_json, input_sha256, retry_policy_json, created_at)
values ('{}', '{}', 'exec-1', 'command.exec', 'at_most_once', '{{}}', '{{}}', 'pending', '{{}}', '{}', '{{}}', {});
)sql",
                              activity_id, policy_uuid(0x02), sha, now));
    run_sql(path, std::format(R"sql(
insert into activity_attempts (id, activity_id, ordinal, worker_id, lease_generation, dispatch_state, status, started_at)
values ('{}', '{}', 1, 'worker-1', 1, 'dispatched', 'running', {});
)sql",
                              attempt_id, activity_id, now));
  }

  [[nodiscard]] auto path() const -> std::filesystem::path {
    return workspace.database_path();
  }

  [[nodiscard]] auto execution(std::string_view id, std::string_view entry, std::string_view digest) const
      -> command_execution_request {
    return command_execution_request{
        .id_                   = std::string(id),
        .activity_id_          = activity_id,
        .attempt_id_           = attempt_id,
        .workspace_id_         = std::nullopt,
        .kind_                 = command_kind::command,
        .policy_entry_name_    = std::string(entry),
        .policy_digest_        = std::string(digest),
        .executable_path_      = "/bin/echo",
        .argument_digest_      = digest_of('a'),
        .intent_operation_key_ = "exec-1/attempt-1",
        .network_access_       = centurion::store::network_access::none,
        .started_at_           = policy_time(),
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

TEST_CASE("projecting an unchanged policy recovers its revision", "[store][policy][5793]") {
  // A daemon restarting with unchanged configuration must not invent a
  // revision, or the revision number would count restarts rather than changes.
  fixture                  fx("idempotent");
  command_policy_repository policies(fx.connection);

  auto first = policies.project(policy_uuid(0x100), "planar.cli", R"json({"allow":["/bin/echo"]})json", digest_of('b'),
                                policy_time());
  INFO((first.has_value() ? std::string_view{} : first.error().message()));
  REQUIRE(first.has_value());
  CHECK_FALSE(first->reprojected_);
  CHECK(first->policy_.revision_ == 1U);

  // A different identity for the same content: content decides identity, so
  // the minted id is ignored and the existing row comes back.
  auto again = policies.project(policy_uuid(0x101), "planar.cli", R"json({"allow":["/bin/echo"]})json", digest_of('b'),
                                policy_time(10));
  REQUIRE(again.has_value());
  CHECK(again->reprojected_);
  CHECK(again->policy_.id_ == first->policy_.id_);
  CHECK(again->policy_.revision_ == 1U);
}

TEST_CASE("a changed policy becomes a new revision", "[store][policy][5793]") {
  fixture                  fx("revisions");
  command_policy_repository policies(fx.connection);

  REQUIRE(policies.project(policy_uuid(0x110), "planar.cli", R"json({"allow":["/bin/echo"]})json", digest_of('c'),
                           policy_time())
              .has_value());
  auto changed = policies.project(policy_uuid(0x111), "planar.cli", R"json({"allow":["/bin/echo","/bin/cat"]})json",
                                  digest_of('d'), policy_time(10));
  REQUIRE(changed.has_value());
  CHECK_FALSE(changed->reprojected_);
  CHECK(changed->policy_.revision_ == 2U);

  SECTION("and the current revision is the latest") {
    auto current = policies.current("planar.cli");
    REQUIRE(current.has_value());
    REQUIRE(current->has_value());
    CHECK((*current)->revision_ == 2U);
    CHECK((*current)->digest_ == digest_of('d'));
  }

  SECTION("while the earlier revision stays readable") {
    // The whole point: an execution admitted under revision 1 must still be
    // able to say what revision 1 was.
    auto earlier = policies.find("planar.cli", digest_of('c'));
    REQUIRE(earlier.has_value());
    REQUIRE(earlier->has_value());
    CHECK((*earlier)->revision_ == 1U);
    CHECK((*earlier)->content_json_ == R"json({"allow":["/bin/echo"]})json");
  }
}

TEST_CASE("a projected revision cannot be edited", "[store][policy][5793]") {
  // Editing one in place would rewrite the rules past executions were admitted
  // under, which is the one thing this table exists to make impossible.
  fixture                  fx("immutable");
  command_policy_repository policies(fx.connection);
  REQUIRE(policies.project(policy_uuid(0x120), "planar.cli", R"json({"allow":[]})json", digest_of('e'), policy_time())
              .has_value());

  run_sql(fx.path(), R"sql(update command_policies set content_json = '{"allow":["/bin/sh"]}' where entry_name = 'planar.cli';)sql",
          false);
}

TEST_CASE("an execution cannot name a policy revision that was never projected", "[store][policy][5793]") {
  // Migration 0029 recorded the entry name and digest with nothing behind
  // them. This is the reference it promised: SQLite cannot add a foreign key
  // to an existing table, so a trigger enforces the same rule.
  fixture                      fx("unprojected");
  command_execution_repository executions(fx.connection);

  auto refused = executions.begin(fx.execution(policy_uuid(0x130), "planar.cli", digest_of('f')), policy_time(1));
  REQUIRE_FALSE(refused.has_value());
  INFO(refused.error().message());
  CHECK(refused.error().message().contains("policy"));

  SECTION("and is admitted once the policy is projected") {
    command_policy_repository policies(fx.connection);
    REQUIRE(policies.project(policy_uuid(0x131), "planar.cli", R"json({"allow":["/bin/echo"]})json", digest_of('f'),
                             policy_time())
                .has_value());

    auto admitted = executions.begin(fx.execution(policy_uuid(0x132), "planar.cli", digest_of('f')), policy_time(1));
    INFO((admitted.has_value() ? std::string_view{} : admitted.error().message()));
    REQUIRE(admitted.has_value());
    CHECK(admitted->admitted_);
  }
}

TEST_CASE("a revision with recorded executions cannot be deleted", "[store][policy][5793]") {
  // The rules an execution ran under must stay readable for as long as the
  // execution does.
  fixture                      fx("retained");
  command_policy_repository    policies(fx.connection);
  command_execution_repository executions(fx.connection);

  REQUIRE(policies.project(policy_uuid(0x140), "planar.cli", R"json({"allow":["/bin/echo"]})json", digest_of('1'),
                           policy_time())
              .has_value());
  REQUIRE(executions.begin(fx.execution(policy_uuid(0x141), "planar.cli", digest_of('1')), policy_time(1))->admitted_);

  run_sql(fx.path(), "delete from command_policies where entry_name = 'planar.cli';", false);

  SECTION("but an unreferenced revision can be") {
    REQUIRE(policies.project(policy_uuid(0x142), "other.entry", R"json({"allow":[]})json", digest_of('2'), policy_time())
                .has_value());
    run_sql(fx.path(), "delete from command_policies where entry_name = 'other.entry';");
  }
}

TEST_CASE("a policy projection is refused before anything is written", "[store][policy][5793]") {
  fixture                  fx("validation");
  command_policy_repository policies(fx.connection);

  const auto refused = [&](std::string_view id, std::string_view entry, std::string_view content, std::string_view digest,
                           std::string_view because) {
    INFO(because);
    auto result = policies.project(id, entry, content, digest, policy_time());
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code() == error_code::invalid_data);
  };

  refused("not-a-uuid", "planar.cli", "{}", digest_of('3'), "an identity that is not a canonical UUIDv7");
  refused(policy_uuid(0x150), "", "{}", digest_of('3'), "no entry name");
  refused(policy_uuid(0x151), "planar.cli", "{}", "short", "a digest that is not a SHA-256");
  refused(policy_uuid(0x152), "planar.cli", "", digest_of('3'), "no frozen content");

  auto none = policies.current("planar.cli");
  REQUIRE(none.has_value());
  CHECK_FALSE(none->has_value());
}

TEST_CASE("an entry with no revisions has no current one", "[store][policy][5793]") {
  // Returning an empty policy rather than nothing would read as a policy that
  // allows nothing, which is a different and dangerous answer.
  fixture                  fx("absent");
  command_policy_repository policies(fx.connection);

  auto current = policies.current("never.projected");
  REQUIRE(current.has_value());
  CHECK_FALSE(current->has_value());

  auto found = policies.find("never.projected", digest_of('4'));
  REQUIRE(found.has_value());
  CHECK_FALSE(found->has_value());
}
