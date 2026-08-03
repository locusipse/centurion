/**
 * @file
 * @brief Verifies database lifecycle, migration, durability, and core store behavior.
 *
 * This suite supplies the store test executable entry point and covers connection options, migration checksums and
 * reversibility, transaction guarantees, error mapping, and foundational repository invariants.
 */
#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

class temporary_directory {
  std::filesystem::path _path;

public:
  explicit temporary_directory(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~temporary_directory() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  temporary_directory(const temporary_directory&)                    = delete;
  auto operator=(const temporary_directory&) -> temporary_directory& = delete;

  [[nodiscard]] auto path() const noexcept -> const std::filesystem::path& {
    return _path;
  }
};

auto copy_fixtures(const std::filesystem::path& destination) -> void {
  std::filesystem::create_directories(destination);
  for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::path(CENTURION_STORE_FIXTURES))) {
    std::filesystem::copy_file(entry.path(), destination / entry.path().filename());
  }
}

auto write_file(const std::filesystem::path& path, std::string_view contents) -> void {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << contents;
}

auto load_migrations(const std::filesystem::path& source) -> centurion::store::migrator {
  auto migrations = centurion::store::migrator::load(source);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  return std::move(*migrations);
}

auto open_database(const std::filesystem::path& path, bool create = true) -> centurion::store::database {
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = path, .create_ = create});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto query_text(const std::filesystem::path& path, std::string_view sql) -> std::string {
  sqlite3* connection = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement = nullptr;
  REQUIRE(sqlite3_prepare_v2(connection, sql.data(), static_cast<int>(sql.size()), &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto* value  = sqlite3_column_text(statement, 0);
  const auto  result = std::string(value == nullptr ? "" : reinterpret_cast<const char*>(value));
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return result;
}

auto verify_sqlx_database(const std::filesystem::path& database_path, const std::filesystem::path& migrations_path) -> int {
  auto migrations = centurion::store::migrator::load(migrations_path);
  if (!migrations) {
    std::cerr << migrations.error().message() << '\n';
    return 1;
  }
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = database_path, .create_ = false});
  if (!connection) {
    std::cerr << connection.error().message() << '\n';
    return 1;
  }
  auto applied = migrations->run(*connection);
  if (!applied) {
    std::cerr << applied.error().message() << '\n';
    return 1;
  }
  return *applied == 0U ? 0 : 1;
}

auto apply_for_sqlx(const std::filesystem::path& database_path, const std::filesystem::path& migrations_path) -> int {
  auto migrations = centurion::store::migrator::load(migrations_path);
  if (!migrations) {
    std::cerr << migrations.error().message() << '\n';
    return 1;
  }
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = database_path});
  if (!connection) {
    std::cerr << connection.error().message() << '\n';
    return 1;
  }
  auto applied = migrations->run(*connection);
  if (!applied) {
    std::cerr << applied.error().message() << '\n';
    return 1;
  }
  return 0;
}

} // namespace

