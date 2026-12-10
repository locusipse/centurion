// Centurion's store: its location, its migration series under `_centurion_migrations`, its identity, the plan record
// (ADR-0093) and the gate and steering records (ADR-0094).
// Every case works in a temporary directory; none touches an engine database.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

import std;
import centurion.engine.store.sqlite;
import centurion.store;

namespace {

namespace fs     = std::filesystem;
namespace sqlite = centurion::engine::store::sqlite;
namespace store  = centurion::store;

/// The engine database the test stores belong to, as `store::identity_of` would name it.
constexpr auto identity = std::string_view{"/engine/centurion.db"};
/// How many migrations the store has (0001_plan to 0007_delivery_requests).
constexpr auto migration_count = 7;

/// A directory that exists for one test.
class directory {
  fs::path _root;

public:
  directory() {
    auto pattern = (fs::temp_directory_path() / "centurion-store-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
  }
  directory(directory const&)                    = delete;
  auto operator=(directory const&) -> directory& = delete;
  ~directory() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto path(std::string_view name = "centurion-store.db") const -> fs::path {
    return _root / name;
  }
};

/// The first integer a query returns.
auto scalar(store::database& db, std::string_view sql) -> std::int64_t {
  sqlite::statement statement;
  REQUIRE(statement.prepare(db.native_handle(), sql).has_value());
  REQUIRE(sqlite3_step(statement.get()) == SQLITE_ROW);
  return sqlite3_column_int64(statement.get(), 0);
}

/// Runs statements that return nothing.
void run(store::database& db, std::string_view sql) {
  REQUIRE(sqlite::execute_sql(db.native_handle(), sql, "test").has_value());
}

auto sample_plan() -> store::plan {
  return store::plan{.summary_ = "Add the feature in two steps.",
                     .steps_   = {
                         store::plan_step{.id_             = "first",
                                          .title_          = "Write the failing test",
                                          .commit_message_ = "test: the feature",
                                          .paths_          = {"src/a.cpp", "src/a.t.cpp"},
                                          .checks_         = {store::plan_check{.name_ = "unit", .argv_ = {"make", "test"}}},
                                          .instructions_   = "Add a test.\nIt must fail."},
                         store::plan_step{.id_             = "second",
                                          .title_          = "Make it pass",
                                          .commit_message_ = "feat: the feature",
                                          .paths_          = {},
                                          .checks_         = {},
                                          .instructions_   = "Implement it."},
                     }};
}

/// The embedded scripts as owned text, so a test can change or extend them.
auto owned_scripts() -> std::vector<std::pair<std::string, std::string>> {
  std::vector<std::pair<std::string, std::string>> scripts;
  for (auto const& file : store::migration_files()) {
    scripts.emplace_back(std::string{file.name_}, std::string{file.sql_});
  }
  return scripts;
}

auto migrator_for(std::vector<std::pair<std::string, std::string>> const& scripts) -> sqlite::migrator {
  std::vector<sqlite::migration_file> files;
  for (auto const& [name, sql] : scripts) {
    files.push_back({.name_ = name, .sql_ = sql});
  }
  auto set = sqlite::migrator::from_files(files, "test", std::string{store::migrations_table});
  REQUIRE(set.has_value());
  return std::move(*set);
}

auto raw_open(fs::path const& path) -> store::database {
  auto opened = store::database::open(sqlite::options{.path_ = path});
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

auto mode_of(fs::path const& path) -> unsigned {
  struct ::stat info{};
  REQUIRE(::stat(path.c_str(), &info) == 0);
  return static_cast<unsigned>(info.st_mode & 0777);
}

} // namespace

TEST_CASE("the store's location follows CENTURION_STORE, then the engine's file", "[store][location]") {
  auto const here = fs::current_path();
  SECTION("it sits beside the engine's file, named from its stem") {
    CHECK(store::location("/var/lib/centurion/centurion.db", "") == fs::path{"/var/lib/centurion/centurion-store.db"});
    CHECK(store::location("/data/run/other.sqlite", "") == fs::path{"/data/run/other-store.db"});
    CHECK(store::location("/data/noext", "") == fs::path{"/data/noext-store.db"});
  }
  SECTION("a relative engine path gives an absolute store path") {
    CHECK(store::location("centurion.db", "") == here / "centurion-store.db");
    CHECK(store::location("sub/../x/engine.db", "") == here / "x" / "engine-store.db");
  }
  SECTION("CENTURION_STORE wins, and is made absolute") {
    CHECK(store::location("/var/lib/centurion/centurion.db", "/srv/own.db") == fs::path{"/srv/own.db"});
    CHECK(store::location(":memory:", "/srv/own.db") == fs::path{"/srv/own.db"});
    CHECK(store::location("/var/lib/centurion/centurion.db", "own.db") == here / "own.db");
  }
  SECTION("an in-memory engine database with no CENTURION_STORE has no store") {
    CHECK_FALSE(store::location(":memory:", "").has_value());
    CHECK_FALSE(store::location("file::memory:?cache=shared", "").has_value());
    CHECK_FALSE(store::location("", "").has_value());
  }
}

TEST_CASE("a fresh store is migrated under its own version table", "[store][migrate]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('plans', 'plan_steps')") == 2);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('gates', 'gate_answers', 'gate_settlements')") == 3);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('steering_notes', 'store_identity')") == 2);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name = 'workspace_snapshots'") == 1);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('pull_requests', 'reviews', 'review_findings', "
                    "'decisions')") == 4);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name = 'delivery_requests'") == 1);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name like '%engine%' or name like '_sqlx%'") == 0);
  CHECK(scalar(*db, "select count(*) from pragma_database_list") == 1);
  CHECK(scalar(*db, "pragma foreign_keys") == 1);
  CHECK(scalar(*db, "pragma busy_timeout") == 5000);
}

TEST_CASE("migrating twice changes nothing", "[store][migrate]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::migrate(*db).has_value());
  REQUIRE(store::migrate(*db).has_value());
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count);
  auto again = store::open_writer(dir.path(), identity);
  REQUIRE(again.has_value());
  CHECK(scalar(*again, "select count(*) from _centurion_migrations") == migration_count);
}

TEST_CASE("openers racing on a fresh file all succeed and leave one version row", "[store][migrate][race]") {
  for (auto round = 0; round < 12; ++round) {
    directory const dir;
    constexpr auto  openers = 6;
    std::latch      start{openers};
    std::atomic_int failures{0};
    {
      std::vector<std::jthread> threads;
      for (auto index = 0; index < openers; ++index) {
        threads.emplace_back([&, index] {
          start.arrive_and_wait();
          // Writers migrate; a reader of a file that exists but is not yet migrated races them and changes nothing.
          auto opened = index % 2 == 0 ? store::open_writer(dir.path(), identity).transform([](auto&&) { return true; })
                                       : store::open_reader(dir.path(), identity).transform([](auto&&) { return true; });
          if (!opened) {
            failures.fetch_add(1);
          }
        });
      }
    }
    CHECK(failures.load() == 0);
    auto db = store::open_writer(dir.path(), identity);
    REQUIRE(db.has_value());
    CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count);
    CHECK(scalar(*db, "select count(*) from plans") == 0);
  }
}

namespace {

/// Makes a migrator lose the race at every migration: when the migrating connection begins a transaction, another
/// connection applies the next migration first, so the script it is about to run finds its tables already made.
struct lost_races {
  fs::path                                         path_;
  std::vector<std::pair<std::string, std::string>> scripts_;
  int                                              applied_ = 0;
  int                                              failed_  = 0;

  void other_wins() {
    // The scripts come as pairs (up, down) in version order; the other connection applies one more pair each time.
    auto const wanted = static_cast<std::size_t>(applied_ + 1) * 2;
    if (wanted > scripts_.size()) {
      return;
    }
    auto const prefix = std::vector<std::pair<std::string, std::string>>(scripts_.begin(),
                                                                         scripts_.begin() + static_cast<std::ptrdiff_t>(wanted));
    auto       other  = raw_open(path_);
    if (migrator_for(prefix).run(other).has_value()) {
      ++applied_;
    } else {
      ++failed_;
    }
  }
};

int lose_at_begin(void* user, int action, char const* first, char const*, char const*, char const*) {
  if (action == SQLITE_TRANSACTION && first != nullptr && std::string_view{first} == "BEGIN") {
    static_cast<lost_races*>(user)->other_wins();
  }
  return SQLITE_OK;
}

} // namespace

TEST_CASE("a migrator that loses the race at every migration still finishes", "[store][migrate][race]") {
  directory const dir;
  auto            races = lost_races{.path_ = dir.path(), .scripts_ = owned_scripts()};
  std::ranges::sort(races.scripts_);
  REQUIRE(races.scripts_.size() == migration_count * 2);
  auto db = raw_open(dir.path());
  REQUIRE(sqlite3_set_authorizer(db.native_handle(), lose_at_begin, &races) == SQLITE_OK);
  auto migrated = store::migrate(db);
  sqlite3_set_authorizer(db.native_handle(), nullptr, nullptr);
  INFO(std::string{migrated.has_value() ? std::string_view{} : std::string_view{migrated.error().message()}});
  CHECK(migrated.has_value());
  CHECK(races.failed_ == 0);
  CHECK(races.applied_ == migration_count);
  CHECK(scalar(db, "select count(*) from _centurion_migrations") == migration_count);
}

TEST_CASE("a migration that fails for a reason that is not a race fails at once", "[store][migrate][race]") {
  directory const dir;
  auto            db = raw_open(dir.path());
  // A connection that may not write fails every migration the same way, whatever the other openers do.
  run(db, "pragma query_only = 1");
  auto const began    = std::chrono::steady_clock::now();
  auto       migrated = store::migrate(db);
  auto const took     = std::chrono::steady_clock::now() - began;
  REQUIRE_FALSE(migrated.has_value());
  CHECK(migrated.error().code() == store::error_code::migration_failed);
  // No attempt applied a version and the error is neither busy nor locked: retrying cannot help, so it does not wait.
  CHECK(took < std::chrono::seconds{5});
}

