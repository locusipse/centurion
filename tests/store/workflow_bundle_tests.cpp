/**
 * @file
 * @brief Verifies immutable host-installed workflow bundles and non-console run admission (migration 0026).
 *
 * The suite covers idempotent installation on the whole frozen tuple, refusal of a redefinition, row immutability,
 * the ledger-principal and bidirectional console-link fences on an admission, authorized enumeration, and a populated
 * migration up/down/up roundtrip together with the downgrade refusal.
 */
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

class bundle_workspace {
  std::filesystem::path _path;

public:
  explicit bundle_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-workflow-bundle-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~bundle_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  bundle_workspace(const bundle_workspace&)                    = delete;
  auto operator=(const bundle_workspace&) -> bundle_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto bundle_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'792'000'000'000 + offset));
}

auto bundle_uuid(std::uint64_t value) -> std::string {
  return std::format("019f0000-0000-7000-8000-{:012x}", value);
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

/** Run one raw statement and report the trigger message it aborted with, if any. */
auto raw_failure(const std::filesystem::path& path, std::string_view sql) -> std::string {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_exec(connection, "PRAGMA foreign_keys = ON", nullptr, nullptr, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code     = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  const auto reported = message == nullptr ? std::string{} : std::string(message);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  CHECK(code != SQLITE_OK);
  return reported;
}

/** Run one raw statement that must succeed, so a later refusal cannot be an artifact of invalid setup. */
auto raw_ok(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_exec(connection, "PRAGMA foreign_keys = ON", nullptr, nullptr, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code     = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  const auto reported = message == nullptr ? std::string{} : std::string(message);
  sqlite3_free(message);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  INFO(reported);
  REQUIRE(code == SQLITE_OK);
}

auto reindex_definition(std::string id = bundle_uuid(0x01), std::string source = "return function() end")
    -> centurion::store::workflow_definition {
  return centurion::store::workflow_definition{
      .id_                    = std::move(id),
      .name_                  = "acme.reindex",
      .version_               = 1,
      .source_                = std::move(source),
      .source_sha256_         = std::string(64, 'a'),
      .lua_version_           = "lua-5.5",
      .engine_version_        = "centurion-1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = centurion::store::workflow_origin::file,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = bundle_time(),
  };
}

constexpr std::string_view minimal_contract = R"json({"schema_version":1,"required":{},"additional_properties":true})json";

auto reindex_identity(std::vector<std::string> principals = {"centurion:host:a"}) -> centurion::store::workflow_bundle_identity {
  return centurion::store::workflow_bundle_identity{
      .name_                  = "acme.reindex",
      .version_               = 1,
      .input_contract_json_   = std::string(minimal_contract),
      .input_contract_sha256_ = std::string(64, 'c'),
      .authorized_principals_ = std::move(principals),
  };
}

auto install_request(std::string id, centurion::store::workflow_bundle_identity identity,
                     centurion::store::workflow_definition definition) -> centurion::store::install_workflow_bundle_request {
  return centurion::store::install_workflow_bundle_request{.id_           = std::move(id),
                                                           .identity_     = std::move(identity),
                                                           .definition_   = std::move(definition),
                                                           .installed_at_ = bundle_time()};
}

} // namespace

TEST_CASE("installing an unchanged bundle is idempotent and a changed one is refused", "[store][bundle][SCN-2662]") {
  bundle_workspace workspace("install");
  auto             connection = open_database(workspace.database_path());
  auto             migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::store::bundle_repository bundles(connection);

  auto first = bundles.install(install_request(bundle_uuid(0x10), reindex_identity(), reindex_definition()));
  INFO((first.has_value() ? std::string_view{} : first.error().message()));
  REQUIRE(first.has_value());
  CHECK_FALSE(first->reinstalled_);
  CHECK(first->bundle_.qualified_name_ == "acme.reindex@1");
  CHECK(first->bundle_.definition_id_ == bundle_uuid(0x01));

  // A host restart mints a fresh definition identifier for unchanged source, so
  // identity must be decided by content: the reinstall recovers the original row
  // rather than colliding or minting a second definition.
  auto again = bundles.install(install_request(bundle_uuid(0x11), reindex_identity(), reindex_definition(bundle_uuid(0x02))));
  INFO((again.has_value() ? std::string_view{} : again.error().message()));
  REQUIRE(again.has_value());
  CHECK(again->reinstalled_);
  CHECK(again->bundle_.id_ == first->bundle_.id_);
  CHECK(again->bundle_.definition_id_ == first->bundle_.definition_id_);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_bundles") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_definitions") == 1);

  // A changed authorization set under an installed name and version is a
  // redefinition of an admission contract, which is exactly what immutability
  // forbids. Selection must stay unambiguous, so this is a conflict rather than
  // a second row.
  auto widened = bundles.install(
      install_request(bundle_uuid(0x12), reindex_identity({"centurion:host:a", "centurion:host:b"}), reindex_definition()));
  REQUIRE_FALSE(widened.has_value());
  CHECK(widened.error().code() == centurion::store::error_code::conflict);

  // So is a changed implementation behind the same name and version.
  auto reimplemented = bundles.install(install_request(bundle_uuid(0x13), reindex_identity(),
                                                       reindex_definition(bundle_uuid(0x03), "return function() return 1 end")));
  REQUIRE_FALSE(reimplemented.has_value());
  CHECK(reimplemented.error().code() == centurion::store::error_code::conflict);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_bundles") == 1);
}

