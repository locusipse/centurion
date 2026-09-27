// @file workspace_execution_lease_tests.cpp
// @brief The per-workspace exclusive execution lease (task 5805, ADR-0059).
//
// The claims under test are about what CANNOT happen: two commands running in
// one workspace, a lease outliving the execution that took it, an outcome
// recorded without the workspace being given back. Each is exercised by trying
// to do the forbidden thing through the repository, not by asserting that the
// happy path still works.

#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

using centurion::store::command_admission;
using centurion::store::command_execution_outcome;
using centurion::store::command_execution_repository;
using centurion::store::command_execution_request;
using centurion::store::command_kind;
using centurion::store::command_terminal_class;
using centurion::store::error_code;

/** @brief A temp database directory removed with the case. */
class lease_workspace {
  std::filesystem::path _path;

public:
  explicit lease_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-lease-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~lease_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  lease_workspace(const lease_workspace&)                    = delete;
  auto operator=(const lease_workspace&) -> lease_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto lease_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'790'000'000'000 + offset));
}

auto lease_uuid(std::uint64_t value) -> std::string {
  return std::format("019d0000-0000-7000-8000-{:012x}", value);
}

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

/** @brief Run one statement that must be accepted, failing the case where it is not. */
void seed(const std::filesystem::path& path, std::string_view sql) {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_exec(connection, "pragma foreign_keys = on", nullptr, nullptr, nullptr) == SQLITE_OK);
  char*      message{};
  const auto status   = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  const auto reported = message == nullptr ? std::string{} : std::string(message);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  INFO(sql);
  INFO(reported);
  REQUIRE(status == SQLITE_OK);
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

constexpr std::string_view sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

struct lineage {
  std::string definition_id   = lease_uuid(0x01);
  std::string run_id          = lease_uuid(0x02);
  std::string activity_id     = lease_uuid(0x03);
  std::string first_attempt   = lease_uuid(0x04);
  std::string second_attempt  = lease_uuid(0x05);
  std::string workspace_id    = lease_uuid(0x06);
  std::string other_workspace = lease_uuid(0x07);
};

/** @brief Create the rows a command execution and a lease must reference. */
auto seed_lineage(const std::filesystem::path& path) -> lineage {
  const lineage ids;
  seed(path, std::format(R"sql(
insert into workflow_definitions (
  id, name, version, source, source_sha256, lua_version, engine_version, origin, created_at
) values ('{}', 'lease-tests', 1, 'return 1\n', '{}', '5.5', '1', 'builtin', {});
)sql",
                         ids.definition_id, sha, lease_time().time_since_epoch().count()));
  seed(path, std::format(R"sql(
insert into workflow_runs (
  id, definition_id, root_run_id, status, input_json, policy_snapshot_json,
  budget_snapshot_json, auto_resume, created_at, updated_at
) values ('{0}', '{1}', '{0}', 'running', '{{}}', '{{}}', '{{}}', 1, {2}, {2});
)sql",
                         ids.run_id, ids.definition_id, lease_time().time_since_epoch().count()));
  seed(path, std::format(R"sql(
insert into activities (
  id, run_id, command_key, activity_type, effect_class, reconciliation_policy_json,
  late_result_policy_json, status, input_json, input_sha256, retry_policy_json, created_at
) values ('{}', '{}', 'exec-1', 'command.exec', 'at_most_once', '{{}}', '{{}}', 'pending',
          '{{}}', '{}', '{{}}', {});
)sql",
                         ids.activity_id, ids.run_id, sha, lease_time().time_since_epoch().count()));
  for (const auto& [attempt, ordinal] :
       {std::pair{std::cref(ids.first_attempt), 1}, std::pair{std::cref(ids.second_attempt), 2}}) {
    seed(path, std::format(R"sql(
insert into activity_attempts (
  id, activity_id, ordinal, worker_id, lease_generation, dispatch_state, status, started_at
) values ('{}', '{}', {}, 'worker-1', {}, 'dispatched', 'running', {});
)sql",
                           attempt.get(), ids.activity_id, ordinal, ordinal, lease_time().time_since_epoch().count()));
  }
  // Migration 0031: an execution may not name an unprojected policy revision.
  // Projected ONCE, outside the workspace loop: the entry/digest pair is
  // unique, so a second insert would fail.
  seed(path, std::format(R"sql(
insert into command_policies (id, entry_name, revision, digest, content_json, recorded_at)
values ('{}', 'planar.cli', 1, '{}', '{{}}', {});
)sql",
                         lease_uuid(0x08), sha, lease_time().time_since_epoch().count()));

  for (const auto& workspace : {std::cref(ids.workspace_id), std::cref(ids.other_workspace)}) {
    seed(path, std::format(R"sql(
insert into workspaces (
  id, kind, workspace_key, canonical_host_path, canonical_daemon_path, mount_mode,
  registration_mode, status, created_at, updated_at
) values ('{0}', 'registered_root', 'lease-{0}', '/tmp/lease', '/tmp/lease', 'read_write',
          'host_native', 'active', {1}, {1});
)sql",
                           workspace.get(), lease_time().time_since_epoch().count()));
  }
  return ids;
}