TEST_CASE("reverting every migration and applying them again restores the tables", "[store][migrate]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const scripts = owned_scripts();
  auto const set     = migrator_for(scripts);

  for (auto version = migration_count; version >= 1; --version) {
    auto reverted = set.revert(*db);
    REQUIRE(reverted.has_value());
    CHECK(reverted->value_or(0) == version);
  }
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('plans', 'plan_steps', 'gates', 'gate_answers')") == 0);
  CHECK(scalar(*db,
               "select count(*) from sqlite_master where name in ('gate_settlements', 'steering_notes', 'store_identity', "
               "'workspace_snapshots', 'pull_requests', 'reviews', 'review_findings', 'decisions', 'delivery_requests')") == 0);
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == 0);

  REQUIRE(store::migrate(*db).has_value());
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('plans', 'plan_steps')") == 2);
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == migration_count);
  REQUIRE(store::put_plan(*db, "run", "run", 1, sample_plan()).has_value());
}

TEST_CASE("a store whose applied migration changed is refused as written by a newer centurion", "[store][migrate]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    for (auto& [name, sql] : scripts) {
      if (name.ends_with(".up.sql")) {
        sql += "\n-- edited after it was applied\n";
      }
    }
    auto db = raw_open(dir.path());
    REQUIRE(migrator_for(scripts).run(db).has_value());
  }
  SECTION("a writer refuses it") {
    auto db = store::open_writer(dir.path(), identity);
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::version_skew);
    CHECK(db.error().message().contains("newer centurion"));
  }
  SECTION("a reader refuses it") {
    auto db = store::open_reader(dir.path(), identity);
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::version_skew);
  }
}

TEST_CASE("a store with a version this binary does not know is refused and left as it is", "[store][migrate]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    scripts.emplace_back("0008_later.up.sql", "create table later (a integer);");
    scripts.emplace_back("0008_later.down.sql", "drop table later;");
    auto db = raw_open(dir.path());
    REQUIRE(migrator_for(scripts).run(db).has_value());
  }
  auto opened = store::open_writer(dir.path(), identity);
  REQUIRE_FALSE(opened.has_value());
  CHECK(opened.error().code() == store::error_code::version_skew);

  auto db = raw_open(dir.path());
  CHECK(scalar(db, "select count(*) from _centurion_migrations") == migration_count + 1);
  CHECK(scalar(db, "select count(*) from sqlite_master where name = 'later'") == 1);
}

TEST_CASE("a plan revision is recorded and read back", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const plan = sample_plan();

  auto put = store::put_plan(*db, "root-run", "writer-run", 1, plan);
  REQUIRE(put.has_value());
  CHECK(put->created_);
  CHECK(put->sha256_ == store::digest(plan));
  CHECK(put->sha256_.size() == 64);

  auto read = store::get_plan(*db, "root-run", 1);
  REQUIRE(read.has_value());
  REQUIRE(read->has_value());
  auto const& stored = **read;
  CHECK(stored.run_id_ == "root-run");
  CHECK(stored.revision_ == 1);
  CHECK(stored.writer_run_id_ == "writer-run");
  CHECK(stored.sha256_ == put->sha256_);
  CHECK(stored.recorded_at_ms_ > 0);
  CHECK(stored.content_.summary_ == plan.summary_);
  REQUIRE(stored.content_.steps_.size() == 2);
  CHECK(stored.content_.steps_[0].id_ == "first");
  CHECK(stored.content_.steps_[0].instructions_ == "Add a test.\nIt must fail.");
  CHECK(stored.content_.steps_[0].paths_ == std::vector<std::string>{"src/a.cpp", "src/a.t.cpp"});
  REQUIRE(stored.content_.steps_[0].checks_.size() == 1);
  CHECK(stored.content_.steps_[0].checks_[0].name_ == "unit");
  CHECK(stored.content_.steps_[0].checks_[0].argv_ == std::vector<std::string>{"make", "test"});
  CHECK(stored.content_.steps_[1].id_ == "second");
  CHECK(stored.content_.steps_[1].paths_.empty());
  CHECK(stored.content_.steps_[1].checks_.empty());
  CHECK(store::digest(stored.content_) == stored.sha256_);
}

TEST_CASE("the latest revision is read unless one is named", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto second     = sample_plan();
  second.summary_ = "A different plan.";
  second.steps_.pop_back();
  REQUIRE(store::put_plan(*db, "run", "run", 1, sample_plan()).has_value());
  REQUIRE(store::put_plan(*db, "run", "run", 2, second).has_value());
  REQUIRE(store::put_plan(*db, "other", "other", 1, sample_plan()).has_value());

  auto latest = store::get_plan(*db, "run", std::nullopt);
  REQUIRE(latest.has_value());
  REQUIRE(latest->has_value());
  CHECK((*latest)->revision_ == 2);
  CHECK((*latest)->content_.steps_.size() == 1);

  auto first = store::get_plan(*db, "run", 1);
  REQUIRE(first.has_value());
  REQUIRE(first->has_value());
  CHECK((*first)->content_.steps_.size() == 2);

  auto missing_revision = store::get_plan(*db, "run", 3);
  REQUIRE(missing_revision.has_value());
  CHECK_FALSE(missing_revision->has_value());
  auto missing_run = store::get_plan(*db, "nobody", std::nullopt);
  REQUIRE(missing_run.has_value());
  CHECK_FALSE(missing_run->has_value());
}

TEST_CASE("an identical repeat changes nothing", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto first = store::put_plan(*db, "run", "writer-1", 1, sample_plan());
  REQUIRE(first.has_value());
  auto const recorded = scalar(*db, "select recorded_at_ms from plans");
  std::this_thread::sleep_for(std::chrono::milliseconds{15});

  auto again = store::put_plan(*db, "run", "writer-2", 1, sample_plan());
  REQUIRE(again.has_value());
  CHECK_FALSE(again->created_);
  CHECK(again->sha256_ == first->sha256_);
  CHECK(scalar(*db, "select count(*) from plans") == 1);
  CHECK(scalar(*db, "select count(*) from plan_steps") == 2);
  CHECK(scalar(*db, "select recorded_at_ms from plans") == recorded);
  CHECK(scalar(*db, "select count(*) from plans where writer_run_id = 'writer-1'") == 1);

  // A second connection to the same file sees the same single row set.
  auto other = store::open_writer(dir.path(), identity);
  REQUIRE(other.has_value());
  REQUIRE(store::put_plan(*other, "run", "writer-3", 1, sample_plan()).has_value());
  CHECK(scalar(*other, "select count(*) from plan_steps") == 2);
}

TEST_CASE("different content under the same key is a conflict and changes nothing", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::put_plan(*db, "run", "run", 1, sample_plan()).has_value());

  auto changed             = sample_plan();
  changed.steps_[1].title_ = "Make it pass, differently";
  auto refused             = store::put_plan(*db, "run", "run", 1, changed);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == store::error_code::record_conflict);
  CHECK(scalar(*db, "select count(*) from plan_steps where title = 'Make it pass'") == 1);
  CHECK(scalar(*db, "select count(*) from plan_steps where title like '%differently'") == 0);
  CHECK(scalar(*db, "select count(*) from plans") == 1);
}

TEST_CASE("a refused plan writes nothing", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const refuse = [&](store::plan const& candidate, std::string_view why) {
    INFO(why);
    auto result = store::put_plan(*db, "run", "run", 1, candidate);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code() == store::error_code::invalid_input);
    CHECK(scalar(*db, "select count(*) from plans") == 0);
    CHECK(scalar(*db, "select count(*) from plan_steps") == 0);
  };

  auto plan = sample_plan();
  plan.summary_.clear();
  refuse(plan, "empty summary");
  plan = sample_plan();
  plan.steps_.clear();
  refuse(plan, "no steps");
  plan = sample_plan();
  plan.steps_.assign(13, sample_plan().steps_[0]);
  refuse(plan, "more than 12 steps");
  plan               = sample_plan();
  plan.steps_[1].id_ = "first";
  refuse(plan, "repeated step id");
  plan               = sample_plan();
  plan.steps_[0].id_ = "Upper";
  refuse(plan, "an id outside a-z0-9_-");
  plan                  = sample_plan();
  plan.steps_[0].title_ = "two\nlines";
  refuse(plan, "a newline in a one-line field");
  plan                         = sample_plan();
  plan.steps_[0].instructions_ = std::string("bad\0byte", 8);
  refuse(plan, "a NUL byte");
  plan                         = sample_plan();
  plan.steps_[0].instructions_ = "\xff\xfe";
  refuse(plan, "text that is not UTF-8");
  plan                         = sample_plan();
  plan.steps_[0].instructions_ = "   \n ";
  refuse(plan, "blank instructions");
  plan = sample_plan();
  plan.steps_[0].paths_.assign(17, "a");
  refuse(plan, "17 paths");
  plan = sample_plan();
  plan.steps_[0].checks_.assign(5, store::plan_check{.name_ = "c", .argv_ = {"make"}});
  refuse(plan, "5 checks");
  plan = sample_plan();
  plan.steps_[0].checks_[0].argv_.clear();
  refuse(plan, "a check without argv");
  plan = sample_plan();
  for (auto& step : plan.steps_) {
    step.instructions_.assign(4000, 'x');
    step.paths_.assign(16, std::string(256, 'p'));
  }
  plan.steps_.resize(2);
  plan.steps_.insert(plan.steps_.end(), 6, plan.steps_[0]);
  for (auto index = 0uz; index < plan.steps_.size(); ++index) {
    plan.steps_[index].id_ = std::format("step-{}", index);
  }
  refuse(plan, "a plan over 48 KiB");
}

TEST_CASE("run identifiers and revisions are bounded", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  CHECK(store::put_plan(*db, "", "w", 1, sample_plan()).error().code() == store::error_code::invalid_input);
  CHECK(store::put_plan(*db, "r", "", 1, sample_plan()).error().code() == store::error_code::invalid_input);
  CHECK(store::put_plan(*db, std::string(129, 'r'), "w", 1, sample_plan()).error().code() == store::error_code::invalid_input);
  CHECK(store::put_plan(*db, "r", "w", 0, sample_plan()).error().code() == store::error_code::invalid_input);
  CHECK(store::put_plan(*db, std::string(128, 'r'), "w", 1, sample_plan()).has_value());
}