TEST_CASE("an installed bundle row cannot be rewritten or removed", "[store][bundle][SCN-2664]") {
  bundle_workspace workspace("immutable");
  auto             connection = open_database(workspace.database_path());
  auto             migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::store::bundle_repository bundles(connection);
  REQUIRE(bundles.install(install_request(bundle_uuid(0x20), reindex_identity(), reindex_definition())).has_value());
  REQUIRE(connection.close().has_value());

  CHECK(raw_failure(workspace.database_path(),
                    R"sql(update workflow_bundles set authorized_principals_json = '["centurion:host:b"]')sql") ==
        "workflow bundles are immutable");
  CHECK(raw_failure(workspace.database_path(), "delete from workflow_bundles") == "workflow bundles are immutable");
}

TEST_CASE("authorized enumeration excludes a bundle the principal cannot start", "[store][bundle][SCN-2663]") {
  bundle_workspace workspace("enumerate");
  auto             connection = open_database(workspace.database_path());
  auto             migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::store::bundle_repository bundles(connection);

  REQUIRE(bundles.install(install_request(bundle_uuid(0x30), reindex_identity({"centurion:host:a"}), reindex_definition()))
              .has_value());
  auto other_identity      = reindex_identity({"centurion:host:b"});
  other_identity.name_     = "acme.report";
  auto other_definition    = reindex_definition(bundle_uuid(0x04));
  other_definition.name_   = "acme.report";
  other_definition.source_ = "return function() return 2 end";
  REQUIRE(bundles.install(install_request(bundle_uuid(0x31), other_identity, other_definition)).has_value());

  auto visible = bundles.authorized_bundles("centurion:host:a", std::nullopt, 10);
  INFO((visible.has_value() ? std::string_view{} : visible.error().message()));
  REQUIRE(visible.has_value());
  REQUIRE(visible->size() == 1);
  CHECK(visible->front().identity_.name_ == "acme.reindex");

  auto stranger = bundles.authorized_bundles("centurion:host:z", std::nullopt, 10);
  REQUIRE(stranger.has_value());
  CHECK(stranger->empty());

  // An empty authorization set is not a wildcard: a bundle nobody is authorized
  // for is inert rather than open.
  auto open_identity      = reindex_identity({});
  open_identity.name_     = "acme.inert";
  auto open_definition    = reindex_definition(bundle_uuid(0x05));
  open_definition.name_   = "acme.inert";
  open_definition.source_ = "return function() return 3 end";
  REQUIRE(bundles.install(install_request(bundle_uuid(0x32), open_identity, open_definition)).has_value());
  auto still_hidden = bundles.authorized_bundles("centurion:host:z", std::nullopt, 10);
  REQUIRE(still_hidden.has_value());
  CHECK(still_hidden->empty());
}

