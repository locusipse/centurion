// How a command opens Centurion's store for writing (ADR-0094 section 0): it migrates only when no daemon serves the
// database, requires a current store under a daemon, never writes an action beside a daemon (ADR-0102 section 6), and
// refuses a store that belongs to another engine database.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.commands;
import centurion.engine.store.sqlite;
import centurion.engine.transport;
import centurion.host;
import centurion.host.store_capability;
import centurion.store;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace sqlite = centurion::engine::store::sqlite;
namespace store  = centurion::store;

/// Sets or clears an environment variable for one test and restores what was there.
class environment {
  std::string                _name;
  std::optional<std::string> _previous;

public:
  environment(std::string name, std::optional<std::string> value) : _name(std::move(name)) {
    if (auto const* current = std::getenv(_name.c_str())) {
      _previous = current;
    }
    if (value) {
      ::setenv(_name.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
  environment(environment const&)                    = delete;
  auto operator=(environment const&) -> environment& = delete;
  ~environment() {
    if (_previous) {
      ::setenv(_name.c_str(), _previous->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
};

/// A directory with an engine database path in it; the database itself is never created.
class space {
  fs::path    _root;
  environment _no_store{"CENTURION_STORE", std::nullopt};

public:
  space() {
    auto pattern = (fs::temp_directory_path() / "cd-store-access-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
  }
  space(space const&)                    = delete;
  auto operator=(space const&) -> space& = delete;
  ~space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto database() const -> fs::path {
    return _root / "centurion.db";
  }
  [[nodiscard]] auto store_file() const -> fs::path {
    return _root / "centurion-store.db";
  }
};

auto versions_applied(fs::path const& file) -> std::int64_t {
  auto opened = store::database::open(sqlite::options{.path_ = file});
  REQUIRE(opened.has_value());
  auto query = sqlite::statement{};
  REQUIRE(query.prepare(opened->native_handle(), "select count(*) from _centurion_migrations").has_value());
  REQUIRE(sqlite3_step(query.get()) == SQLITE_ROW);
  return sqlite3_column_int64(query.get(), 0);
}

/// Applies only the first @p count migrations, as an older Centurion left the store.
void apply_first(fs::path const& file, std::size_t count) {
  std::vector<sqlite::migration_file> files;
  for (auto const& entry : store::migration_files()) {
    if (std::stoul(std::string{entry.name_.substr(0, 4)}) <= count) {
      files.push_back(entry);
    }
  }
  auto set = sqlite::migrator::from_files(files, "test", std::string{store::migrations_table});
  REQUIRE(set.has_value());
  auto opened = store::database::open(sqlite::options{.path_ = file});
  REQUIRE(opened.has_value());
  REQUIRE(set->run(*opened).has_value());
}

} // namespace

TEST_CASE("a command migrates the store when no daemon serves the database", "[store][cli]") {
  space const here;
  REQUIRE_FALSE(engine::transport::served_by(here.database()).has_value());
  apply_first(here.store_file(), 2);
  REQUIRE(versions_applied(here.store_file()) == 2);

  auto opened = app::open_store_writer(here.database());
  REQUIRE(opened.has_value());
  CHECK(versions_applied(here.store_file()) == 10);
}

TEST_CASE("a command refuses to migrate the store while a daemon serves the database", "[store][cli]") {
  space const here;
  auto        lock = engine::transport::daemon_lock::acquire(here.database());
  REQUIRE(lock.has_value());
  REQUIRE(engine::transport::served_by(here.database()).has_value());

  SECTION("an older store is left as it is, with an error that says what to do") {
    apply_first(here.store_file(), 2);
    auto opened = app::open_store_writer(here.database());
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error().code() == store::error_code::migration_required);
    CHECK(opened.error().message().contains("restart centurion serve"));
    CHECK(app::store_exit_code(opened.error()) == engine::commands::exit_code::usage);
    CHECK(versions_applied(here.store_file()) == 2);
  }
  SECTION("an absent store is not created") {
    auto opened = app::open_store_writer(here.database());
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error().code() == store::error_code::migration_required);
    CHECK_FALSE(fs::exists(here.store_file()));
  }
  SECTION("a store the host brought to this version opens") {
    REQUIRE(centurion::host::migrate_store(here.database()).has_value());
    auto opened = app::open_store_writer(here.database());
    REQUIRE(opened.has_value());
    CHECK(versions_applied(here.store_file()) == 10);
  }
}

TEST_CASE("a command never writes an action to the store while a daemon serves the database", "[store][cli]") {
  space const here;
  REQUIRE(centurion::host::migrate_store(here.database()).has_value());
  SECTION("with no daemon, an action opens the store as any write does") {
    auto opened = app::open_store_writer(here.database(), app::store_write::action);
    REQUIRE(opened.has_value());
  }
  SECTION("under a daemon, an action is refused even on a current store, and a record still opens") {
    auto lock = engine::transport::daemon_lock::acquire(here.database());
    REQUIRE(lock.has_value());
    auto refused = app::open_store_writer(here.database(), app::store_write::action);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == store::error_code::daemon_serves);
    CHECK(refused.error().message().contains("centurion.* operation"));
    CHECK(app::store_exit_code(refused.error()) == engine::commands::exit_code::failure);
    CHECK(app::open_store_writer(here.database(), app::store_write::record).has_value());
  }
}

TEST_CASE("a command refuses a store that belongs to another engine database", "[store][cli]") {
  space const here;
  {
    auto other = store::open_writer(here.store_file(), "/somewhere/else/centurion.db");
    REQUIRE(other.has_value());
  }
  auto opened = app::open_store_writer(here.database());
  REQUIRE_FALSE(opened.has_value());
  CHECK(opened.error().code() == store::error_code::store_mismatch);
  CHECK(app::store_exit_code(opened.error()) == engine::commands::exit_code::usage);
}

TEST_CASE("a command opens no store when the database is in memory and none is configured", "[store][cli]") {
  space const here;
  auto        opened = app::open_store_writer(":memory:");
  REQUIRE_FALSE(opened.has_value());
  CHECK(opened.error().code() == store::error_code::store_unavailable);
  CHECK(app::store_exit_code(opened.error()) == engine::commands::exit_code::failure);
}

TEST_CASE("the host brings the store to its version and records the engine database", "[store][host]") {
  space const here;
  REQUIRE(centurion::host::migrate_store(here.database()).has_value());
  CHECK(versions_applied(here.store_file()) == 10);
  // Again, and for another engine database: the store belongs to the first.
  REQUIRE(centurion::host::migrate_store(here.database()).has_value());
  auto other = centurion::host::migrate_store(
      here.database().parent_path() / "other.db",
      centurion::host::store_capability::options{.file_ = here.store_file(), .identity_ = {}, .probe_ = nullptr});
  REQUIRE_FALSE(other.has_value());
  CHECK(other.error().contains("belongs to the engine database"));
  // No store, no work.
  CHECK(centurion::host::migrate_store(":memory:").has_value());
}