TEST_CASE("migrations apply, revert, and survive reopen", "[store][migration]") {
  using centurion::store::migration_status;

  temporary_directory workspace("migration-lifecycle");
  const auto          migrations_path = workspace.path() / "migrations";
  const auto          database_path   = workspace.path() / "centurion.db";
  copy_fixtures(migrations_path);

  auto migrations = load_migrations(migrations_path);
  auto connection = open_database(database_path);
  REQUIRE(connection.is_open());

  auto initial_status = migrations.status(connection);
  INFO((initial_status.has_value() ? std::string_view{} : initial_status.error().message()));
  REQUIRE(initial_status.has_value());
  REQUIRE(initial_status->size() == 2U);
  CHECK(std::ranges::none_of(*initial_status, &migration_status::applied_));

  auto applied = migrations.run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  CHECK(*applied == 2U);

  auto repeated = migrations.run(connection);
  INFO((repeated.has_value() ? std::string_view{} : repeated.error().message()));
  REQUIRE(repeated.has_value());
  CHECK(*repeated == 0U);

  auto applied_status = migrations.status(connection);
  INFO((applied_status.has_value() ? std::string_view{} : applied_status.error().message()));
  REQUIRE(applied_status.has_value());
  CHECK(std::ranges::all_of(*applied_status, &migration_status::applied_));

  auto reverted_two = migrations.revert(connection);
  INFO((reverted_two.has_value() ? std::string_view{} : reverted_two.error().message()));
  REQUIRE(reverted_two.has_value());
  REQUIRE(reverted_two->has_value());
  CHECK(**reverted_two == 2);

  auto reverted_one = migrations.revert(connection);
  INFO((reverted_one.has_value() ? std::string_view{} : reverted_one.error().message()));
  REQUIRE(reverted_one.has_value());
  REQUIRE(reverted_one->has_value());
  CHECK(**reverted_one == 1);

  auto reverted_none = migrations.revert(connection);
  INFO((reverted_none.has_value() ? std::string_view{} : reverted_none.error().message()));
  REQUIRE(reverted_none.has_value());
  CHECK_FALSE(reverted_none->has_value());

  auto reapplied = migrations.run(connection);
  INFO((reapplied.has_value() ? std::string_view{} : reapplied.error().message()));
  REQUIRE(reapplied.has_value());
  CHECK(*reapplied == 2U);

  REQUIRE(connection.close().has_value());
  CHECK_FALSE(connection.is_open());

  auto reopened     = open_database(database_path, false);
  auto after_reopen = migrations.run(reopened);
  INFO((after_reopen.has_value() ? std::string_view{} : after_reopen.error().message()));
  REQUIRE(after_reopen.has_value());
  CHECK(*after_reopen == 0U);
}

TEST_CASE("an applied migration is immutable", "[store][migration]") {
  using centurion::store::error_code;

  temporary_directory workspace("migration-checksum");
  const auto          migrations_path = workspace.path() / "migrations";
  copy_fixtures(migrations_path);

  auto migrations = load_migrations(migrations_path);
  auto connection = open_database(workspace.path() / "centurion.db");
  auto applied    = migrations.run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());

  {
    std::ofstream changed(migrations_path / "0001_create_alpha.up.sql", std::ios::app);
    changed << "\n-- immutable migration changed\n";
  }

  auto changed_migrations = load_migrations(migrations_path);
  auto mismatch           = changed_migrations.run(connection);
  REQUIRE_FALSE(mismatch.has_value());
  CHECK(mismatch.error().code() == error_code::checksum_mismatch);
}

TEST_CASE("migration sources require pairs and sequential versions", "[store][migration]") {
  using centurion::store::error_code;

  temporary_directory workspace("migration-source-validation");

  SECTION("a missing down file is rejected") {
    const auto source = workspace.path() / "missing-pair";
    copy_fixtures(source);
    std::filesystem::remove(source / "0002_create_beta.down.sql");

    auto migrations = centurion::store::migrator::load(source);
    REQUIRE_FALSE(migrations.has_value());
    CHECK(migrations.error().code() == error_code::invalid_migration);
  }

  SECTION("a sequence gap is rejected") {
    const auto source = workspace.path() / "sequence-gap";
    copy_fixtures(source);
    std::filesystem::remove(source / "0001_create_alpha.up.sql");
    std::filesystem::remove(source / "0001_create_alpha.down.sql");

    auto migrations = centurion::store::migrator::load(source);
    REQUIRE_FALSE(migrations.has_value());
    CHECK(migrations.error().code() == error_code::sequence_gap);
  }
}