TEST_CASE("a bundle admission is fenced to its ledger principal and excludes console authority", "[store][bundle][SCN-2664]") {
  bundle_workspace workspace("admission");
  auto             connection = open_database(workspace.database_path());
  auto             migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  auto installed = bundles.install(install_request(bundle_uuid(0x40), reindex_identity(), reindex_definition()));
  REQUIRE(installed.has_value());

  const auto identity = centurion::store::rpc_request_identity{.principal_      = "centurion:host:a",
                                                               .request_id_     = bundle_uuid(0x50),
                                                               .api_version_    = "centurion.v1",
                                                               .service_        = "centurion.v1.RunService",
                                                               .method_         = "StartBundleRun",
                                                               .request_sha256_ = std::string(64, 'd')};
  auto       created  = workflows.create_run(
      centurion::store::new_workflow_run{.id_                    = bundle_uuid(0x60),
                                         .definition_id_         = installed->bundle_.definition_id_,
                                         .parent_run_id_         = std::nullopt,
                                         .root_run_id_           = std::nullopt,
                                         .continued_from_run_id_ = std::nullopt,
                                         .history_generation_    = 0,
                                         .parent_command_key_    = std::nullopt,
                                         .input_json_            = "{}",
                                         .policy_snapshot_json_  = "{}",
                                         .budget_snapshot_json_  = "{}",
                                         .auto_resume_           = true,
                                         .event_id_              = bundle_uuid(0x61),
                                         .correlation_id_        = bundle_uuid(0x60),
                                         .started_payload_json_  = "{}",
                                         .created_at_            = bundle_time()},
      identity, {}, std::nullopt,
      centurion::store::new_bundle_admission{.bundle_id_ = installed->bundle_.id_, .principal_ = "centurion:host:a"});
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());

  auto admission = bundles.admission(bundle_uuid(0x60));
  REQUIRE(admission.has_value());
  REQUIRE(admission->has_value());
  CHECK((**admission).principal_ == "centurion:host:a");
  CHECK((**admission).bundle_id_ == installed->bundle_.id_);

  // An admission that names a principal the request was not made under is
  // refused in the store, before it can become the authorization target for
  // reading that run.
  auto forged = workflows.create_run(
      centurion::store::new_workflow_run{.id_                    = bundle_uuid(0x62),
                                         .definition_id_         = installed->bundle_.definition_id_,
                                         .parent_run_id_         = std::nullopt,
                                         .root_run_id_           = std::nullopt,
                                         .continued_from_run_id_ = std::nullopt,
                                         .history_generation_    = 0,
                                         .parent_command_key_    = std::nullopt,
                                         .input_json_            = "{}",
                                         .policy_snapshot_json_  = "{}",
                                         .budget_snapshot_json_  = "{}",
                                         .auto_resume_           = true,
                                         .event_id_              = bundle_uuid(0x63),
                                         .correlation_id_        = bundle_uuid(0x62),
                                         .started_payload_json_  = "{}",
                                         .created_at_            = bundle_time(10)},
      centurion::store::rpc_request_identity{.principal_      = "centurion:host:a",
                                             .request_id_     = bundle_uuid(0x51),
                                             .api_version_    = "centurion.v1",
                                             .service_        = "centurion.v1.RunService",
                                             .method_         = "StartBundleRun",
                                             .request_sha256_ = std::string(64, 'e')},
      {}, std::nullopt,
      centurion::store::new_bundle_admission{.bundle_id_ = installed->bundle_.id_, .principal_ = "centurion:host:b"});
  REQUIRE_FALSE(forged.has_value());
  CHECK(forged.error().code() == centurion::store::error_code::invalid_data);
  REQUIRE(connection.close().has_value());

  // Build genuine console lineage first: an open session and a real
  // command_request entry. Without this the link insert would be refused by a
  // migration-0005 guard instead, and the assertion below would pass for a
  // reason that has nothing to do with the bundle fence.
  raw_ok(workspace.database_path(),
         std::format("insert into console_sessions (id, owner_principal, title, status, last_entry_sequence, created_at, "
                     "updated_at) values ('{}', 'centurion:host:a', null, 'open', 0, 1, 1)",
                     bundle_uuid(0x70)));
  raw_ok(workspace.database_path(),
         std::format("insert into console_entries (id, console_session_id, sequence, kind, rpc_request_id, commit_key, "
                     "content_json, created_at) values ('{}', '{}', 1, 'command_request', null, null, '{{}}', 1)",
                     bundle_uuid(0x71), bundle_uuid(0x70)));
  // The link is now valid in every respect except that its run was admitted by
  // a bundle. The two admission paths are mutually exclusive at the schema, in
  // both directions, so it is still refused — and refused by the bundle fence.
  CHECK(raw_failure(workspace.database_path(),
                    std::format("insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, "
                                "created_at) values ('{}', '{}', '{}', 'workflow_command', 1)",
                                bundle_uuid(0x70), bundle_uuid(0x60), bundle_uuid(0x71))) ==
        "a console run link cannot claim a bundle-admitted run");
  CHECK(raw_failure(workspace.database_path(), "update bundle_run_admissions set principal = 'centurion:host:b'") ==
        "bundle run admissions are immutable");
  CHECK(raw_failure(workspace.database_path(), "delete from bundle_run_admissions") ==
        "bundle run admissions are durable admission evidence and are not deleted");
}