/** @brief A valid request, varying only what a case is about. */
auto command_for(const lineage& ids, std::string_view id, std::optional<std::string> workspace, std::string_view attempt)
    -> command_execution_request {
  return command_execution_request{
      .id_                   = std::string(id),
      .activity_id_          = ids.activity_id,
      .attempt_id_           = std::string(attempt),
      .workspace_id_         = std::move(workspace),
      .kind_                 = command_kind::command,
      .policy_entry_name_    = "planar.cli",
      .policy_digest_        = std::string(sha),
      .executable_path_      = "/bin/echo",
      .argument_digest_      = std::string(sha),
      .intent_operation_key_ = "exec-1/attempt-1",
      .started_at_           = lease_time(),
  };
}

auto completed_at(std::int64_t offset) -> command_execution_outcome {
  return command_execution_outcome{
      .terminal_class_         = command_terminal_class::completed,
      .exit_status_            = 0,
      .termination_signal_     = std::nullopt,
      .transcript_artifact_id_ = std::nullopt,
      .usage_json_             = std::nullopt,
      .completed_at_           = lease_time(offset),
  };
}

/** @brief A database with migrations applied and lineage seeded. */
struct fixture {
  lease_workspace            workspace;
  centurion::store::database connection;
  lineage                    ids;

  explicit fixture(std::string_view name) : workspace(name), connection(open_database(workspace.database_path())) {
    auto migrations = load_migrations();
    REQUIRE(migrations.run(connection).has_value());
    ids = seed_lineage(workspace.database_path());
  }

  [[nodiscard]] auto path() const -> std::filesystem::path {
    return workspace.database_path();
  }
};

} // namespace

