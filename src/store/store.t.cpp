// Centurion's store: its location, its migration series under `_centurion_migrations`, and the plan record (ADR-0093).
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
  auto            db = store::open_writer(dir.path());
  REQUIRE(db.has_value());
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == 1);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('plans', 'plan_steps')") == 2);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name like '%engine%' or name like '_sqlx%'") == 0);
  CHECK(scalar(*db, "select count(*) from pragma_database_list") == 1);
  CHECK(scalar(*db, "pragma foreign_keys") == 1);
  CHECK(scalar(*db, "pragma busy_timeout") == 5000);
}

TEST_CASE("migrating twice changes nothing", "[store][migrate]") {
  directory const dir;
  auto            db = store::open_writer(dir.path());
  REQUIRE(db.has_value());
  REQUIRE(store::migrate(*db).has_value());
  REQUIRE(store::migrate(*db).has_value());
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == 1);
  auto again = store::open_writer(dir.path());
  REQUIRE(again.has_value());
  CHECK(scalar(*again, "select count(*) from _centurion_migrations") == 1);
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
          // Writers and readers alike run the migrator; a reader of a file that exists but is empty races them too.
          auto opened = index % 2 == 0 ? store::open_writer(dir.path()).transform([](auto&&) { return true; })
                                       : store::open_reader(dir.path()).transform([](auto&&) { return true; });
          if (!opened) {
            failures.fetch_add(1);
          }
        });
      }
    }
    CHECK(failures.load() == 0);
    auto db = store::open_writer(dir.path());
    REQUIRE(db.has_value());
    CHECK(scalar(*db, "select count(*) from _centurion_migrations") == 1);
    CHECK(scalar(*db, "select count(*) from plans") == 0);
  }
}

TEST_CASE("reverting the migration and applying it again restores the tables", "[store][migrate]") {
  directory const dir;
  auto            db = store::open_writer(dir.path());
  REQUIRE(db.has_value());
  auto const scripts = owned_scripts();
  auto const set     = migrator_for(scripts);

  auto reverted = set.revert(*db);
  REQUIRE(reverted.has_value());
  CHECK(reverted->value_or(0) == 1);
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('plans', 'plan_steps')") == 0);
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == 0);

  REQUIRE(store::migrate(*db).has_value());
  CHECK(scalar(*db, "select count(*) from sqlite_master where name in ('plans', 'plan_steps')") == 2);
  CHECK(scalar(*db, "select count(*) from _centurion_migrations") == 1);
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
    auto db = store::open_writer(dir.path());
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::version_skew);
    CHECK(db.error().message().contains("newer centurion"));
  }
  SECTION("a reader refuses it") {
    auto db = store::open_reader(dir.path());
    REQUIRE_FALSE(db.has_value());
    CHECK(db.error().code() == store::error_code::version_skew);
  }
}

TEST_CASE("a store with a version this binary does not know is refused and left as it is", "[store][migrate]") {
  directory const dir;
  {
    auto scripts = owned_scripts();
    scripts.emplace_back("0002_later.up.sql", "create table later (a integer);");
    scripts.emplace_back("0002_later.down.sql", "drop table later;");
    auto db = raw_open(dir.path());
    REQUIRE(migrator_for(scripts).run(db).has_value());
  }
  auto opened = store::open_writer(dir.path());
  REQUIRE_FALSE(opened.has_value());
  CHECK(opened.error().code() == store::error_code::version_skew);

  auto db = raw_open(dir.path());
  CHECK(scalar(db, "select count(*) from _centurion_migrations") == 2);
  CHECK(scalar(db, "select count(*) from sqlite_master where name = 'later'") == 1);
}

TEST_CASE("a plan revision is recorded and read back", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path());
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
  auto            db = store::open_writer(dir.path());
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
  auto            db = store::open_writer(dir.path());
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
  auto other = store::open_writer(dir.path());
  REQUIRE(other.has_value());
  REQUIRE(store::put_plan(*other, "run", "writer-3", 1, sample_plan()).has_value());
  CHECK(scalar(*other, "select count(*) from plan_steps") == 2);
}

TEST_CASE("different content under the same key is a conflict and changes nothing", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path());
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
  auto            db = store::open_writer(dir.path());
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
  auto            db = store::open_writer(dir.path());
  REQUIRE(db.has_value());
  CHECK(store::put_plan(*db, "", "w", 1, sample_plan()).error().code() == store::error_code::invalid_input);
  CHECK(store::put_plan(*db, "r", "", 1, sample_plan()).error().code() == store::error_code::invalid_input);
  CHECK(store::put_plan(*db, std::string(129, 'r'), "w", 1, sample_plan()).error().code() == store::error_code::invalid_input);
  CHECK(store::put_plan(*db, "r", "w", 0, sample_plan()).error().code() == store::error_code::invalid_input);
  CHECK(store::put_plan(*db, std::string(128, 'r'), "w", 1, sample_plan()).has_value());
}

TEST_CASE("deleting a plan removes its steps", "[store][plan]") {
  directory const dir;
  auto            db = store::open_writer(dir.path());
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
  auto            db = store::open_reader(dir.path());
  REQUIRE(db.has_value());
  CHECK_FALSE(db->has_value());
  CHECK_FALSE(fs::exists(dir.path()));
}

TEST_CASE("a reader of an existing file that is not yet migrated migrates it", "[store][open]") {
  directory const dir;
  {
    auto db = raw_open(dir.path());
    run(db, "create table unrelated (a integer)");
  }
  auto db = store::open_reader(dir.path());
  REQUIRE(db.has_value());
  REQUIRE(db->has_value());
  CHECK(scalar(**db, "select count(*) from _centurion_migrations") == 1);
  auto plan = store::get_plan(**db, "run", std::nullopt);
  REQUIRE(plan.has_value());
  CHECK_FALSE(plan->has_value());
}

TEST_CASE("a reader reads a recorded plan while another connection holds a write transaction", "[store][open]") {
  directory const dir;
  auto            writer = store::open_writer(dir.path());
  REQUIRE(writer.has_value());
  REQUIRE(store::put_plan(*writer, "run", "run", 1, sample_plan()).has_value());
  run(*writer, "begin immediate");

  auto reader = store::open_reader(dir.path());
  REQUIRE(reader.has_value());
  REQUIRE(reader->has_value());
  auto plan = store::get_plan(**reader, "run", std::nullopt);
  REQUIRE(plan.has_value());
  CHECK(plan->has_value());
  run(*writer, "rollback");
}

TEST_CASE("the store, its write-ahead log and shared memory are private to the owner", "[store][open]") {
  directory const dir;
  auto            db = store::open_writer(dir.path());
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
  auto db = store::open_writer(dir.path());
  REQUIRE(db.has_value());
  CHECK(mode_of(dir.path()) == 0640U);
}

TEST_CASE("a writer that cannot create the file says the store is unavailable", "[store][open]") {
  directory const dir;
  auto            db = store::open_writer(dir.path("missing-directory/store.db"));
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