TEST_CASE("populated bundle history survives a migration 0026 roundtrip and blocks a lossy downgrade",
          "[store][bundle][migration][populated][SCN-2665]") {
  bundle_workspace workspace("roundtrip");
  auto             migrations = load_migrations();
  {
    auto connection = open_database(workspace.database_path());
    REQUIRE(migrations.run(connection).has_value());
    centurion::store::bundle_repository bundles(connection);
    REQUIRE(bundles.install(install_request(bundle_uuid(0x80), reindex_identity(), reindex_definition())).has_value());
    // Step past 0027 first, which drops only a trigger and refuses nothing.
    // Prepended rather than renumbered: renumbering would put 0027's clean
    // downgrade under test instead of 0026's refusal.
    auto stepped_past_authorization = migrations.revert(connection);
    REQUIRE(stepped_past_authorization.has_value());
    REQUIRE(stepped_past_authorization->has_value());
    CHECK(**stepped_past_authorization == 27);
    // Downgrading past a recorded bundle would widen who may inspect its runs,
    // so it is refused rather than silently discarded.
    auto refused = migrations.revert(connection);
    REQUIRE_FALSE(refused.has_value());
  }

  bundle_workspace empty("roundtrip-empty");
  auto             connection = open_database(empty.database_path());
  REQUIRE(migrations.run(connection).has_value());
  // A database that never installed a bundle downgrades, reapplies, and keeps
  // every identity it had.
  // Prepended, not renumbered: incrementing the first step would silently shorten
  // this ladder by one while still passing.
  auto reverted_bundle_authorization = migrations.revert(connection);
  INFO((reverted_bundle_authorization.has_value() ? std::string_view{} : reverted_bundle_authorization.error().message()));
  REQUIRE(reverted_bundle_authorization.has_value());
  REQUIRE(reverted_bundle_authorization->has_value());
  CHECK(**reverted_bundle_authorization == 27);
  auto reverted = migrations.revert(connection);
  INFO((reverted.has_value() ? std::string_view{} : reverted.error().message()));
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  CHECK(**reverted == 26);
  auto reapplied = migrations.run(connection);
  INFO((reapplied.has_value() ? std::string_view{} : reapplied.error().message()));
  REQUIRE(reapplied.has_value());
  centurion::store::bundle_repository bundles(connection);
  REQUIRE(bundles.install(install_request(bundle_uuid(0x81), reindex_identity(), reindex_definition())).has_value());
}