TEST_CASE("an applied migration cannot disappear from the source", "[store][migration]") {
  using centurion::store::error_code;

  temporary_directory workspace("missing-applied-migration");
  const auto          full_source = workspace.path() / "full";
  copy_fixtures(full_source);

  auto full_migrations = load_migrations(full_source);
  auto connection      = open_database(workspace.path() / "centurion.db");
  auto applied         = full_migrations.run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());

  const auto reduced_source = workspace.path() / "reduced";
  copy_fixtures(reduced_source);
  std::filesystem::remove(reduced_source / "0002_create_beta.up.sql");
  std::filesystem::remove(reduced_source / "0002_create_beta.down.sql");

  auto reduced_migrations = load_migrations(reduced_source);
  auto result             = reduced_migrations.run(connection);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == error_code::missing_migration);
}

TEST_CASE("a failed migration rolls back schema and metadata atomically", "[store][migration]") {
  temporary_directory workspace("migration-rollback");
  const auto          source = workspace.path() / "migrations";
  std::filesystem::create_directories(source);

  write_file(source / "0001_rollback_probe.up.sql", "create table rollback_probe (id integer primary key);\n"
                                                    "insert into table_that_does_not_exist values (1);\n");
  write_file(source / "0001_rollback_probe.down.sql", "drop table rollback_probe;\n");

  auto migrations = load_migrations(source);
  auto connection = open_database(workspace.path() / "centurion.db");
  auto failed     = migrations.run(connection);
  REQUIRE_FALSE(failed.has_value());

  write_file(source / "0001_rollback_probe.up.sql", "create table rollback_probe (id integer primary key);\n");
  auto corrected = load_migrations(source);
  auto applied   = corrected.run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  CHECK(*applied == 1U);
}

TEST_CASE("migration finalization rejects a real deferred foreign-key violation", "[store][migration][foreign-key]") {
  using centurion::store::error_code;

  temporary_directory workspace("migration-foreign-key-guard");
  const auto          source        = workspace.path() / "migrations";
  const auto          database_path = workspace.path() / "centurion.db";
  std::filesystem::create_directories(source);
  write_file(source / "0001_parent_child.up.sql", "create table parents (id integer primary key);\n"
                                                  "create table children (id integer primary key, parent_id integer not null "
                                                  "references parents (id));\n"
                                                  "insert into parents values (1);\n"
                                                  "insert into children values (1, 1);\n");
  write_file(source / "0001_parent_child.down.sql", "drop table children;\ndrop table parents;\n");
  write_file(source / "0002_invalid_parent_rebuild.up.sql", "pragma defer_foreign_keys = on;\n"
                                                            "drop table parents;\n"
                                                            "create table parents (id integer primary key);\n");
  write_file(source / "0002_invalid_parent_rebuild.down.sql", "select 1;\n");

  auto migrations = load_migrations(source);
  auto connection = open_database(database_path);
  auto failed     = migrations.run(connection);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == error_code::invalid_migration);
  auto status = migrations.status(connection);
  REQUIRE(status.has_value());
  REQUIRE(status->size() == 2U);
  CHECK((*status)[0].applied_);
  CHECK_FALSE((*status)[1].applied_);
  CHECK(query_text(database_path, "select count(*) from parents where id = 1") == "1");
  CHECK(query_text(database_path, "select count(*) from children where id = 1 and parent_id = 1") == "1");
  CHECK(query_text(database_path, "select count(*) from pragma_foreign_key_check") == "0");
  CHECK(query_text(database_path, "select group_concat(version, ',') from _sqlx_migrations order by version") == "1");
  CHECK(query_text(database_path, "select count(*) from _sqlx_migrations where version = 2") == "0");
}

auto main(int argc, char** argv) -> int {
  if (argc == 4 && std::string_view(argv[1]) == "--verify-sqlx") {
    return verify_sqlx_database(argv[2], argv[3]);
  }
  if (argc == 4 && std::string_view(argv[1]) == "--apply-for-sqlx") {
    return apply_for_sqlx(argv[2], argv[3]);
  }
  return Catch::Session().run(argc, argv);
}
