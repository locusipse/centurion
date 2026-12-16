// `centurion plan show` (ADR-0093 section 7): it reads a plan revision from Centurion's store alone, in text and as the
// `centurion.plan.v1` JSON, and says what is missing without touching the engine's database.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.commands;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store.sqlite;
import centurion.host;
import centurion.store;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;
namespace sqlite = centurion::engine::store::sqlite;
namespace store  = centurion::store;

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

/// Sets or clears an environment variable for one test and restores what was there.
class environment {
  std::string                _name;
  std::optional<std::string> _previous;

public:
  environment(std::string name, std::optional<std::string> value) : _name(std::move(name)) {
    if (auto const* current = std::getenv(_name.c_str())) {
      _previous = current;
    }
    set(value);
  }
  environment(environment const&)                    = delete;
  auto operator=(environment const&) -> environment& = delete;
  ~environment() {
    set(_previous);
  }

private:
  void set(std::optional<std::string> const& value) const {
    if (value) {
      ::setenv(_name.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
};

/// A directory with the command tree over an engine database in it that is never created: `plan show` must not need it.
class bench {
  fs::path                                     _root;
  environment                                  _no_store{"CENTURION_STORE", std::nullopt};
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;

public:
  bench() {
    auto pattern = (fs::temp_directory_path() / "cd-plan-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root     = fs::canonical(pattern);
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    _options  = centurion::host::runtime_options(_root / "centurion.db", _registry);
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto engine_database() const -> fs::path {
    return _root / "centurion.db";
  }
  [[nodiscard]] auto store_path() const -> fs::path {
    return _root / "centurion-store.db";
  }

  [[nodiscard]] auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", engine_database().string()});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto application = app::make_application(_options, centurion::engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }
};

auto sample_plan(std::string_view summary = "Add the feature in two steps.") -> store::plan {
  return store::plan{.summary_ = std::string{summary},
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

/// Records @p value as revision @p revision of @p run in the bench's store.
void record(bench const& space, std::string_view run, std::int64_t revision, store::plan const& value) {
  auto opened = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
  REQUIRE(opened.has_value());
  auto put = store::put_plan(*opened, run, "writer-run", revision, value);
  INFO((put ? "" : std::string{put.error().message()}));
  REQUIRE(put.has_value());
}

auto parse(std::string const& text) -> json::document {
  INFO(text);
  auto parsed = json::document::parse(text);
  REQUIRE(parsed.has_value());
  return std::move(*parsed);
}

auto string_at(json::document const& document, std::string_view pointer) -> std::string {
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::string>(); });
  REQUIRE(found.has_value());
  return *found;
}

auto number_at(json::document const& document, std::string_view pointer) -> std::int64_t {
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::int64_t>(); });
  REQUIRE(found.has_value());
  return *found;
}

} // namespace

TEST_CASE("plan show prints a recorded plan, and the latest revision by default", "[plan][cli]") {
  auto const space = bench{};
  record(space, "run-1", 1, sample_plan("The first plan."));
  record(space, "run-1", 2, sample_plan("The second plan."));

  auto const latest = space.cli({"plan", "show", "run-1"});
  INFO(latest.err_);
  REQUIRE(latest.code_ == 0);
  CHECK(latest.out_.starts_with("Plan revision 2 of run run-1, recorded "));
  CHECK(latest.out_.contains("by run writer-run"));
  CHECK(latest.out_.contains("The second plan."));
  CHECK(latest.out_.contains("1. first  Write the failing test"));
  CHECK(latest.out_.contains("   commit: test: the feature"));
  CHECK(latest.out_.contains("   paths: src/a.cpp, src/a.t.cpp"));
  CHECK(latest.out_.contains("   check unit: make test"));
  CHECK(latest.out_.contains("   Add a test.\n   It must fail.\n"));
  CHECK(latest.out_.contains("2. second  Make it pass"));
  CHECK(latest.err_.empty());

  auto const first = space.cli({"plan", "show", "run-1", "--revision", "1"});
  REQUIRE(first.code_ == 0);
  CHECK(first.out_.starts_with("Plan revision 1 of run run-1"));
  CHECK(first.out_.contains("The first plan."));
  CHECK_FALSE(first.out_.contains("The second plan."));
}

TEST_CASE("plan show --json is the centurion.plan.v1 contract", "[plan][cli]") {
  auto const space = bench{};
  record(space, "run-1", 1, sample_plan());
  auto const expected = store::digest(sample_plan());

  auto const shown = space.cli({"--json", "plan", "show", "run-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  REQUIRE(shown.out_.ends_with("\n"));
  auto const document = parse(shown.out_);
  CHECK(string_at(document, "/format") == "centurion.plan.v1");
  CHECK(string_at(document, "/run_id") == "run-1");
  CHECK(number_at(document, "/revision") == 1);
  CHECK(string_at(document, "/writer_run_id") == "writer-run");
  CHECK(string_at(document, "/summary") == "Add the feature in two steps.");
  CHECK(string_at(document, "/sha256") == expected);
  CHECK(number_at(document, "/recorded_at_ms") > 0);
  CHECK(string_at(document, "/steps/0/id") == "first");
  CHECK(string_at(document, "/steps/0/title") == "Write the failing test");
  CHECK(string_at(document, "/steps/0/commit") == "test: the feature");
  CHECK(string_at(document, "/steps/0/paths/1") == "src/a.t.cpp");
  CHECK(string_at(document, "/steps/0/checks/0/name") == "unit");
  CHECK(string_at(document, "/steps/0/checks/0/argv/1") == "test");
  CHECK(string_at(document, "/steps/0/instructions") == "Add a test.\nIt must fail.");
  CHECK(string_at(document, "/steps/1/id") == "second");
  CHECK(document.root().at_pointer("/steps/1/paths/0").has_value() == false);
  CHECK(document.root().at_pointer("/steps/2").has_value() == false);
  // The keys are the contract: nothing else is added to the object.
  CHECK(shown.out_.starts_with(R"({"format":"centurion.plan.v1","run_id":"run-1","revision":1,"writer_run_id":"writer-run",)"));
}

TEST_CASE("plan show says what is missing", "[plan][cli]") {
  auto const space = bench{};

  SECTION("no store file means no plan recorded") {
    auto const shown = space.cli({"plan", "show", "run-1"});
    CHECK(shown.code_ == 1);
    CHECK(shown.err_ == "error: no plan recorded for run-1\n");
    CHECK(shown.out_.empty());
    CHECK_FALSE(fs::exists(space.store_path()));
    CHECK_FALSE(fs::exists(space.engine_database()));
  }
  SECTION("an unknown run, and a revision that is not there") {
    record(space, "run-1", 1, sample_plan());
    auto const other = space.cli({"plan", "show", "run-2"});
    CHECK(other.code_ == 1);
    CHECK(other.err_ == "error: no plan recorded for run-2\n");
    auto const revision = space.cli({"plan", "show", "run-1", "--revision", "2"});
    CHECK(revision.code_ == 1);
    CHECK(revision.err_ == "error: no plan recorded for run-1 at revision 2\n");
  }
  SECTION("an existing file that is not yet migrated holds no plan") {
    {
      auto opened = store::database::open(sqlite::options{.path_ = space.store_path()});
      REQUIRE(opened.has_value());
    }
    auto const shown = space.cli({"plan", "show", "run-1"});
    CHECK(shown.code_ == 1);
    CHECK(shown.err_ == "error: no plan recorded for run-1\n");
  }
  SECTION("a revision must be a whole number from 1") {
    // Zero is refused by the command; a value that is no unsigned integer is a parse error before the command runs.
    auto const zero = space.cli({"plan", "show", "run-1", "--revision", "0"});
    CHECK(zero.code_ == 2);
    CHECK(zero.err_ == "error: --revision is a whole number from 1\n");
    for (auto const* bad : {"-1", "x", "1.5", ""}) {
      auto const shown = space.cli({"plan", "show", "run-1", "--revision", bad});
      INFO(bad);
      CHECK(shown.code_ == 2);
      CHECK(shown.err_ == "error: invalid value for '--revision'\n");
      CHECK(shown.out_.empty());
    }
    // A leading zero is a number like any other now: revision 1, which this run has no plan at.
    auto const padded = space.cli({"plan", "show", "run-1", "--revision", "01"});
    CHECK(padded.code_ == 1);
    CHECK(padded.err_ == "error: no plan recorded for run-1 at revision 1\n");
  }
}

TEST_CASE("plan show locates the store from the database and CENTURION_STORE", "[plan][cli]") {
  auto const space = bench{};

  SECTION("an in-memory database has no store") {
    auto words    = std::vector<std::string>{"centurion", "--database", ":memory:", "plan", "show", "run-1"};
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto options     = centurion::host::runtime_options(":memory:", {});
    auto application = app::make_application(options, centurion::engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    CHECK(code == 1);
    CHECK(err.str().starts_with("error: no store configured"));
  }
  SECTION("CENTURION_STORE names the file") {
    auto const elsewhere = fs::path{space.engine_database().parent_path() / "elsewhere.db"};
    {
      auto opened = store::open_writer(elsewhere, store::identity_of(space.engine_database()));
      REQUIRE(opened.has_value());
      REQUIRE(store::put_plan(*opened, "run-1", "w", 1, sample_plan()).has_value());
    }
    CHECK(space.cli({"plan", "show", "run-1"}).code_ == 1);
    auto const set   = environment{"CENTURION_STORE", elsewhere.string()};
    auto const shown = space.cli({"plan", "show", "run-1"});
    INFO(shown.err_);
    CHECK(shown.code_ == 0);
  }
}

TEST_CASE("plan show escapes control characters", "[plan][cli]") {
  auto const space = bench{};
  auto       value = sample_plan("Summary");
  // The store refuses control characters in a plan, so a hostile row is written under the store's feet.
  record(space, "run-1", 1, value);
  {
    auto opened = store::database::open(sqlite::options{.path_ = space.store_path()});
    REQUIRE(opened.has_value());
    REQUIRE(sqlite::execute_sql(opened->native_handle(),
                                "update plan_steps set title = 'bad' || char(27) || '[31m red' where position = 1", "test")
                .has_value());
    REQUIRE(
        sqlite::execute_sql(opened->native_handle(), "update plans set summary = 'one' || char(7) || 'two'", "test").has_value());
  }
  auto const shown = space.cli({"plan", "show", "run-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  CHECK(shown.out_.find('\x1b') == std::string::npos);
  CHECK(shown.out_.find('\a') == std::string::npos);
  CHECK(shown.out_.contains(R"(bad\u{1b}[31m red)"));
  CHECK(shown.out_.contains(R"(one\u{7}two)"));
}

TEST_CASE("plan show reads while another connection holds a write transaction", "[plan][cli]") {
  auto const space = bench{};
  record(space, "run-1", 1, sample_plan());
  auto writer = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
  REQUIRE(writer.has_value());
  REQUIRE(sqlite::execute_sql(writer->native_handle(), "begin immediate", "test").has_value());
  auto const insert = std::format("insert into plans (run_id, revision, writer_run_id, summary, step_count, plan_sha256, "
                                  "recorded_at_ms) values ('run-1', 2, 'w', 'Uncommitted', 1, '{}', 1)",
                                  std::string(64, 'a'));
  REQUIRE(sqlite::execute_sql(writer->native_handle(), insert, "test").has_value());
  auto const shown = space.cli({"plan", "show", "run-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  // The reader sees the last commit, not the open transaction.
  CHECK(shown.out_.starts_with("Plan revision 1 of run run-1"));
  REQUIRE(sqlite::execute_sql(writer->native_handle(), "rollback", "test").has_value());
}

TEST_CASE("plan show reads an older store as it is and never migrates it", "[plan][cli]") {
  auto const space = bench{};
  {
    std::vector<sqlite::migration_file> files;
    for (auto const& entry : store::migration_files()) {
      if (entry.name_.starts_with("0001_")) {
        files.push_back(entry);
      }
    }
    auto set = sqlite::migrator::from_files(files, "test", std::string{store::migrations_table});
    REQUIRE(set.has_value());
    auto opened = store::database::open(sqlite::options{.path_ = space.store_path()});
    REQUIRE(opened.has_value());
    REQUIRE(set->run(*opened).has_value());
    REQUIRE(
        sqlite::execute_sql(opened->native_handle(),
                            std::format("insert into plans (run_id, revision, writer_run_id, summary, step_count, plan_sha256, "
                                        "recorded_at_ms) values ('run-1', 1, 'w', 'Old plan', 1, '{}', 1)",
                                        std::string(64, 'a')),
                            "test")
            .has_value());
    REQUIRE(sqlite::execute_sql(opened->native_handle(),
                                "insert into plan_steps (run_id, revision, position, step_id, title, commit_message, paths_json, "
                                "checks_json, instructions) values ('run-1', 1, 1, 's', 't', 'c', '[]', '[]', 'i')",
                                "test")
                .has_value());
  }
  auto const shown = space.cli({"plan", "show", "run-1"});
  INFO(shown.err_);
  CHECK(shown.code_ == 0);
  CHECK(shown.out_.contains("Old plan"));
  auto opened = store::database::open(sqlite::options{.path_ = space.store_path()});
  REQUIRE(opened.has_value());
  auto query = sqlite::statement{};
  REQUIRE(query.prepare(opened->native_handle(), "select count(*) from sqlite_master where name = 'store_identity'").has_value());
  REQUIRE(sqlite3_step(query.get()) == SQLITE_ROW);
  CHECK(sqlite3_column_int64(query.get(), 0) == 0);
}

TEST_CASE("plan show warns, and still reads, when the store belongs to another engine database", "[plan][cli]") {
  auto const space = bench{};
  {
    auto opened = store::open_writer(space.store_path(), "/somewhere/else/centurion.db");
    REQUIRE(opened.has_value());
    REQUIRE(store::put_plan(*opened, "run-1", "w", 1, sample_plan()).has_value());
  }
  auto const shown = space.cli({"plan", "show", "run-1"});
  CHECK(shown.code_ == 0);
  CHECK(shown.err_.contains("warning:"));
  CHECK(shown.err_.contains("/somewhere/else/centurion.db"));
  CHECK(shown.out_.contains("Plan revision 1 of run run-1"));
}

TEST_CASE("plan show refuses a store written by a newer Centurion", "[plan][cli]") {
  auto const space = bench{};
  record(space, "run-1", 1, sample_plan());
  {
    // A later Centurion applied a migration this binary does not have.
    auto scripts = std::vector<std::pair<std::string, std::string>>{};
    for (auto const& file : store::migration_files()) {
      scripts.emplace_back(std::string{file.name_}, std::string{file.sql_});
    }
    scripts.emplace_back("0016_later.up.sql", "create table later (a integer);");
    scripts.emplace_back("0016_later.down.sql", "drop table later;");
    auto files = std::vector<sqlite::migration_file>{};
    for (auto const& [name, sql] : scripts) {
      files.push_back({.name_ = name, .sql_ = sql});
    }
    auto migrator = sqlite::migrator::from_files(files, "test", std::string{store::migrations_table});
    REQUIRE(migrator.has_value());
    auto opened = store::database::open(sqlite::options{.path_ = space.store_path()});
    REQUIRE(opened.has_value());
    REQUIRE(migrator->run(*opened).has_value());
  }
  auto const shown = space.cli({"plan", "show", "run-1"});
  CHECK(shown.code_ == 2);
  CHECK(shown.err_.contains("newer centurion"));
  CHECK(shown.out_.empty());
}