namespace {

/** Build a plain (non-bundle) run row, so the fence under test is the only thing that can refuse an admission. */
auto plain_run(std::string id, std::string definition_id, std::string event_id, std::int64_t offset)
    -> centurion::store::new_workflow_run {
  auto correlation = id;
  return centurion::store::new_workflow_run{.id_                    = std::move(id),
                                            .definition_id_         = std::move(definition_id),
                                            .parent_run_id_         = std::nullopt,
                                            .root_run_id_           = std::nullopt,
                                            .continued_from_run_id_ = std::nullopt,
                                            .history_generation_    = 0,
                                            .parent_command_key_    = std::nullopt,
                                            .input_json_            = "{}",
                                            .policy_snapshot_json_  = "{}",
                                            .budget_snapshot_json_  = "{}",
                                            .auto_resume_           = true,
                                            .event_id_              = std::move(event_id),
                                            .correlation_id_        = std::move(correlation),
                                            .started_payload_json_  = "{}",
                                            .created_at_            = bundle_time(offset)};
}

auto ledger_identity(std::string principal, std::string request_id, char digest) -> centurion::store::rpc_request_identity {
  return centurion::store::rpc_request_identity{.principal_      = std::move(principal),
                                                .request_id_     = std::move(request_id),
                                                .api_version_    = "centurion.v1",
                                                .service_        = "centurion.v1.RunService",
                                                .method_         = "StartBundleRun",
                                                .request_sha256_ = std::string(64, digest)};
}

/** The raw admission insert both fence cases attempt, parameterized only by what the case is fencing. */
auto admission_insert(std::string_view run_id, std::string_view bundle_id, std::string_view principal,
                      std::string_view request_id) -> std::string {
  return std::format("insert into bundle_run_admissions (run_id, bundle_id, principal, rpc_request_id, admitted_at) "
                     "values ('{}', '{}', '{}', (select id from rpc_requests where request_id = '{}'), 1)",
                     run_id, bundle_id, principal, request_id);
}

} // namespace

// Task 6470 review FINDING-5. The console/bundle fence is bidirectional in the
// schema, and the *other* direction — a console link refused on a bundle-admitted
// run — is asserted in the admission case above. This is the direction that
// shipped with no test at all, even though ADR-0047, docs/data-model.md and
// migrations/README.md all claim both. An untested half of a claimed-bidirectional
// fence is indistinguishable from a fence that only ever worked one way.
//
// Every other reason this insert could fail is removed first, so the refusal is
// attributable to `bundle_run_admissions_reject_console_linked_runs` and nothing
// else: the ledger row exists and its principal matches (0026's identity fence
// passes), the bundle authorizes that principal (0027's authorization fence
// passes), and the console lineage is genuine — a real open session and a real
// `command_request` entry — so migration 0005's own guard is not what refuses it.
TEST_CASE("a bundle admission is refused on a console-linked run", "[store][bundle][fence][SCN-2664]") {
  bundle_workspace workspace("admission-on-console-linked");
  auto             connection = open_database(workspace.database_path());
  auto             migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  auto installed = bundles.install(install_request(bundle_uuid(0x90), reindex_identity(), reindex_definition()));
  INFO((installed.has_value() ? std::string_view{} : installed.error().message()));
  REQUIRE(installed.has_value());

  // A plain run: no admission, so it is eligible for console lineage.
  auto created = workflows.create_run(plain_run(bundle_uuid(0xa0), installed->bundle_.definition_id_, bundle_uuid(0xa1), 0),
                                      ledger_identity("centurion:host:a", bundle_uuid(0xa2), 'd'), {}, std::nullopt);
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
  REQUIRE(connection.close().has_value());

  // Genuine console lineage, exactly as the sibling direction builds it.
  raw_ok(workspace.database_path(),
         std::format("insert into console_sessions (id, owner_principal, title, status, last_entry_sequence, created_at, "
                     "updated_at) values ('{}', 'centurion:host:a', null, 'open', 0, 1, 1)",
                     bundle_uuid(0xa3)));
  raw_ok(workspace.database_path(),
         std::format("insert into console_entries (id, console_session_id, sequence, kind, rpc_request_id, commit_key, "
                     "content_json, created_at) values ('{}', '{}', 1, 'command_request', null, null, '{{}}', 1)",
                     bundle_uuid(0xa4), bundle_uuid(0xa3)));
  raw_ok(workspace.database_path(),
         std::format("insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at) "
                     "values ('{}', '{}', '{}', 'workflow_command', 1)",
                     bundle_uuid(0xa3), bundle_uuid(0xa0), bundle_uuid(0xa4)));

  // The admission is valid in every respect except that its run already carries a
  // console link, so it is refused — and refused by the bundle fence.
  CHECK(raw_failure(workspace.database_path(),
                    admission_insert(bundle_uuid(0xa0), installed->bundle_.id_, "centurion:host:a", bundle_uuid(0xa2))) ==
        "a bundle-admitted run cannot also be console linked");
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 0);

  // Positive control: the identical insert against a run with no console link is
  // admitted, so the refusal above is the console fence rather than a setup defect
  // that would refuse any admission this case could construct.
  auto                                  reopened = open_database(workspace.database_path());
  centurion::store::workflow_repository unlinked_workflows(reopened);
  REQUIRE(unlinked_workflows
              .create_run(plain_run(bundle_uuid(0xa5), installed->bundle_.definition_id_, bundle_uuid(0xa6), 10),
                          ledger_identity("centurion:host:a", bundle_uuid(0xa7), 'e'), {}, std::nullopt)
              .has_value());
  REQUIRE(reopened.close().has_value());
  raw_ok(workspace.database_path(),
         admission_insert(bundle_uuid(0xa5), installed->bundle_.id_, "centurion:host:a", bundle_uuid(0xa7)));
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 1);
}