TEST_CASE("a second command in a leased workspace is refused rather than queued", "[store][exec][lease][5805]") {
  fixture                      fx("busy");
  command_execution_repository executions(fx.connection);

  auto first =
      executions.begin(command_for(fx.ids, lease_uuid(0x100), fx.ids.workspace_id, fx.ids.first_attempt), lease_time(30'000));
  INFO((first.has_value() ? std::string_view{} : first.error().message()));
  REQUIRE(first.has_value());
  REQUIRE(first->admitted_);
  REQUIRE(first->lease_.has_value());
  CHECK(first->lease_->workspace_id_ == fx.ids.workspace_id);
  CHECK(first->lease_->execution_id_ == lease_uuid(0x100));
  // The owner is what reconciliation keys on when a daemon dies holding this.
  CHECK(first->lease_->owning_attempt_id_ == fx.ids.first_attempt);

  auto second =
      executions.begin(command_for(fx.ids, lease_uuid(0x101), fx.ids.workspace_id, fx.ids.second_attempt), lease_time(30'000));
  INFO((second.has_value() ? std::string_view{} : second.error().message()));
  REQUIRE(second.has_value());
  CHECK_FALSE(second->admitted_);
  CHECK_FALSE(second->lease_.has_value());

  // Refused, but not forgotten: the attempt is durable history, classified so
  // a reader can tell "could not run" from "ran and failed".
  auto refused_class = executions.terminal_class_of(lease_uuid(0x101));
  REQUIRE(refused_class.has_value());
  REQUIRE(refused_class->has_value());
  CHECK(**refused_class == command_terminal_class::workspace_busy);

  // And it took nothing from the first holder.
  auto held = executions.lease_for(fx.ids.workspace_id);
  REQUIRE(held.has_value());
  REQUIRE(held->has_value());
  CHECK((*held)->execution_id_ == lease_uuid(0x100));
  CHECK(scalar(fx.path(), "select count(*) from workspace_execution_leases") == 1);
}

TEST_CASE("exclusivity holds across connections, not just within one", "[store][exec][lease][5805]") {
  // Every other case here drives one connection, where a repository could
  // appear exclusive by accident of sharing state. Two daemons — or two
  // threads with their own connections — are the case that matters, and the
  // lease has to be decided by what is committed rather than by anything held
  // in memory.
  fixture fx("cross-connection");
  auto    second_connection = open_database(fx.path());

  command_execution_repository first(fx.connection);
  command_execution_repository second(second_connection);

  auto taken = first.begin(command_for(fx.ids, lease_uuid(0x1a0), fx.ids.workspace_id, fx.ids.first_attempt), lease_time(30'000));
  REQUIRE(taken.has_value());
  REQUIRE(taken->admitted_);

  auto contended =
      second.begin(command_for(fx.ids, lease_uuid(0x1a1), fx.ids.workspace_id, fx.ids.second_attempt), lease_time(30'000));
  INFO((contended.has_value() ? std::string_view{} : contended.error().message()));
  REQUIRE(contended.has_value());
  CHECK_FALSE(contended->admitted_);
  CHECK(scalar(fx.path(), "select count(*) from workspace_execution_leases") == 1);

  // And the release is visible across the boundary too: the second connection
  // takes the workspace once the first gives it back.
  REQUIRE(first.finish(lease_uuid(0x1a0), completed_at(50)).has_value());
  auto after_release =
      second.begin(command_for(fx.ids, lease_uuid(0x1a2), fx.ids.workspace_id, fx.ids.second_attempt), lease_time(30'000));
  REQUIRE(after_release.has_value());
  CHECK(after_release->admitted_);
  CHECK((*second.lease_for(fx.ids.workspace_id))->execution_id_ == lease_uuid(0x1a2));
}

TEST_CASE("a busy workspace does not block a different one", "[store][exec][lease][5805]") {
  // The lease is per workspace, so serialising one must not serialise the host.
  fixture                      fx("independent");
  command_execution_repository executions(fx.connection);

  REQUIRE(executions.begin(command_for(fx.ids, lease_uuid(0x110), fx.ids.workspace_id, fx.ids.first_attempt), lease_time(30'000))
              ->admitted_);
  auto elsewhere =
      executions.begin(command_for(fx.ids, lease_uuid(0x111), fx.ids.other_workspace, fx.ids.second_attempt), lease_time(30'000));
  REQUIRE(elsewhere.has_value());
  CHECK(elsewhere->admitted_);
  CHECK(scalar(fx.path(), "select count(*) from workspace_execution_leases") == 2);
}

TEST_CASE("a command with no workspace takes no lease and is always admitted", "[store][exec][lease][5805]") {
  fixture                      fx("workspaceless");
  command_execution_repository executions(fx.connection);

  auto first  = executions.begin(command_for(fx.ids, lease_uuid(0x120), std::nullopt, fx.ids.first_attempt), lease_time(1));
  auto second = executions.begin(command_for(fx.ids, lease_uuid(0x121), std::nullopt, fx.ids.second_attempt), lease_time(1));
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  CHECK(first->admitted_);
  CHECK(second->admitted_);
  CHECK_FALSE(first->lease_.has_value());
  CHECK(scalar(fx.path(), "select count(*) from workspace_execution_leases") == 0);
}

TEST_CASE("every terminal outcome releases the workspace", "[store][exec][lease][5805]") {
  // Completion, deadline, cancellation and spawn failure are one code path, so
  // none of them can forget to give the workspace back. Each is driven here
  // because "the path is shared" is an implementation claim, and the contract
  // is that the workspace is free afterwards.
  struct ending {
    std::string_view            name;
    command_terminal_class      terminal;
    std::optional<std::int64_t> exit_status;
    std::optional<std::int64_t> signal;
  };
  const auto endings = std::array{
      ending{"completed", command_terminal_class::completed, 0, std::nullopt},
      ending{"failed", command_terminal_class::failed, 3, std::nullopt},
      ending{"timed out", command_terminal_class::timed_out, std::nullopt, 15},
      ending{"cancelled", command_terminal_class::cancelled, std::nullopt, 9},
      ending{"spawn failed", command_terminal_class::spawn_failed, std::nullopt, std::nullopt},
  };

  for (const auto& ended : endings) {
    INFO(ended.name);
    fixture                      fx("release");
    command_execution_repository executions(fx.connection);
    REQUIRE(
        executions.begin(command_for(fx.ids, lease_uuid(0x130), fx.ids.workspace_id, fx.ids.first_attempt), lease_time(30'000))
            ->admitted_);
    REQUIRE(scalar(fx.path(), "select count(*) from workspace_execution_leases") == 1);

    auto finished = executions.finish(lease_uuid(0x130), command_execution_outcome{
                                                             .terminal_class_         = ended.terminal,
                                                             .exit_status_            = ended.exit_status,
                                                             .termination_signal_     = ended.signal,
                                                             .transcript_artifact_id_ = std::nullopt,
                                                             .usage_json_             = std::nullopt,
                                                             .completed_at_           = lease_time(50),
                                                         });
    INFO((finished.has_value() ? std::string_view{} : finished.error().message()));
    REQUIRE(finished.has_value());

    CHECK(scalar(fx.path(), "select count(*) from workspace_execution_leases") == 0);
    auto recorded = executions.terminal_class_of(lease_uuid(0x130));
    REQUIRE(recorded.has_value());
    REQUIRE(recorded->has_value());
    CHECK(**recorded == ended.terminal);

    // The workspace is genuinely free: the next command takes it.
    auto next =
        executions.begin(command_for(fx.ids, lease_uuid(0x131), fx.ids.workspace_id, fx.ids.second_attempt), lease_time(30'000));
    REQUIRE(next.has_value());
    CHECK(next->admitted_);
  }
}

TEST_CASE("an unfinished execution does not read as a completed one", "[store][exec][lease][5805]") {
  // `terminal_class` is NOT NULL, so a running row must store something. An
  // execution interrupted by a crash and never finished must not be readable
  // as a success nobody observed.
  fixture                      fx("running");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(command_for(fx.ids, lease_uuid(0x140), fx.ids.workspace_id, fx.ids.first_attempt), lease_time(30'000))
              ->admitted_);

  auto running = executions.terminal_class_of(lease_uuid(0x140));
  REQUIRE(running.has_value());
  CHECK_FALSE(running->has_value());
  CHECK(scalar(fx.path(), "select count(*) from command_executions where terminal_class = 'completed'") == 0);
}

TEST_CASE("an outcome is recorded once", "[store][exec][lease][5805]") {
  fixture                      fx("once");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(command_for(fx.ids, lease_uuid(0x150), fx.ids.workspace_id, fx.ids.first_attempt), lease_time(30'000))
              ->admitted_);
  REQUIRE(executions.finish(lease_uuid(0x150), completed_at(50)).has_value());

  // A second finish would rewrite history, and — because release rides along —
  // could release a lease a LATER command now holds.
  auto again = executions.finish(lease_uuid(0x150), completed_at(60));
  REQUIRE_FALSE(again.has_value());
  CHECK(again.error().code() == error_code::invalid_state);

  auto absent = executions.finish(lease_uuid(0x1ff), completed_at(60));
  REQUIRE_FALSE(absent.has_value());
  CHECK(absent.error().code() == error_code::not_found);
}

TEST_CASE("finishing one command frees only its own workspace", "[store][exec][lease][5805]") {
  // A release must not be a host-wide event. Deleting more than the finishing
  // execution's own lease would hand every other workspace to whoever asked
  // next, while each of those commands was still running in it.
  //
  // Release is keyed on the execution rather than on the execution's
  // workspace. Those two are indistinguishable today — the record-once guard
  // means a finish can only ever reach a lease the finishing execution still
  // holds — so this case does not discriminate between them, and no comment
  // here should claim otherwise. The execution key is kept because it stays
  // correct if that guard is ever relaxed.
  fixture                      fx("targeted");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(command_for(fx.ids, lease_uuid(0x160), fx.ids.workspace_id, fx.ids.first_attempt), lease_time(30'000))
              ->admitted_);
  REQUIRE(
      executions.begin(command_for(fx.ids, lease_uuid(0x161), fx.ids.other_workspace, fx.ids.second_attempt), lease_time(30'000))
          ->admitted_);

  REQUIRE(executions.finish(lease_uuid(0x160), completed_at(50)).has_value());

  auto freed = executions.lease_for(fx.ids.workspace_id);
  REQUIRE(freed.has_value());
  CHECK_FALSE(freed->has_value());
  auto untouched = executions.lease_for(fx.ids.other_workspace);
  REQUIRE(untouched.has_value());
  REQUIRE(untouched->has_value());
  CHECK((*untouched)->execution_id_ == lease_uuid(0x161));
}

TEST_CASE("an expired lease is still held", "[store][exec][lease][5805]") {
  // Expiry bounds how long a caller waits. It is not evidence the holder is
  // gone — it cannot tell a crashed daemon from a slow command — so it never
  // frees the workspace on its own.
  fixture                      fx("expiry");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(command_for(fx.ids, lease_uuid(0x170), fx.ids.workspace_id, fx.ids.first_attempt), lease_time(1))
              ->admitted_);

  auto held = executions.lease_for(fx.ids.workspace_id);
  REQUIRE(held.has_value());
  REQUIRE(held->has_value());
  CHECK((*held)->expires_at_ == lease_time(1));

  // Long past that expiry, the workspace is still busy.
  auto later =
      executions.begin(command_for(fx.ids, lease_uuid(0x171), fx.ids.workspace_id, fx.ids.second_attempt), lease_time(9'000'000));
  REQUIRE(later.has_value());
  CHECK_FALSE(later->admitted_);
}

TEST_CASE("a command execution is refused before it is recorded when its frozen description is wrong",
          "[store][exec][lease][5805]") {
  fixture                      fx("validation");
  command_execution_repository executions(fx.connection);

  const auto refused = [&](command_execution_request request, std::string_view because) {
    INFO(because);
    auto result = executions.begin(request, lease_time(30'000));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code() == error_code::invalid_data);
  };

  auto relative             = command_for(fx.ids, lease_uuid(0x180), fx.ids.workspace_id, fx.ids.first_attempt);
  relative.executable_path_ = "echo";
  // PATH is never consulted (ADR-0058), so a relative name has no meaning here.
  refused(relative, "a relative executable");

  auto bad_digest             = command_for(fx.ids, lease_uuid(0x181), fx.ids.workspace_id, fx.ids.first_attempt);
  bad_digest.argument_digest_ = "not-a-digest";
  refused(bad_digest, "an argument digest that is not a SHA-256");

  auto no_intent                  = command_for(fx.ids, lease_uuid(0x182), fx.ids.workspace_id, fx.ids.first_attempt);
  no_intent.intent_operation_key_ = "";
  refused(no_intent, "no intent operation key");

  auto bad_id = command_for(fx.ids, "not-a-uuid", fx.ids.workspace_id, fx.ids.first_attempt);
  refused(bad_id, "an identity that is not a canonical UUIDv7");

  // A refusal writes nothing at all: no ledger row, and no lease.
  CHECK(scalar(fx.path(), "select count(*) from command_executions") == 0);
  CHECK(scalar(fx.path(), "select count(*) from workspace_execution_leases") == 0);
}

TEST_CASE("an outcome that describes no real process is refused", "[store][exec][lease][5805]") {
  fixture                      fx("outcome-validation");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(command_for(fx.ids, lease_uuid(0x190), fx.ids.workspace_id, fx.ids.first_attempt), lease_time(30'000))
              ->admitted_);

  const auto refused = [&](command_execution_outcome outcome, std::string_view because) {
    INFO(because);
    auto result = executions.finish(lease_uuid(0x190), outcome);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code() == error_code::invalid_data);
  };

  refused(command_execution_outcome{.terminal_class_         = command_terminal_class::completed,
                                    .exit_status_            = 0,
                                    .termination_signal_     = 9,
                                    .transcript_artifact_id_ = std::nullopt,
                                    .usage_json_             = std::nullopt,
                                    .completed_at_           = lease_time(50)},
          "a child cannot both exit and be signalled");
  refused(command_execution_outcome{.terminal_class_         = command_terminal_class::completed,
                                    .exit_status_            = std::nullopt,
                                    .termination_signal_     = std::nullopt,
                                    .transcript_artifact_id_ = std::nullopt,
                                    .usage_json_             = std::nullopt,
                                    .completed_at_           = lease_time(50)},
          "a child that ran ended somehow");
  refused(command_execution_outcome{.terminal_class_         = command_terminal_class::spawn_failed,
                                    .exit_status_            = 0,
                                    .termination_signal_     = std::nullopt,
                                    .transcript_artifact_id_ = std::nullopt,
                                    .usage_json_             = std::nullopt,
                                    .completed_at_           = lease_time(50)},
          "a child that never started has no exit status");

  // A refused outcome leaves the command running and the workspace held, which
  // is the honest state: nothing has been observed about how it ended.
  auto still_running = executions.terminal_class_of(lease_uuid(0x190));
  REQUIRE(still_running.has_value());
  CHECK_FALSE(still_running->has_value());
  CHECK(scalar(fx.path(), "select count(*) from workspace_execution_leases") == 1);
}

TEST_CASE("an unconfirmed termination records its ending and keeps the lease for the survivor check",
          "[store][exec][lease][6940]") {
  // Decision 1153: after SIGKILL something of the group may survive, still
  // writing to the workspace. The outcome is recorded with its real class,
  // and the lease stays held until the survivor check releases it.
  fixture                      fx("unconfirmed");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(command_for(fx.ids, lease_uuid(0x200), fx.ids.workspace_id, fx.ids.first_attempt), lease_time(30'000))
              ->admitted_);

  auto unconfirmed                     = completed_at(40);
  unconfirmed.terminal_class_          = command_terminal_class::timed_out;
  unconfirmed.exit_status_             = std::nullopt;
  unconfirmed.termination_signal_      = 9;
  unconfirmed.termination_unconfirmed_ = true;
  // Releasing before the ending is recorded is refused: nothing to release yet.
  CHECK_FALSE(executions.release_unconfirmed(lease_uuid(0x200)).has_value());
  REQUIRE(executions.finish(lease_uuid(0x200), unconfirmed).has_value());
  CHECK(scalar(fx.path(), "select termination_unconfirmed from command_executions where terminal_class = 'timed_out'") == 1);

  // Still held: a second command is refused, not admitted beside a survivor.
  auto held = executions.lease_for(fx.ids.workspace_id);
  REQUIRE(held.has_value());
  REQUIRE(held->has_value());
  CHECK((*held)->execution_id_ == lease_uuid(0x200));
  CHECK_FALSE(
      executions.begin(command_for(fx.ids, lease_uuid(0x201), fx.ids.workspace_id, fx.ids.second_attempt), lease_time(30'000))
          ->admitted_);

  // The survivor check gives it back, once.
  REQUIRE(executions.release_unconfirmed(lease_uuid(0x200)).has_value());
  auto freed = executions.lease_for(fx.ids.workspace_id);
  REQUIRE(freed.has_value());
  CHECK_FALSE(freed->has_value());
  CHECK_FALSE(executions.release_unconfirmed(lease_uuid(0x200)).has_value());
}

TEST_CASE("only an unconfirmed ending can be released by the survivor check", "[store][exec][lease][6940]") {
  fixture                      fx("confirmed-release");
  command_execution_repository executions(fx.connection);
  REQUIRE(executions.begin(command_for(fx.ids, lease_uuid(0x210), fx.ids.workspace_id, fx.ids.first_attempt), lease_time(30'000))
              ->admitted_);
  // Still running: its lease is not the survivor check's to take.
  CHECK_FALSE(executions.release_unconfirmed(lease_uuid(0x210)).has_value());
  CHECK(scalar(fx.path(), "select count(*) from workspace_execution_leases") == 1);
  // Finished confirmed: already released by finish(), nothing to give back.
  REQUIRE(executions.finish(lease_uuid(0x210), completed_at(40)).has_value());
  CHECK_FALSE(executions.release_unconfirmed(lease_uuid(0x210)).has_value());
  // A command that never started has no termination to leave unconfirmed.
  auto never                     = completed_at(41);
  never.terminal_class_          = command_terminal_class::spawn_failed;
  never.exit_status_             = std::nullopt;
  never.termination_unconfirmed_ = true;
  REQUIRE(
      executions.begin(command_for(fx.ids, lease_uuid(0x211), fx.ids.workspace_id, fx.ids.second_attempt), lease_time(30'000))
          ->admitted_);
  CHECK_FALSE(executions.finish(lease_uuid(0x211), never).has_value());
}