TEST_CASE("deleting a plan removes its steps", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::put_plan(*db, "run", "run", 1, sample_plan()).has_value());
  run(*db, "delete from plans");
  CHECK(scalar(*db, "select count(*) from plan_steps") == 0);
  CHECK(sqlite::execute_sql(db->native_handle(), "insert into plan_steps values ('x', 1, 1, 'a', 't', 'c', '[]', '[]', 'i')",
                            "orphan")
            .has_value() == false);
}

TEST_CASE("a reader of a missing file finds nothing and creates nothing", "[store][open]") {
  directory const dir;
  auto            db = store::open_reader(dir.path(), identity);
  REQUIRE(db.has_value());
  CHECK_FALSE(db->has_value());
  CHECK_FALSE(fs::exists(dir.path()));
}

TEST_CASE("a reader of an existing file that is not yet migrated reads nothing and migrates nothing", "[store][open]") {
  directory const dir;
  {
    auto db = raw_open(dir.path());
    run(db, "create table unrelated (a integer)");
  }
  auto db = store::open_reader(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(db->has_value());
  auto& connection = (*db)->connection_;
  CHECK(scalar(connection, "select count(*) from sqlite_master where name in ('_centurion_migrations', 'plans')") == 0);
  auto plan = store::get_plan(connection, "run", std::nullopt);
  REQUIRE(plan.has_value());
  CHECK_FALSE(plan->has_value());
  auto gates = store::list_gates(connection, "run");
  REQUIRE(gates.has_value());
  CHECK(gates->empty());
  CHECK(scalar(connection, "select count(*) from sqlite_master where name in ('_centurion_migrations', 'plans', 'gates')") == 0);
}

TEST_CASE("a reader reads a recorded plan while another connection holds a write transaction", "[store][open]") {
  directory const dir;
  auto            writer = store::open_writer(dir.path(), identity);
  REQUIRE(writer.has_value());
  REQUIRE(store::put_plan(*writer, "run", "run", 1, sample_plan()).has_value());
  run(*writer, "begin immediate");

  auto reader = store::open_reader(dir.path(), identity);
  REQUIRE(reader.has_value());
  REQUIRE(reader->has_value());
  auto plan = store::get_plan((*reader)->connection_, "run", std::nullopt);
  REQUIRE(plan.has_value());
  CHECK(plan->has_value());
  run(*writer, "rollback");
}

TEST_CASE("the store, its write-ahead log and shared memory are private to the owner", "[store][open]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::put_plan(*db, "run", "run", 1, sample_plan()).has_value());
  auto const wal = fs::path{dir.path().string() + "-wal"};
  auto const shm = fs::path{dir.path().string() + "-shm"};
  REQUIRE(fs::exists(wal));
  REQUIRE(fs::exists(shm));
  CHECK(mode_of(dir.path()) == 0600U);
  CHECK(mode_of(wal) == 0600U);
  CHECK(mode_of(shm) == 0600U);
}

TEST_CASE("opening a store does not widen the mode of a file that exists", "[store][open]") {
  directory const dir;
  {
    auto db = raw_open(dir.path());
    run(db, "create table unrelated (a integer)");
  }
  REQUIRE(::chmod(dir.path().c_str(), 0640) == 0);
  auto db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  CHECK(mode_of(dir.path()) == 0640U);
}

TEST_CASE("a writer that cannot create the file says the store is unavailable", "[store][open]") {
  directory const dir;
  auto            db = store::open_writer(dir.path("missing-directory/store.db"), identity);
  REQUIRE_FALSE(db.has_value());
  CHECK(db.error().code() == store::error_code::store_unavailable);
}

TEST_CASE("the canonical form is stable and ordered", "[store][plan]") {
  auto const text = store::canonical(sample_plan());
  CHECK(
      text.starts_with(R"({"summary":"Add the feature in two steps.","steps":[{"id":"first","title":"Write the failing test",)"));
  CHECK(text.contains(R"("checks":[{"name":"unit","argv":["make","test"]}]})"));
  CHECK(store::digest(sample_plan()) == store::digest(sample_plan()));
  auto changed = sample_plan();
  std::ranges::swap(changed.steps_[0], changed.steps_[1]);
  CHECK(store::digest(changed) != store::digest(sample_plan()));
}

namespace {

/// The scripts before @p version, as a store written by an older centurion has them.
auto apply_older(fs::path const& path, std::int64_t versions) -> void {
  auto scripts = owned_scripts();
  std::erase_if(scripts, [&](auto const& entry) { return std::stoll(entry.first.substr(0, 4)) > versions; });
  auto db = raw_open(path);
  REQUIRE(migrator_for(scripts).run(db).has_value());
}

auto sample_gate() -> store::gate {
  return store::gate{.name_ = "review", .summary_ = "Review the change.\nThen decide.", .answers_ = {"approve", "reject"}};
}

constexpr auto gate_key = std::string_view{"phase-1.gate-1"};

auto sample_answer(std::string_view answer_id = "answer-1", std::string_view decision = "reject") -> store::gate_answer {
  return store::gate_answer{.answer_id_      = std::string{answer_id},
                            .interaction_id_ = "interaction-1",
                            .decision_       = std::string{decision},
                            .reason_         = "the second step is wrong",
                            .by_principal_   = "local"};
}

auto sample_note(std::string_view note_id = "note-1") -> store::steering_note {
  return store::steering_note{.note_id_       = std::string{note_id},
                              .target_run_id_ = "child-run",
                              .by_principal_  = "local",
                              .request_key_   = "key-1",
                              .note_          = "Prefer the smaller change."};
}

} // namespace

TEST_CASE("a store names the engine database it belongs to, and a writer for another one is refused", "[store][identity]") {
  directory const dir;
  {
    auto db = store::open_writer(dir.path(), "/engine/one.db");
    REQUIRE(db.has_value());
    CHECK(scalar(*db, "select count(*) from store_identity") == 1);
  }
  SECTION("the same engine database opens again, and the row stays one") {
    auto db = store::open_writer(dir.path(), "/engine/one.db");
    REQUIRE(db.has_value());
    CHECK(scalar(*db, "select count(*) from store_identity") == 1);
  }
  SECTION("a writer for another engine database is store_mismatch and the store is not changed") {
    auto db = store::open_writer(dir.path(), "/engine/two.db");
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::store_mismatch);
    CHECK(db.error().message().contains("/engine/one.db"));
    auto check = raw_open(dir.path());
    CHECK(scalar(check, "select count(*) from store_identity where engine_database = '/engine/one.db'") == 1);
    CHECK(scalar(check, "select count(*) from store_identity") == 1);
  }
  SECTION("a writer that may not migrate is refused the same way") {
    auto db = store::open_writer(dir.path(), "/engine/two.db", store::migration_mode::require);
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::store_mismatch);
  }
  SECTION("a reader for another engine database reads and warns") {
    auto other = store::open_reader(dir.path(), "/engine/two.db");
    REQUIRE(other.has_value());
    REQUIRE(other->has_value());
    CHECK((*other)->warning_.contains("/engine/one.db"));
    auto same = store::open_reader(dir.path(), "/engine/one.db");
    REQUIRE(same.has_value());
    REQUIRE(same->has_value());
    CHECK((*same)->warning_.empty());
  }
}

TEST_CASE("the identity of an engine database is its resolved absolute path", "[store][identity]") {
  directory const dir;
  auto const      real = dir.path("real");
  fs::create_directory(real);
  fs::create_directory_symlink(real, dir.path("link"));
  CHECK(store::identity_of(dir.path("link/centurion.db")) == (real / "centurion.db").string());
  CHECK(store::identity_of(dir.path("real/../real/centurion.db")) == (real / "centurion.db").string());
  CHECK(store::identity_of(":memory:") == ":memory:");
  CHECK(store::identity_of("").empty() == false);
  CHECK(fs::path{store::identity_of("relative.db")}.is_absolute());
}

TEST_CASE("a reader leaves an older store as it is and reads what it has", "[store][open][migrate]") {
  directory const dir;
  apply_older(dir.path(), 1);
  {
    auto db = raw_open(dir.path());
    run(db, "insert into plans (run_id, revision, writer_run_id, summary, step_count, plan_sha256, recorded_at_ms) "
            "values ('run', 1, 'w', 's', 1, '0123456789012345678901234567890123456789012345678901234567890123', 1)");
  }
  {
    auto opened = store::open_reader(dir.path(), identity);
    REQUIRE(opened.has_value());
    REQUIRE(opened->has_value());
    auto& connection = (*opened)->connection_;
    CHECK(scalar(connection, "select count(*) from _centurion_migrations") == 1);
    CHECK(scalar(connection, "select count(*) from sqlite_master where name in ('store_identity', 'gates', 'steering_notes')") ==
          0);
    CHECK((*opened)->warning_.empty());
    // A table the store lacks has nothing recorded; a table it has is read.
    auto gates = store::list_gates(connection, "run");
    REQUIRE(gates.has_value());
    CHECK(gates->empty());
    auto note = store::get_steering_note(connection, "run", "note-1");
    REQUIRE(note.has_value());
    CHECK_FALSE(note->has_value());
    auto plan = store::get_plan(connection, "run", std::nullopt);
    REQUIRE(plan.has_value());
    CHECK(plan->has_value());
  }
  auto check = raw_open(dir.path());
  CHECK(scalar(check, "select count(*) from _centurion_migrations") == 1);
  CHECK(scalar(check, "select count(*) from sqlite_master where name in ('store_identity', 'gates', 'steering_notes')") == 0);
}

