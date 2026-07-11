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

auto require(bool condition, std::string_view message) -> bool {
  if (!condition) {
    std::cerr << "store test failed: " << message << '\n';
  }
  return condition;
}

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

} // namespace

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

auto main(int argc, char** argv) -> int {
  if (argc == 4 && std::string_view(argv[1]) == "--verify-sqlx") {
    return verify_sqlx_database(argv[2], argv[3]);
  }
  if (argc == 4 && std::string_view(argv[1]) == "--apply-for-sqlx") {
    return apply_for_sqlx(argv[2], argv[3]);
  }

  using centurion::store::database;
  using centurion::store::error_code;
  using centurion::store::migrator;
  using centurion::store::options;

  temporary_directory workspace("store-tests");
  const auto          migrations_path = workspace.path() / "migrations";
  const auto          database_path   = workspace.path() / "centurion.db";
  copy_fixtures(migrations_path);

  auto migrations = migrator::load(migrations_path);
  if (!require(migrations.has_value(), migrations ? "" : migrations.error().message())) {
    return 1;
  }

  auto connection = database::open(options{.path_ = database_path});
  if (!require(connection.has_value(), connection ? "" : connection.error().message())) {
    return 1;
  }
  if (!require(connection->is_open(), "new database must be open")) {
    return 1;
  }

  auto initial_status = migrations->status(*connection);
  if (!require(initial_status.has_value(), initial_status ? "" : initial_status.error().message()) ||
      !require(initial_status->size() == 2U, "two fixture migrations must load") ||
      !require(std::ranges::none_of(*initial_status, &centurion::store::migration_status::applied_),
               "fixture migrations must begin pending")) {
    return 1;
  }

  auto applied = migrations->run(*connection);
  if (!require(applied.has_value(), applied ? "" : applied.error().message()) ||
      !require(*applied == 2U, "first run must apply both migrations")) {
    return 1;
  }
  auto repeated = migrations->run(*connection);
  if (!require(repeated.has_value(), repeated ? "" : repeated.error().message()) ||
      !require(*repeated == 0U, "second run must be idempotent")) {
    return 1;
  }

  auto applied_status = migrations->status(*connection);
  if (!require(applied_status.has_value(), applied_status ? "" : applied_status.error().message()) ||
      !require(std::ranges::all_of(*applied_status, &centurion::store::migration_status::applied_),
               "both migrations must report applied")) {
    return 1;
  }

  {
    std::ofstream changed(migrations_path / "0001_create_alpha.up.sql", std::ios::app);
    changed << "\n-- immutable migration changed\n";
  }
  auto changed_migrations = migrator::load(migrations_path);
  if (!require(changed_migrations.has_value(), changed_migrations ? "" : changed_migrations.error().message())) {
    return 1;
  }
  auto mismatch = changed_migrations->run(*connection);
  if (!require(!mismatch.has_value(), "changed applied migration must be rejected") ||
      !require(mismatch.error().code() == error_code::checksum_mismatch, "changed migration must return checksum_mismatch")) {
    return 1;
  }

  auto reverted_two  = migrations->revert(*connection);
  auto reverted_one  = migrations->revert(*connection);
  auto reverted_none = migrations->revert(*connection);
  if (!require(reverted_two.has_value() && *reverted_two == 2, "first revert must remove version 2") ||
      !require(reverted_one.has_value() && *reverted_one == 1, "second revert must remove version 1") ||
      !require(reverted_none.has_value() && !reverted_none->has_value(), "revert on an empty database must be a no-op")) {
    return 1;
  }

  auto reapplied = migrations->run(*connection);
  if (!require(reapplied.has_value() && *reapplied == 2U, "up migrations must reapply after a full revert")) {
    return 1;
  }
  if (!require(connection->close().has_value(), "explicit close must succeed") ||
      !require(!connection->is_open(), "closed database must report closed")) {
    return 1;
  }

  auto reopened = database::open(options{.path_ = database_path, .create_ = false});
  if (!require(reopened.has_value(), reopened ? "" : reopened.error().message())) {
    return 1;
  }
  auto after_reopen = migrations->run(*reopened);
  if (!require(after_reopen.has_value() && *after_reopen == 0U, "reopened database must retain migration history")) {
    return 1;
  }

  const auto missing_pair_path = workspace.path() / "missing-pair";
  copy_fixtures(missing_pair_path);
  std::filesystem::remove(missing_pair_path / "0002_create_beta.down.sql");
  auto missing_pair = migrator::load(missing_pair_path);
  if (!require(!missing_pair.has_value(), "missing down migration must be rejected") ||
      !require(missing_pair.error().code() == error_code::invalid_migration, "missing pair must return invalid_migration")) {
    return 1;
  }

  const auto gap_path = workspace.path() / "sequence-gap";
  copy_fixtures(gap_path);
  std::filesystem::remove(gap_path / "0001_create_alpha.up.sql");
  std::filesystem::remove(gap_path / "0001_create_alpha.down.sql");
  auto sequence_gap = migrator::load(gap_path);
  if (!require(!sequence_gap.has_value(), "migration sequence gap must be rejected") ||
      !require(sequence_gap.error().code() == error_code::sequence_gap, "gap must return sequence_gap")) {
    return 1;
  }

  const auto missing_applied_path = workspace.path() / "missing-applied";
  copy_fixtures(missing_applied_path);
  std::filesystem::remove(missing_applied_path / "0002_create_beta.up.sql");
  std::filesystem::remove(missing_applied_path / "0002_create_beta.down.sql");
  auto missing_applied = migrator::load(missing_applied_path);
  if (!require(missing_applied.has_value(), missing_applied ? "" : missing_applied.error().message())) {
    return 1;
  }
  auto missing_applied_result = missing_applied->run(*reopened);
  if (!require(!missing_applied_result.has_value(), "missing applied migration must be rejected") ||
      !require(missing_applied_result.error().code() == error_code::missing_migration,
               "missing applied file must return missing_migration")) {
    return 1;
  }

  const auto rollback_path = workspace.path() / "rollback";
  std::filesystem::create_directories(rollback_path);
  write_file(rollback_path / "0001_rollback_probe.up.sql", "create table rollback_probe (id integer primary key);\n"
                                                           "insert into table_that_does_not_exist values (1);\n");
  write_file(rollback_path / "0001_rollback_probe.down.sql", "drop table rollback_probe;\n");
  auto rollback_migrations = migrator::load(rollback_path);
  auto rollback_database   = database::open(options{.path_ = workspace.path() / "rollback.db"});
  if (!require(rollback_migrations.has_value(), rollback_migrations ? "" : rollback_migrations.error().message()) ||
      !require(rollback_database.has_value(), rollback_database ? "" : rollback_database.error().message())) {
    return 1;
  }
  auto failed_migration = rollback_migrations->run(*rollback_database);
  if (!require(!failed_migration.has_value(), "invalid SQL must fail its migration")) {
    return 1;
  }

  write_file(rollback_path / "0001_rollback_probe.up.sql", "create table rollback_probe (id integer primary key);\n");
  auto corrected_migration = migrator::load(rollback_path);
  if (!require(corrected_migration.has_value(), corrected_migration ? "" : corrected_migration.error().message())) {
    return 1;
  }
  auto corrected_run = corrected_migration->run(*rollback_database);
  if (!require(corrected_run.has_value() && *corrected_run == 1U,
               "failed migration must roll back schema and metadata atomically")) {
    return 1;
  }

  return 0;
}