// Task 6470 review FINDING-3, migration 0027. Migration 0026 made the admission's
// *identity* structural but left its *authorization* to one call site in
// run_service. The admission row is the read-authorization target for the run, so
// a row recorded for a principal the frozen bundle never authorized would durably
// grant read access to a run that principal could not have started. This asserts
// the fence at the schema, where a second call site cannot route around it.
TEST_CASE("a bundle admission is refused for a principal the bundle does not authorize",
          "[store][bundle][fence][migration][SCN-2664]") {
  bundle_workspace workspace("admission-authorization");
  auto             connection = open_database(workspace.database_path());
  auto             migrations = load_migrations();
  REQUIRE(migrations.run(connection).has_value());
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  // Authorizes host:a only.
  auto installed = bundles.install(install_request(bundle_uuid(0xb0), reindex_identity(), reindex_definition()));
  REQUIRE(installed.has_value());
  // An inert bundle: a valid, empty authorization array, which is not a wildcard.
  auto inert_identity      = reindex_identity({});
  inert_identity.name_     = "acme.inert";
  auto inert_definition    = reindex_definition(bundle_uuid(0xb1));
  inert_definition.name_   = "acme.inert";
  inert_definition.source_ = "return function() return 9 end";
  auto inert               = bundles.install(install_request(bundle_uuid(0xb2), inert_identity, inert_definition));
  REQUIRE(inert.has_value());

  // Two plain runs, each with a genuine ledger row whose principal matches the one
  // the admission will claim — so 0026's identity fence passes and cannot be the
  // reason anything below is refused.
  REQUIRE(workflows
              .create_run(plain_run(bundle_uuid(0xb3), installed->bundle_.definition_id_, bundle_uuid(0xb4), 0),
                          ledger_identity("centurion:host:b", bundle_uuid(0xb5), 'd'), {}, std::nullopt)
              .has_value());
  REQUIRE(workflows
              .create_run(plain_run(bundle_uuid(0xb6), installed->bundle_.definition_id_, bundle_uuid(0xb7), 10),
                          ledger_identity("centurion:host:a", bundle_uuid(0xb8), 'e'), {}, std::nullopt)
              .has_value());
  REQUIRE(workflows
              .create_run(plain_run(bundle_uuid(0xb9), inert->bundle_.definition_id_, bundle_uuid(0xba), 20),
                          ledger_identity("centurion:host:a", bundle_uuid(0xbb), 'f'), {}, std::nullopt)
              .has_value());
  REQUIRE(connection.close().has_value());

  // host:b holds a genuine authenticated request under its own identity, and the
  // bundle simply does not authorize it. The schema refuses the row.
  CHECK(raw_failure(workspace.database_path(),
                    admission_insert(bundle_uuid(0xb3), installed->bundle_.id_, "centurion:host:b", bundle_uuid(0xb5))) ==
        "a bundle run admission must name a principal the bundle authorizes");

  // An empty authorization array is not a wildcard here either: the same principal
  // the other bundle authorizes is still refused by the inert one.
  CHECK(raw_failure(workspace.database_path(),
                    admission_insert(bundle_uuid(0xb9), inert->bundle_.id_, "centurion:host:a", bundle_uuid(0xbb))) ==
        "a bundle run admission must name a principal the bundle authorizes");
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 0);

  // Positive control: an authorized principal is admitted through the identical
  // statement, so the two refusals above are the authorization fence and not a
  // statement this case could never have made succeed.
  raw_ok(workspace.database_path(),
         admission_insert(bundle_uuid(0xb6), installed->bundle_.id_, "centurion:host:a", bundle_uuid(0xb8)));
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 1);
}