TEST_CASE("a writer that may not migrate refuses an older store and an absent one, and never changes either",
          "[store][open][migrate]") {
  directory const dir;
  SECTION("an absent store is not created") {
    auto db = store::open_writer(dir.path(), identity, store::migration_mode::require);
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::migration_required);
    CHECK(db.error().message().contains("restart centurion serve"));
    CHECK_FALSE(fs::exists(dir.path()));
  }
  SECTION("an older store is not migrated") {
    apply_older(dir.path(), 2);
    auto db = store::open_writer(dir.path(), identity, store::migration_mode::require);
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::migration_required);
    auto check = raw_open(dir.path());
    CHECK(scalar(check, "select count(*) from _centurion_migrations") == 2);
    CHECK(scalar(check, "select count(*) from sqlite_master where name = 'gates'") == 0);
  }
  SECTION("a store that is current opens, and records the identity when it has none") {
    {
      auto db = raw_open(dir.path());
      REQUIRE(store::migrate(db).has_value());
    }
    auto db = store::open_writer(dir.path(), identity, store::migration_mode::require);
    REQUIRE(db.has_value());
    CHECK(scalar(*db, "select count(*) from store_identity") == 1);
    REQUIRE(store::put_gate(*db, "run", "run", gate_key, sample_gate()).has_value());
  }
  SECTION("a store a newer centurion wrote is version_skew") {
    {
      auto scripts = owned_scripts();
      scripts.emplace_back("0008_later.up.sql", "create table later (a integer);");
      scripts.emplace_back("0008_later.down.sql", "drop table later;");
      auto db = raw_open(dir.path());
      REQUIRE(migrator_for(scripts).run(db).has_value());
    }
    auto db = store::open_writer(dir.path(), identity, store::migration_mode::require);
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::version_skew);
  }
}

TEST_CASE("a gate is recorded once and read back", "[store][gate]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto first = store::put_gate(*db, "root", "writer", gate_key, sample_gate());
  REQUIRE(first.has_value());
  CHECK(first->created_);
  CHECK(first->sha256_ == store::digest(sample_gate()));

  auto found = store::get_gate(*db, "root", "writer", gate_key);
  REQUIRE(found.has_value());
  REQUIRE(found->has_value());
  CHECK((*found)->content_.name_ == "review");
  CHECK((*found)->content_.summary_ == "Review the change.\nThen decide.");
  CHECK((*found)->content_.answers_ == std::vector<std::string>{"approve", "reject"});
  CHECK((*found)->sha256_ == first->sha256_);
  CHECK((*found)->opened_at_ms_ > 0);

  SECTION("the same gate again changes nothing") {
    auto const before = scalar(*db, "select opened_at_ms from gates");
    auto       again  = store::put_gate(*db, "root", "writer", gate_key, sample_gate());
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    CHECK(scalar(*db, "select count(*) from gates") == 1);
    CHECK(scalar(*db, "select opened_at_ms from gates") == before);
  }
  SECTION("other content under the same key is a conflict and changes nothing") {
    auto changed     = sample_gate();
    changed.summary_ = "Another summary.";
    auto again       = store::put_gate(*db, "root", "writer", gate_key, changed);
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from gates where summary = 'Review the change.\nThen decide.'") == 1);
  }
  SECTION("the same key from another writer run is another gate") {
    REQUIRE(store::put_gate(*db, "root", "other-writer", gate_key, sample_gate()).has_value());
    auto all = store::list_gates(*db, "root");
    REQUIRE(all.has_value());
    CHECK(all->size() == 2);
    auto elsewhere = store::list_gates(*db, "another-root");
    REQUIRE(elsewhere.has_value());
    CHECK(elsewhere->empty());
  }
}

TEST_CASE("a gate that breaks the bounds is refused and writes nothing", "[store][gate]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto refused = [&](store::gate const& value, std::string_view key = gate_key) {
    auto put = store::put_gate(*db, "root", "writer", key, value);
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code() == store::error_code::invalid_input);
  };
  auto with = [](auto change) {
    auto value = sample_gate();
    change(value);
    return value;
  };
  refused(with([](store::gate& g) { g.name_ = ""; }));
  refused(with([](store::gate& g) { g.name_ = "Has Capitals"; }));
  refused(with([](store::gate& g) { g.name_ = std::string(65, 'a'); }));
  refused(with([](store::gate& g) { g.summary_ = ""; }));
  refused(with([](store::gate& g) { g.summary_ = std::string(store::max_gate_summary_bytes + 1, 'a'); }));
  refused(with([](store::gate& g) { g.summary_ = "bad\x01text"; }));
  refused(with([](store::gate& g) { g.answers_ = {}; }));
  refused(with([](store::gate& g) { g.answers_ = {"approve", "approve"}; }));
  refused(with([](store::gate& g) { g.answers_ = {"Approve"}; }));
  refused(with([](store::gate& g) { g.answers_ = std::vector<std::string>(9, "a"); }));
  refused(sample_gate(), "gate-1");
  refused(sample_gate(), "phase-1.gate-");
  refused(sample_gate(), "phase-1234567.gate-1");
  CHECK(scalar(*db, "select count(*) from gates") == 0);
  // A summary of exactly the limit is allowed.
  auto edge     = sample_gate();
  edge.summary_ = std::string(store::max_gate_summary_bytes, 'a');
  CHECK(store::put_gate(*db, "root", "writer", gate_key, edge).has_value());
}

TEST_CASE("answers to a gate are attempts, and the gate stays open to more", "[store][gate][answer]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::put_gate(*db, "root", "writer", gate_key, sample_gate()).has_value());

  auto first = store::put_gate_answer(*db, "root", "writer", gate_key, sample_answer("answer-1"));
  REQUIRE(first.has_value());
  CHECK(first->created_);

  SECTION("the same attempt again is a no-op") {
    auto again = store::put_gate_answer(*db, "root", "writer", gate_key, sample_answer("answer-1"));
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    CHECK(scalar(*db, "select count(*) from gate_answers") == 1);
  }
  SECTION("other content under the same attempt is a conflict") {
    auto changed    = sample_answer("answer-1");
    changed.reason_ = "another reason";
    auto again      = store::put_gate_answer(*db, "root", "writer", gate_key, changed);
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().code() == store::error_code::record_conflict);
  }
  SECTION("another attempt is recorded beside the first") {
    auto second = sample_answer("answer-2", "approve");
    second.reason_.clear();
    REQUIRE(store::put_gate_answer(*db, "root", "writer", gate_key, second).has_value());
    auto all = store::list_gate_answers(*db, "root", "writer", gate_key);
    REQUIRE(all.has_value());
    REQUIRE(all->size() == 2);
    auto one = store::get_gate_answer(*db, "root", "writer", gate_key, "answer-2");
    REQUIRE(one.has_value());
    REQUIRE(one->has_value());
    CHECK((*one)->content_.decision_ == "approve");
    CHECK((*one)->content_.reason_.empty());
    CHECK((*one)->content_.by_principal_ == "local");
    CHECK((*one)->content_.interaction_id_ == "interaction-1");
  }
  SECTION("an answer is read back with its reason") {
    auto one = store::get_gate_answer(*db, "root", "writer", gate_key, "answer-1");
    REQUIRE(one.has_value());
    REQUIRE(one->has_value());
    CHECK((*one)->content_.reason_ == "the second step is wrong");
    auto missing = store::get_gate_answer(*db, "root", "writer", gate_key, "answer-9");
    REQUIRE(missing.has_value());
    CHECK_FALSE(missing->has_value());
    auto elsewhere = store::get_gate_answer(*db, "root", "other", gate_key, "answer-1");
    REQUIRE(elsewhere.has_value());
    CHECK_FALSE(elsewhere->has_value());
  }
  SECTION("a decision the gate does not accept, or a gate that is not recorded, is refused") {
    auto unknown = store::put_gate_answer(*db, "root", "writer", gate_key, sample_answer("answer-3", "maybe"));
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().code() == store::error_code::invalid_input);
    auto none = store::put_gate_answer(*db, "root", "writer", "phase-2.gate-1", sample_answer("answer-3"));
    REQUIRE_FALSE(none.has_value());
    CHECK(none.error().code() == store::error_code::invalid_input);
    CHECK(none.error().message().contains("not recorded"));
    CHECK(scalar(*db, "select count(*) from gate_answers") == 1);
  }
  SECTION("the bounds of an answer are kept") {
    auto too_long    = sample_answer("answer-4");
    too_long.reason_ = std::string(store::max_reason_bytes + 1, 'a');
    CHECK_FALSE(store::put_gate_answer(*db, "root", "writer", gate_key, too_long).has_value());
    auto empty_by          = sample_answer("answer-4");
    empty_by.by_principal_ = "";
    CHECK_FALSE(store::put_gate_answer(*db, "root", "writer", gate_key, empty_by).has_value());
    auto no_interaction            = sample_answer("answer-4");
    no_interaction.interaction_id_ = "";
    CHECK_FALSE(store::put_gate_answer(*db, "root", "writer", gate_key, no_interaction).has_value());
    CHECK(scalar(*db, "select count(*) from gate_answers") == 1);
  }
  SECTION("deleting a gate deletes its answers and its settlement") {
    REQUIRE(store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = "answer-1", .decision_ = "reject"})
                .has_value());
    run(*db, "delete from gates");
    CHECK(scalar(*db, "select count(*) from gate_answers") == 0);
    CHECK(scalar(*db, "select count(*) from gate_settlements") == 0);
  }
}

TEST_CASE("the outcome of a gate is recorded once", "[store][gate][settlement]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  REQUIRE(store::put_gate(*db, "root", "writer", gate_key, sample_gate()).has_value());

  SECTION("an outcome with an answer, and one without, are read back") {
    REQUIRE(store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = "answer-1", .decision_ = "approve"})
                .has_value());
    auto with = store::get_gate_settlement(*db, "root", "writer", gate_key);
    REQUIRE(with.has_value());
    REQUIRE(with->has_value());
    CHECK((*with)->content_.answer_id_ == std::optional<std::string>{"answer-1"});
    CHECK((*with)->content_.decision_ == "approve");
    CHECK((*with)->settled_at_ms_ > 0);

    REQUIRE(store::put_gate(*db, "root", "writer", "phase-1.gate-2", sample_gate()).has_value());
    REQUIRE(
        store::put_gate_settlement(*db, "root", "writer", "phase-1.gate-2", {.answer_id_ = std::nullopt, .decision_ = "reject"})
            .has_value());
    auto without = store::get_gate_settlement(*db, "root", "writer", "phase-1.gate-2");
    REQUIRE(without.has_value());
    REQUIRE(without->has_value());
    CHECK_FALSE((*without)->content_.answer_id_.has_value());
    auto all = store::list_gate_settlements(*db, "root");
    REQUIRE(all.has_value());
    CHECK(all->size() == 2);
  }
  SECTION("the same outcome again is a no-op, another is a conflict") {
    REQUIRE(store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = std::nullopt, .decision_ = "reject"})
                .has_value());
    auto same = store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = std::nullopt, .decision_ = "reject"});
    REQUIRE(same.has_value());
    CHECK_FALSE(same->created_);
    auto other =
        store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = std::nullopt, .decision_ = "approve"});
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code() == store::error_code::record_conflict);
    auto answered =
        store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = "answer-1", .decision_ = "reject"});
    REQUIRE_FALSE(answered.has_value());
    CHECK(answered.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from gate_settlements") == 1);
  }
  SECTION("a gate that is not recorded has no outcome, and the bounds are kept") {
    auto none =
        store::put_gate_settlement(*db, "root", "writer", "phase-9.gate-9", {.answer_id_ = std::nullopt, .decision_ = "reject"});
    REQUIRE_FALSE(none.has_value());
    CHECK(none.error().code() == store::error_code::invalid_input);
    CHECK_FALSE(store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = std::nullopt, .decision_ = "Reject"})
                    .has_value());
    CHECK_FALSE(
        store::put_gate_settlement(*db, "root", "writer", gate_key, {.answer_id_ = "", .decision_ = "reject"}).has_value());
    CHECK(scalar(*db, "select count(*) from gate_settlements") == 0);
  }
}

TEST_CASE("a steering note is found again by its principal and request key", "[store][steering]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto first = store::put_steering_note(*db, "root", sample_note("note-1"));
  REQUIRE(first.has_value());
  CHECK(first->created_);
  CHECK(first->note_id_ == "note-1");

  SECTION("the same request again returns the first identifier and adds nothing") {
    auto again = store::put_steering_note(*db, "root", sample_note("note-2"));
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    CHECK(again->note_id_ == "note-1");
    CHECK(again->sha256_ == first->sha256_);
    CHECK(scalar(*db, "select count(*) from steering_notes") == 1);
  }
  SECTION("another note under the same request is a conflict and adds nothing") {
    auto changed  = sample_note("note-2");
    changed.note_ = "A different note.";
    auto again    = store::put_steering_note(*db, "root", changed);
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from steering_notes") == 1);
  }
  SECTION("another principal with the same key has a note of its own") {
    auto other          = sample_note("note-2");
    other.by_principal_ = "someone";
    auto added          = store::put_steering_note(*db, "root", other);
    REQUIRE(added.has_value());
    CHECK(added->created_);
    CHECK(added->note_id_ == "note-2");
    auto all = store::list_steering_notes(*db, "root");
    REQUIRE(all.has_value());
    CHECK(all->size() == 2);
  }
  SECTION("a note is read back, with its target, and only under its root") {
    auto found = store::get_steering_note(*db, "root", "note-1");
    REQUIRE(found.has_value());
    REQUIRE(found->has_value());
    CHECK((*found)->content_.note_ == "Prefer the smaller change.");
    CHECK((*found)->content_.target_run_id_ == "child-run");
    CHECK((*found)->content_.by_principal_ == "local");
    CHECK((*found)->content_.request_key_ == "key-1");
    CHECK((*found)->sent_at_ms_ > 0);
    auto elsewhere = store::get_steering_note(*db, "another-root", "note-1");
    REQUIRE(elsewhere.has_value());
    CHECK_FALSE(elsewhere->has_value());
  }
  SECTION("the bounds of a note are kept") {
    auto too_long         = sample_note("note-3");
    too_long.request_key_ = "key-3";
    too_long.note_        = std::string(store::max_note_bytes + 1, 'a');
    CHECK_FALSE(store::put_steering_note(*db, "root", too_long).has_value());
    auto blank         = sample_note("note-3");
    blank.request_key_ = "key-3";
    blank.note_        = "   ";
    CHECK_FALSE(store::put_steering_note(*db, "root", blank).has_value());
    auto no_target           = sample_note("note-3");
    no_target.request_key_   = "key-3";
    no_target.target_run_id_ = "";
    CHECK_FALSE(store::put_steering_note(*db, "root", no_target).has_value());
    auto edge         = sample_note("note-3");
    edge.request_key_ = "key-3";
    edge.note_        = std::string(store::max_note_bytes, 'a');
    CHECK(store::put_steering_note(*db, "root", edge).has_value());
    CHECK(scalar(*db, "select count(*) from steering_notes") == 2);
  }
}

TEST_CASE("the canonical forms leave out what is not content", "[store][gate][steering]") {
  CHECK(store::canonical(sample_gate()) ==
        R"({"name":"review","summary":"Review the change.\nThen decide.","answers":["approve","reject"]})");
  CHECK(store::canonical(store::gate_settlement{.answer_id_ = std::nullopt, .decision_ = "reject"}) ==
        R"({"answer_id":null,"decision":"reject"})");
  CHECK(store::canonical(store::gate_settlement{.answer_id_ = "a", .decision_ = "reject"}) ==
        R"({"answer_id":"a","decision":"reject"})");
  CHECK(store::digest(sample_note("note-1")) == store::digest(sample_note("note-2")));
  CHECK(store::digest(sample_answer("answer-1")) != store::digest(sample_answer("answer-2")));
}

namespace {

auto sample_snapshot(std::string_view label = "after the build") -> store::workspace_snapshot {
  return store::workspace_snapshot{
      .label_       = std::string{label},
      .base_commit_ = std::string(40, 'a'),
      .head_        = std::string(40, 'b'),
      .files_ = {store::snapshot_file{.path_ = "NOTES.md", .status_ = 'M', .added_ = 2, .removed_ = 1},
                 store::snapshot_file{.path_ = "src/new.cpp", .status_ = '?', .added_ = 10, .removed_ = 0},
                 store::snapshot_file{.path_ = "long/path", .status_ = 'A', .added_ = 1, .removed_ = 0, .path_truncated_ = true}},
      .diff_  = "diff --git a/NOTES.md b/NOTES.md\n+added\n",
      .truncated_ = true};
}

} // namespace

TEST_CASE("a workspace snapshot is recorded and read back, and the first write wins", "[store][workspace]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto put = store::put_workspace_snapshot(*db, "root", "writer", "phase-1.changes-2", sample_snapshot());
  REQUIRE(put.has_value());
  CHECK(put->created_);
  CHECK(put->stored_.run_id_ == "root");
  CHECK(put->stored_.writer_run_id_ == "writer");
  CHECK(put->stored_.call_key_ == "phase-1.changes-2");
  CHECK(put->stored_.sha256_ == store::digest(sample_snapshot()));
  CHECK(scalar(*db, "select count(*) from workspace_snapshots") == 1);

  auto found = store::get_workspace_snapshot(*db, "root", "writer", "phase-1.changes-2");
  REQUIRE(found.has_value());
  REQUIRE(found->has_value());
  auto const& row = (*found)->content_;
  CHECK((*found)->sha256_ == put->stored_.sha256_);
  CHECK((*found)->recorded_at_ms_ == put->stored_.recorded_at_ms_);
  CHECK((*found)->recorded_at_ms_ > 0);
  CHECK(row.label_ == "after the build");
  CHECK(row.base_commit_ == std::string(40, 'a'));
  CHECK(row.head_ == std::string(40, 'b'));
  CHECK(row.diff_ == "diff --git a/NOTES.md b/NOTES.md\n+added\n");
  CHECK(row.truncated_);
  REQUIRE(row.files_.size() == 3);
  CHECK(row.files_[0].path_ == "NOTES.md");
  CHECK(row.files_[0].status_ == 'M');
  CHECK(row.files_[0].added_ == 2);
  CHECK(row.files_[0].removed_ == 1);
  CHECK_FALSE(row.files_[0].path_truncated_);
  CHECK(row.files_[1].status_ == '?');
  CHECK(row.files_[2].path_truncated_);

  SECTION("another snapshot under the key is not written, and the first comes back") {
    auto again = store::put_workspace_snapshot(*db, "root", "writer", "phase-1.changes-2", sample_snapshot("later"));
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    CHECK(again->stored_.content_.label_ == "after the build");
    CHECK(again->stored_.sha256_ == put->stored_.sha256_);
    CHECK(again->stored_.recorded_at_ms_ == put->stored_.recorded_at_ms_);
    CHECK(scalar(*db, "select count(*) from workspace_snapshots") == 1);
  }
  SECTION("a key is the root, the writer and the call's key") {
    REQUIRE(
        store::put_workspace_snapshot(*db, "root", "other-writer", "phase-1.changes-2", sample_snapshot("b")).value().created_);
    REQUIRE(store::put_workspace_snapshot(*db, "root", "writer", "phase-1.changes-4", sample_snapshot("c")).value().created_);
    REQUIRE(
        store::put_workspace_snapshot(*db, "other-root", "writer", "phase-1.changes-2", sample_snapshot("d")).value().created_);
    CHECK(scalar(*db, "select count(*) from workspace_snapshots") == 4);
    auto all = store::list_workspace_snapshots(*db, "root", std::nullopt);
    REQUIRE(all.has_value());
    CHECK(all->size() == 3);
    auto mine = store::list_workspace_snapshots(*db, "root", std::string_view{"writer"});
    REQUIRE(mine.has_value());
    REQUIRE(mine->size() == 2);
    CHECK(mine->front().call_key_ == "phase-1.changes-2");
    auto nobody = store::list_workspace_snapshots(*db, "root", std::string_view{"nobody"});
    REQUIRE(nobody.has_value());
    CHECK(nobody->empty());
    auto elsewhere = store::get_workspace_snapshot(*db, "other-root", "writer", "phase-1.changes-4");
    REQUIRE(elsewhere.has_value());
    CHECK_FALSE(elsewhere->has_value());
  }
}

TEST_CASE("a store without the snapshot table has no snapshots", "[store][workspace]") {
  directory const dir;
  {
    auto db = raw_open(dir.path());
  }
  auto reader = store::open_reader(dir.path(), identity);
  REQUIRE(reader.has_value());
  REQUIRE(reader->has_value());
  auto found = store::get_workspace_snapshot((*reader)->connection_, "root", "writer", "k");
  REQUIRE(found.has_value());
  CHECK_FALSE(found->has_value());
  auto listed = store::list_workspace_snapshots((*reader)->connection_, "root", std::nullopt);
  REQUIRE(listed.has_value());
  CHECK(listed->empty());
}

TEST_CASE("the bounds of a snapshot are kept", "[store][workspace]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const put = [&](store::workspace_snapshot const& value, std::string_view key = "k") {
    return store::put_workspace_snapshot(*db, "root", "writer", key, value);
  };
  auto const refused = [&](auto&& change) {
    auto value = sample_snapshot();
    change(value);
    auto result = put(value);
    return !result.has_value() && result.error().code() == store::error_code::invalid_input;
  };

  CHECK(refused([](auto& v) { v.label_ = std::string(store::max_snapshot_label_bytes + 1, 'a'); }));
  CHECK(refused([](auto& v) { v.label_ = "two\nlines"; }));
  CHECK(refused([](auto& v) { v.label_ = "\xff"; }));
  CHECK(refused([](auto& v) { v.base_commit_ = "abc"; }));
  CHECK(refused([](auto& v) { v.head_ = std::string(40, 'G'); }));
  CHECK(refused([](auto& v) { v.files_.assign(store::max_snapshot_files + 1, store::snapshot_file{.path_ = "a"}); }));
  CHECK(refused([](auto& v) { v.files_.front().path_ = ""; }));
  CHECK(refused([](auto& v) { v.files_.front().path_ = std::string(store::max_snapshot_path_bytes + 1, 'p'); }));
  CHECK(refused([](auto& v) { v.files_.front().status_ = 'X'; }));
  CHECK(refused([](auto& v) { v.diff_ = std::string(store::max_snapshot_diff_bytes + 1, 'd'); }));
  CHECK(refused([](auto& v) { v.diff_ = "\xc3"; }));
  CHECK(scalar(*db, "select count(*) from workspace_snapshots") == 0);

  // The edges are accepted: an empty label and file list, a full diff, a diff with newlines, tabs and a NUL.
  auto edge   = sample_snapshot("");
  edge.files_ = {};
  edge.diff_  = std::string(store::max_snapshot_diff_bytes, 'd');
  CHECK(put(edge, "edge-1").has_value());
  edge.diff_        = std::string{"a\tb\nc\0d\n", 8};
  auto const stored = put(edge, "edge-2");
  REQUIRE(stored.has_value());
  auto const read = store::get_workspace_snapshot(*db, "root", "writer", "edge-2");
  REQUIRE(read.has_value());
  REQUIRE(read->has_value());
  CHECK((*read)->content_.diff_ == edge.diff_);

  // The identity is checked too.
  CHECK_FALSE(store::put_workspace_snapshot(*db, "", "writer", "k", sample_snapshot()).has_value());
  CHECK_FALSE(store::put_workspace_snapshot(*db, "root", "", "k", sample_snapshot()).has_value());
  CHECK_FALSE(store::put_workspace_snapshot(*db, "root", "writer", "", sample_snapshot()).has_value());
  CHECK_FALSE(store::put_workspace_snapshot(*db, "root", "writer", std::string(65, 'k'), sample_snapshot()).has_value());
  CHECK(scalar(*db, "select count(*) from workspace_snapshots") == 2);
}

TEST_CASE("the canonical form of a snapshot is fixed", "[store][workspace]") {
  auto value   = sample_snapshot();
  value.files_ = {value.files_[0], value.files_[2]};
  CHECK(
      store::canonical(value) ==
      std::string{R"({"label":"after the build","base_commit":")"} + std::string(40, 'a') + R"(","head":")" +
          std::string(40, 'b') +
          R"(","files":[{"path":"NOTES.md","status":"M","added":2,"removed":1},{"path":"long/path","path_truncated":true,"status":"A","added":1,"removed":0}],"diff":"diff --git a/NOTES.md b/NOTES.md\n+added\n","truncated":true})");
  CHECK(store::digest(sample_snapshot("a")) != store::digest(sample_snapshot("b")));
}

// ---------------------------------------------------------------------------
// The delivery records (ADR-0096)

namespace {

auto sample_finding(std::string_view title = "The file is wrong") -> store::review_finding {
  return store::review_finding{.severity_ = "blocking",
                               .scope_    = "build",
                               .title_    = std::string{title},
                               .detail_   = "Line one.\nLine two.",
                               .path_     = "src/a.cpp",
                               .line_     = 12,
                               .lens_     = "correctness"};
}

auto sample_pull_request(std::string_view title = "Add two files") -> store::pull_request {
  return store::pull_request{.verdict_ = "done",
                             .reason_  = "every acceptance check passed and no finding blocks",
                             .title_   = std::string{title},
                             .body_    = "## Summary\nAdd two files.\n\n## Files changed\n- one.txt\n",
                             .branch_  = "feat/chain",
                             .head_    = std::string(40, 'c')};
}

auto sample_request(std::string_view prompt = "Add two files.") -> store::delivery_request {
  return store::delivery_request{.prompt_             = std::string{prompt},
                                 .spec_path_          = "docs/spec.md",
                                 .branch_             = "feat/chain",
                                 .shape_name_         = "baseline",
                                 .max_rounds_         = 2,
                                 .fix_rounds_         = 1,
                                 .attempt_budget_     = 4096,
                                 .budget_micro_usd_   = 2'500'000,
                                 .max_call_micro_usd_ = 500'000,
                                 .lenses_             = {"correctness", "risk"},
                                 .block_on_major_     = true};
}

auto sample_review(std::string_view summary = "Two findings.") -> store::review {
  auto minor = store::review_finding{.severity_ = "minor",
                                     .scope_    = "build",
                                     .title_    = "Naming",
                                     .detail_   = "A name.",
                                     .path_     = std::nullopt,
                                     .line_     = std::nullopt,
                                     .lens_     = std::nullopt};
  return store::review{.actor_         = "centurion-delivery-review@1",
                       .summary_       = std::string{summary},
                       .lenses_        = {"correctness", "risk"},
                       .truncated_     = true,
                       .files_changed_ = 3,
                       .findings_      = {sample_finding(), minor}};
}

auto sample_decision(std::string_view action = "rework_build") -> store::decision {
  auto value = store::decision{
      .action_     = std::string{action},
      .reason_     = "an acceptance check failed: files-exist",
      .blocking_   = 1,
      .acceptance_ = {{"build", true}, {"files-exist", false}},
      .steps_      = {{"one", true, std::string(40, 'd'), std::nullopt}, {"two", false, std::nullopt, "checks_failed"}},
      .rework_     = std::nullopt};
  if (action != "done" && action != "escalate") {
    value.rework_ = store::rework{.summary_ = "two checks failed", .findings_ = {sample_finding()}};
  }
  return value;
}

} // namespace

TEST_CASE("a pull request is recorded once per writer and read back", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto put = store::put_pull_request(*db, "root", "writer", sample_pull_request());
  REQUIRE(put.has_value());
  CHECK(put->created_);
  CHECK(put->sha256_ == store::digest(sample_pull_request()));

  auto listed = store::list_pull_requests(*db, "root", std::nullopt);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  auto const& row = listed->front();
  CHECK(row.run_id_ == "root");
  CHECK(row.writer_run_id_ == "writer");
  CHECK(row.sha256_ == put->sha256_);
  CHECK(row.recorded_at_ms_ > 0);
  CHECK(row.content_.verdict_ == "done");
  CHECK(row.content_.title_ == "Add two files");
  CHECK(row.content_.body_ == sample_pull_request().body_);
  CHECK(row.content_.branch_ == "feat/chain");
  CHECK(row.content_.head_ == std::optional<std::string>{std::string(40, 'c')});

  SECTION("the same pull request again changes nothing, and another is a conflict") {
    auto again = store::put_pull_request(*db, "root", "writer", sample_pull_request());
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    auto other = store::put_pull_request(*db, "root", "writer", sample_pull_request("Another title"));
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from pull_requests") == 1);
    CHECK(scalar(*db, "select recorded_at_ms from pull_requests") == row.recorded_at_ms_);
  }
  SECTION("two writers under one root do not collide, and a pull request may have no head") {
    auto headless  = sample_pull_request("Second");
    headless.head_ = std::nullopt;
    REQUIRE(store::put_pull_request(*db, "root", "other-writer", headless).value().created_);
    REQUIRE(store::put_pull_request(*db, "other-root", "writer", sample_pull_request("Third")).value().created_);
    auto all = store::list_pull_requests(*db, "root", std::nullopt);
    REQUIRE(all.has_value());
    CHECK(all->size() == 2);
    auto mine = store::list_pull_requests(*db, "root", std::string_view{"other-writer"});
    REQUIRE(mine.has_value());
    REQUIRE(mine->size() == 1);
    CHECK_FALSE(mine->front().content_.head_.has_value());
    CHECK(scalar(*db, "select count(*) from pull_requests where head is null") == 1);
  }
}

TEST_CASE("a pull request that breaks the bounds is refused and writes nothing", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const refused = [&](auto&& change) {
    auto value = sample_pull_request();
    change(value);
    auto result = store::put_pull_request(*db, "root", "writer", value);
    return !result.has_value() && result.error().code() == store::error_code::invalid_input;
  };
  CHECK(refused([](auto& v) { v.verdict_ = "maybe"; }));
  CHECK(refused([](auto& v) { v.title_ = ""; }));
  CHECK(refused([](auto& v) { v.title_ = "two\nlines"; }));
  CHECK(refused([](auto& v) { v.title_ = std::string(store::max_pull_request_title_bytes + 1, 't'); }));
  CHECK(refused([](auto& v) { v.body_ = ""; }));
  CHECK(refused([](auto& v) { v.body_ = std::string(store::max_pull_request_body_bytes + 1, 'b'); }));
  CHECK(refused([](auto& v) { v.body_ = "bad \x01 byte"; }));
  CHECK(refused([](auto& v) { v.reason_ = std::string(store::max_delivery_reason_bytes + 1, 'r'); }));
  CHECK(refused([](auto& v) { v.branch_ = ""; }));
  CHECK(refused([](auto& v) { v.head_ = "abc"; }));
  CHECK(scalar(*db, "select count(*) from pull_requests") == 0);

  // The edges are accepted: an empty reason, a full body, an escalated verdict.
  auto edge     = sample_pull_request();
  edge.reason_  = "";
  edge.body_    = std::string(store::max_pull_request_body_bytes, 'b');
  edge.verdict_ = "escalated";
  CHECK(store::put_pull_request(*db, "root", "writer", edge).has_value());
  CHECK_FALSE(store::put_pull_request(*db, "", "writer", edge).has_value());
  CHECK_FALSE(store::put_pull_request(*db, "root", "", edge).has_value());
}

TEST_CASE("a delivery request is recorded once per writer and read back", "[store][delivery][request]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto put = store::put_delivery_request(*db, "root", "writer", sample_request());
  REQUIRE(put.has_value());
  CHECK(put->created_);
  CHECK(put->sha256_ == store::digest(sample_request()));

  auto listed = store::list_delivery_requests(*db, "root", std::nullopt);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  auto const& row = listed->front();
  CHECK(row.run_id_ == "root");
  CHECK(row.writer_run_id_ == "writer");
  CHECK(row.sha256_ == put->sha256_);
  CHECK(row.recorded_at_ms_ > 0);
  CHECK(row.content_.prompt_ == "Add two files.");
  CHECK(row.content_.spec_path_ == "docs/spec.md");
  CHECK(row.content_.branch_ == "feat/chain");
  CHECK(row.content_.shape_name_ == "baseline");
  CHECK(row.content_.max_rounds_ == 2);
  CHECK(row.content_.fix_rounds_ == 1);
  CHECK(row.content_.attempt_budget_ == 4096);
  CHECK(row.content_.budget_micro_usd_ == 2'500'000);
  CHECK(row.content_.max_call_micro_usd_ == 500'000);
  CHECK(row.content_.lenses_ == std::vector<std::string>{"correctness", "risk"});
  CHECK(row.content_.block_on_major_);

  SECTION("the same request again changes nothing, and another is a conflict") {
    auto again = store::put_delivery_request(*db, "root", "writer", sample_request());
    REQUIRE(again.has_value());
    CHECK_FALSE(again->created_);
    auto other = store::put_delivery_request(*db, "root", "writer", sample_request("Another task."));
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from delivery_requests") == 1);
    CHECK(scalar(*db, "select recorded_at_ms from delivery_requests") == row.recorded_at_ms_);
  }
  SECTION("two writers under one root do not collide") {
    REQUIRE(store::put_delivery_request(*db, "root", "other-writer", sample_request("Second.")).value().created_);
    auto all = store::list_delivery_requests(*db, "root", std::nullopt);
    REQUIRE(all.has_value());
    CHECK(all->size() == 2);
    auto mine = store::list_delivery_requests(*db, "root", std::string_view{"other-writer"});
    REQUIRE(mine.has_value());
    REQUIRE(mine->size() == 1);
    CHECK(mine->front().content_.prompt_ == "Second.");
  }
  SECTION("a request is a record of its own and refers to no run of the engine") {
    CHECK(scalar(*db, "select count(*) from pragma_foreign_key_list('delivery_requests')") == 0);
  }
}

TEST_CASE("a delivery request that breaks the bounds is refused and writes nothing", "[store][delivery][request]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const refused = [&](auto&& change) {
    auto value = sample_request();
    change(value);
    auto result = store::put_delivery_request(*db, "root", "writer", value);
    return !result.has_value() && result.error().code() == store::error_code::invalid_input;
  };
  CHECK(refused([](auto& v) { v.prompt_ = ""; }));
  CHECK(refused([](auto& v) { v.prompt_ = std::string(store::max_request_prompt_bytes + 1, 'p'); }));
  CHECK(refused([](auto& v) { v.prompt_ = "bad \x01 byte"; }));
  CHECK(refused([](auto& v) { v.spec_path_ = ""; }));
  CHECK(refused([](auto& v) { v.spec_path_ = std::string(store::max_request_path_bytes + 1, 's'); }));
  CHECK(refused([](auto& v) { v.branch_ = ""; }));
  CHECK(refused([](auto& v) { v.shape_name_ = "two\nlines"; }));
  CHECK(refused([](auto& v) { v.shape_name_ = std::string(store::max_request_shape_bytes + 1, 'n'); }));
  CHECK(refused([](auto& v) { v.max_rounds_ = 0; }));
  CHECK(refused([](auto& v) { v.max_rounds_ = 6; }));
  CHECK(refused([](auto& v) { v.fix_rounds_ = -1; }));
  CHECK(refused([](auto& v) { v.fix_rounds_ = 4; }));
  CHECK(refused([](auto& v) { v.attempt_budget_ = 0; }));
  CHECK(refused([](auto& v) { v.attempt_budget_ = 4097; }));
  CHECK(refused([](auto& v) { v.budget_micro_usd_ = 0; }));
  CHECK(refused([](auto& v) { v.budget_micro_usd_ = store::max_request_budget_micro_usd + 1; }));
  CHECK(refused([](auto& v) { v.max_call_micro_usd_ = 0; }));
  CHECK(refused([](auto& v) { v.max_call_micro_usd_ = store::max_request_call_micro_usd + 1; }));
  CHECK(refused([](auto& v) { v.lenses_ = {}; }));
  CHECK(refused([](auto& v) { v.lenses_ = {"a", "b", "c", "d"}; }));
  CHECK(refused([](auto& v) { v.lenses_ = {""}; }));
  CHECK(scalar(*db, "select count(*) from delivery_requests") == 0);

  // The edges are accepted: the fullest prompt, the loosest limits.
  auto edge                = sample_request();
  edge.prompt_             = std::string(store::max_request_prompt_bytes, 'p');
  edge.max_rounds_         = 5;
  edge.fix_rounds_         = 0;
  edge.budget_micro_usd_   = store::max_request_budget_micro_usd;
  edge.max_call_micro_usd_ = store::max_request_call_micro_usd;
  edge.lenses_             = {"correctness"};
  CHECK(store::put_delivery_request(*db, "root", "writer", edge).has_value());
  CHECK_FALSE(store::put_delivery_request(*db, "", "writer", edge).has_value());
  CHECK_FALSE(store::put_delivery_request(*db, "root", "", edge).has_value());
}

TEST_CASE("a review is recorded with its findings in order and read back", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto put = store::put_review(*db, "root", "writer", 2, sample_review());
  REQUIRE(put.has_value());
  CHECK(put->created_);
  CHECK(scalar(*db, "select count(*) from reviews") == 1);
  CHECK(scalar(*db, "select count(*) from review_findings") == 2);

  auto listed = store::list_reviews(*db, "root", std::nullopt, std::nullopt);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  auto const& row = listed->front();
  CHECK(row.round_ == 2);
  CHECK(row.sha256_ == put->sha256_);
  CHECK(row.content_.actor_ == "centurion-delivery-review@1");
  CHECK(row.content_.summary_ == "Two findings.");
  CHECK(row.content_.lenses_ == std::vector<std::string>{"correctness", "risk"});
  CHECK(row.content_.truncated_);
  CHECK(row.content_.files_changed_ == std::optional<std::int64_t>{3});
  REQUIRE(row.content_.findings_.size() == 2);
  CHECK(row.content_.findings_[0].title_ == "The file is wrong");
  CHECK(row.content_.findings_[0].detail_ == "Line one.\nLine two.");
  CHECK(row.content_.findings_[0].path_ == std::optional<std::string>{"src/a.cpp"});
  CHECK(row.content_.findings_[0].line_ == std::optional<std::int64_t>{12});
  CHECK(row.content_.findings_[0].lens_ == std::optional<std::string>{"correctness"});
  CHECK(row.content_.findings_[1].title_ == "Naming");
  CHECK_FALSE(row.content_.findings_[1].path_.has_value());
  CHECK_FALSE(row.content_.findings_[1].line_.has_value());
  CHECK_FALSE(row.content_.findings_[1].lens_.has_value());

  SECTION("the same review again changes nothing, and another is a conflict that leaves the rows") {
    CHECK_FALSE(store::put_review(*db, "root", "writer", 2, sample_review()).value().created_);
    auto other = store::put_review(*db, "root", "writer", 2, sample_review("Other summary."));
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from review_findings") == 2);
  }
  SECTION("a key is the root, the writer and the round, and a review may have no files count") {
    auto synthesized           = sample_review("No review: a step failed after its fix passes.");
    synthesized.files_changed_ = std::nullopt;
    synthesized.lenses_        = {};
    synthesized.findings_      = {};
    REQUIRE(store::put_review(*db, "root", "writer", 1, synthesized).value().created_);
    REQUIRE(store::put_review(*db, "root", "other-writer", 2, sample_review()).value().created_);
    CHECK(scalar(*db, "select count(*) from review_findings") == 4);
    auto all = store::list_reviews(*db, "root", std::nullopt, std::nullopt);
    REQUIRE(all.has_value());
    REQUIRE(all->size() == 3);
    CHECK(all->front().round_ == 1);
    CHECK_FALSE(all->front().content_.files_changed_.has_value());
    CHECK(all->front().content_.findings_.empty());
    auto second = store::list_reviews(*db, "root", std::string_view{"writer"}, 2);
    REQUIRE(second.has_value());
    REQUIRE(second->size() == 1);
    CHECK(second->front().writer_run_id_ == "writer");
    auto nobody = store::list_reviews(*db, "root", std::string_view{"nobody"}, std::nullopt);
    REQUIRE(nobody.has_value());
    CHECK(nobody->empty());
  }
  SECTION("deleting a review removes its findings") {
    run(*db, "delete from reviews");
    CHECK(scalar(*db, "select count(*) from review_findings") == 0);
  }
}

TEST_CASE("a review that breaks the bounds is refused and writes nothing", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const refused = [&](auto&& change, std::int64_t round = 1) {
    auto value = sample_review();
    change(value);
    auto result = store::put_review(*db, "root", "writer", round, value);
    return !result.has_value() && result.error().code() == store::error_code::invalid_input;
  };
  CHECK(refused([](auto& v) { v.actor_ = "x"; }));
  CHECK(refused([](auto& v) { v.summary_ = ""; }));
  CHECK(refused([](auto& v) { v.lenses_ = {"a", "b", "c", "d"}; }));
  CHECK(refused([](auto& v) { v.files_changed_ = -1; }));
  CHECK(refused([](auto& v) { v.findings_.assign(store::max_findings + 1, sample_finding()); }));
  CHECK(refused([](auto& v) { v.findings_[0].severity_ = "fatal"; }));
  CHECK(refused([](auto& v) { v.findings_[0].scope_ = "elsewhere"; }));
  CHECK(refused([](auto& v) { v.findings_[0].title_ = "two\nlines"; }));
  CHECK(refused([](auto& v) { v.findings_[0].detail_ = std::string(2001, 'd'); }));
  CHECK(refused([](auto& v) { v.findings_[0].line_ = 0; }));
  CHECK(refused([](auto& v) { v.findings_[0].path_ = std::string(257, 'p'); }));
  CHECK(refused([](auto&) {}, 0));
  CHECK(refused([](auto&) {}, store::max_round + 1));
  CHECK(scalar(*db, "select count(*) from reviews") == 0);
  CHECK(scalar(*db, "select count(*) from review_findings") == 0);

  // A full list of findings is accepted.
  auto full      = sample_review();
  full.findings_ = std::vector<store::review_finding>(store::max_findings, sample_finding());
  CHECK(store::put_review(*db, "root", "writer", store::max_round, full).has_value());
  CHECK(scalar(*db, "select count(*) from review_findings") == static_cast<std::int64_t>(store::max_findings));
}

TEST_CASE("a decision keeps every acceptance check and step outcome, and the findings sent back", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());

  auto put = store::put_decision(*db, "root", "writer", 1, sample_decision());
  REQUIRE(put.has_value());
  CHECK(put->created_);
  auto listed = store::list_decisions(*db, "root", std::nullopt, std::nullopt);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  auto const& row = listed->front();
  CHECK(row.round_ == 1);
  CHECK(row.sha256_ == put->sha256_);
  CHECK(row.content_.action_ == "rework_build");
  CHECK(row.content_.reason_ == "an acceptance check failed: files-exist");
  CHECK(row.content_.blocking_ == 1);
  REQUIRE(row.content_.acceptance_.size() == 2);
  CHECK(row.content_.acceptance_[0].name_ == "build");
  CHECK(row.content_.acceptance_[0].passed_);
  CHECK(row.content_.acceptance_[1].name_ == "files-exist");
  CHECK_FALSE(row.content_.acceptance_[1].passed_);
  REQUIRE(row.content_.steps_.size() == 2);
  CHECK(row.content_.steps_[0].commit_ == std::optional<std::string>{std::string(40, 'd')});
  CHECK_FALSE(row.content_.steps_[0].failure_.has_value());
  CHECK_FALSE(row.content_.steps_[1].passed_);
  CHECK_FALSE(row.content_.steps_[1].commit_.has_value());
  CHECK(row.content_.steps_[1].failure_ == std::optional<std::string>{"checks_failed"});
  REQUIRE(row.content_.rework_.has_value());
  CHECK(row.content_.rework_->summary_ == "two checks failed");
  REQUIRE(row.content_.rework_->findings_.size() == 1);
  CHECK(row.content_.rework_->findings_[0].title_ == "The file is wrong");

  SECTION("the same decision again changes nothing, and another is a conflict") {
    CHECK_FALSE(store::put_decision(*db, "root", "writer", 1, sample_decision()).value().created_);
    auto other = store::put_decision(*db, "root", "writer", 1, sample_decision("rework_plan"));
    REQUIRE_FALSE(other.has_value());
    CHECK(other.error().code() == store::error_code::record_conflict);
    CHECK(scalar(*db, "select count(*) from decisions") == 1);
  }
  SECTION("an escalation before the decide stage is a decision with nothing sent back") {
    auto escalation        = sample_decision("escalate");
    escalation.blocking_   = 0;
    escalation.acceptance_ = {};
    escalation.steps_      = {};
    REQUIRE(store::put_decision(*db, "root", "writer", 2, escalation).value().created_);
    REQUIRE(store::put_decision(*db, "root", "other-writer", 2, escalation).value().created_);
    CHECK(scalar(*db, "select count(*) from decisions where rework_json is null") == 2);
    auto second = store::list_decisions(*db, "root", std::string_view{"writer"}, 2);
    REQUIRE(second.has_value());
    REQUIRE(second->size() == 1);
    CHECK(second->front().content_.action_ == "escalate");
    CHECK(second->front().content_.acceptance_.empty());
    CHECK_FALSE(second->front().content_.rework_.has_value());
  }
}

TEST_CASE("a decision that breaks the bounds is refused and writes nothing", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto const refused = [&](auto&& change) {
    auto value = sample_decision();
    change(value);
    auto result = store::put_decision(*db, "root", "writer", 1, value);
    return !result.has_value() && result.error().code() == store::error_code::invalid_input;
  };
  CHECK(refused([](auto& v) { v.action_ = "retry"; }));
  CHECK(refused([](auto& v) { v.reason_ = ""; }));
  CHECK(refused([](auto& v) { v.reason_ = std::string(store::max_delivery_reason_bytes + 1, 'r'); }));
  CHECK(refused([](auto& v) { v.blocking_ = -1; }));
  CHECK(refused([](auto& v) { v.blocking_ = 65; }));
  CHECK(refused([](auto& v) { v.acceptance_.assign(store::max_acceptance_checks + 1, store::check_outcome{"c", true}); }));
  CHECK(refused([](auto& v) { v.acceptance_[0].name_ = ""; }));
  CHECK(refused([](auto& v) {
    v.steps_.assign(store::max_decision_steps + 1, store::step_outcome{"s", false, std::nullopt, std::nullopt});
  }));
  CHECK(refused([](auto& v) { v.steps_[0].id_ = ""; }));
  CHECK(refused([](auto& v) { v.steps_[0].commit_ = std::string(65, 'c'); }));
  CHECK(refused([](auto& v) { v.rework_->findings_.clear(); }));
  CHECK(refused([](auto& v) { v.rework_->summary_ = ""; }));
  CHECK(refused([](auto& v) { v.rework_->findings_[0].severity_ = "fatal"; }));
  CHECK(scalar(*db, "select count(*) from decisions") == 0);
  // A round outside 1 to 99 is refused too.
  CHECK_FALSE(store::put_decision(*db, "root", "writer", 0, sample_decision()).has_value());
  CHECK_FALSE(store::put_decision(*db, "root", "writer", store::max_round + 1, sample_decision()).has_value());
}

TEST_CASE("the writers of the delivery records are listed in the order they first wrote", "[store][delivery]") {
  directory const dir;
  auto            db = store::open_writer(dir.path(), identity);
  REQUIRE(db.has_value());
  auto none = store::list_delivery_writers(*db, "root");
  REQUIRE(none.has_value());
  CHECK(none->empty());
  REQUIRE(store::put_decision(*db, "root", "w-b", 1, sample_decision("done")).has_value());
  REQUIRE(store::put_pull_request(*db, "root", "w-a", sample_pull_request()).has_value());
  REQUIRE(store::put_delivery_request(*db, "root", "w-d", sample_request()).has_value());
  run(*db, "update decisions set recorded_at_ms = 1");
  run(*db, "update pull_requests set recorded_at_ms = 2");
  run(*db, "update delivery_requests set recorded_at_ms = 3");
  REQUIRE(store::put_review(*db, "root", "w-b", 1, sample_review()).has_value());
  REQUIRE(store::put_review(*db, "other", "w-c", 1, sample_review()).has_value());
  auto writers = store::list_delivery_writers(*db, "root");
  REQUIRE(writers.has_value());
  CHECK(*writers == std::vector<std::string>{"w-b", "w-a", "w-d"});
}

TEST_CASE("a store without the delivery tables has no delivery records", "[store][delivery]") {
  directory const dir;
  {
    auto db = raw_open(dir.path());
  }
  auto reader = store::open_reader(dir.path(), identity);
  REQUIRE(reader.has_value());
  REQUIRE(reader->has_value());
  auto& connection = (*reader)->connection_;
  CHECK(store::list_delivery_requests(connection, "root", std::nullopt).value().empty());
  CHECK(store::list_pull_requests(connection, "root", std::nullopt).value().empty());
  CHECK(store::list_reviews(connection, "root", std::nullopt, std::nullopt).value().empty());
  CHECK(store::list_decisions(connection, "root", std::nullopt, std::nullopt).value().empty());
  CHECK(store::list_delivery_writers(connection, "root").value().empty());
}

TEST_CASE("the canonical forms of the delivery records are fixed", "[store][delivery]") {
  auto request  = sample_pull_request();
  request.head_ = std::nullopt;
  CHECK(
      store::canonical(request) ==
      R"({"verdict":"done","reason":"every acceptance check passed and no finding blocks","title":"Add two files","body":"## Summary\nAdd two files.\n\n## Files changed\n- one.txt\n","branch":"feat/chain"})");
  CHECK(
      store::canonical(sample_request()) ==
      R"({"prompt":"Add two files.","spec_path":"docs/spec.md","branch":"feat/chain","shape_name":"baseline","max_rounds":2,"fix_rounds":1,"attempt_budget":4096,"budget_micro_usd":2500000,"max_call_micro_usd":500000,"lenses":["correctness","risk"],"block_on_major":true})");
  CHECK(store::digest(sample_request("a")) != store::digest(sample_request("b")));
  CHECK(store::digest(sample_pull_request("a")) != store::digest(sample_pull_request("b")));
  CHECK(
      store::canonical(sample_decision("done")) ==
      R"({"action":"done","reason":"an acceptance check failed: files-exist","blocking":1,"acceptance":[{"name":"build","passed":true},{"name":"files-exist","passed":false}],"steps":[{"id":"one","passed":true,"commit":")" +
          std::string(40, 'd') + R"("},{"id":"two","passed":false,"failure":"checks_failed"}]})");
  CHECK(store::digest(sample_review("a")) != store::digest(sample_review("b")));
  CHECK(store::digest(sample_decision("rework_build")) != store::digest(sample_decision("rework_plan")));
}
