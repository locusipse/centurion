// `centurion workspace history` (ADR-0095 section 3): it reads the snapshots recorded in Centurion's store, in text and as the
// `centurion.workspace.v1` JSON, and says what is missing without creating or touching the engine's database.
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

/// A directory with the command tree over an engine database in it that is never created: `workspace history` must not need it.
class bench {
  fs::path                                     _root;
  environment                                  _no_store{"CENTURION_STORE", std::nullopt};
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;

public:
  bench() {
    auto pattern = (fs::temp_directory_path() / "cd-workspace-XXXXXX").string();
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

auto sample(std::string_view label = "after the build") -> store::workspace_snapshot {
  return store::workspace_snapshot{
      .label_       = std::string{label},
      .base_commit_ = std::string(40, 'a'),
      .head_        = std::string(40, 'b'),
      .files_       = {store::snapshot_file{.path_ = "NOTES.md", .status_ = 'M', .added_ = 2, .removed_ = 1},
                       store::snapshot_file{.path_ = "src/new.cpp", .status_ = '?', .added_ = 10, .removed_ = 0}},
      .diff_        = "diff --git a/NOTES.md b/NOTES.md\n+added\n",
      .truncated_   = false};
}

/// Records a snapshot under the root run `root` as the run `writer` made it, in the bench's store.
void record(bench const& space, std::string_view root, std::string_view writer, std::string_view key,
            store::workspace_snapshot const& value = sample()) {
  auto opened = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
  REQUIRE(opened.has_value());
  auto put = store::put_workspace_snapshot(*opened, root, writer, key, value);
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

TEST_CASE("workspace history prints the recorded snapshots with their files and diff", "[workspace][cli]") {
  auto const space = bench{};
  record(space, "root-1", "writer-1", "phase-1.changes-2");
  record(space, "root-1", "writer-2", "phase-2.changes-4", sample("review"));

  auto const shown = space.cli({"workspace", "history", "root-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  CHECK(shown.out_.starts_with("Workspace snapshots of run root-1\n"));
  CHECK(shown.out_.contains("phase-1.changes-2  after the build  recorded "));
  CHECK(shown.out_.contains("by run writer-1"));
  CHECK(shown.out_.contains("phase-2.changes-4  review  recorded "));
  CHECK(shown.out_.contains("base " + std::string(40, 'a') + "  head " + std::string(40, 'b')));
  CHECK(shown.out_.contains("  M NOTES.md  +2 -1\n"));
  CHECK(shown.out_.contains("  ? src/new.cpp  +10 -0\n"));
  CHECK(shown.out_.contains("    diff --git a/NOTES.md b/NOTES.md\n    +added\n"));
  CHECK(shown.err_.empty());
}

TEST_CASE("workspace history --json is the centurion.workspace.v1 contract", "[workspace][cli]") {
  auto const space = bench{};
  record(space, "root-1", "writer-1", "k-1");
  record(space, "root-1", "writer-2", "k-2", sample("second"));
  record(space, "root-2", "writer-3", "k-3");
  auto const expected = store::digest(sample());

  auto const shown = space.cli({"--json", "workspace", "history", "root-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  REQUIRE(shown.out_.ends_with("\n"));
  auto const document = parse(shown.out_);
  CHECK(string_at(document, "/format") == "centurion.workspace.v1");
  CHECK(string_at(document, "/root_run_id") == "root-1");
  CHECK(document.root().at_pointer("/snapshots/2").has_value() == false);
  CHECK(string_at(document, "/snapshots/0/writer_run_id") == "writer-1");
  CHECK(string_at(document, "/snapshots/0/key") == "k-1");
  CHECK(string_at(document, "/snapshots/0/label") == "after the build");
  CHECK(string_at(document, "/snapshots/0/base_commit") == std::string(40, 'a'));
  CHECK(string_at(document, "/snapshots/0/head") == std::string(40, 'b'));
  CHECK(string_at(document, "/snapshots/0/files/0/path") == "NOTES.md");
  CHECK(string_at(document, "/snapshots/0/files/0/status") == "M");
  CHECK(number_at(document, "/snapshots/0/files/0/added") == 2);
  CHECK(number_at(document, "/snapshots/0/files/0/removed") == 1);
  CHECK(string_at(document, "/snapshots/0/files/1/status") == "?");
  CHECK(string_at(document, "/snapshots/0/diff") == "diff --git a/NOTES.md b/NOTES.md\n+added\n");
  CHECK(document.root().at_pointer("/snapshots/0/truncated")->get<bool>().value() == false);
  CHECK(string_at(document, "/snapshots/0/sha256") == expected);
  CHECK(number_at(document, "/snapshots/0/recorded_at_ms") > 0);
  CHECK(string_at(document, "/snapshots/1/label") == "second");
  // The keys are the contract: nothing else is added to the object.
  CHECK(shown.out_.starts_with(
      R"({"format":"centurion.workspace.v1","root_run_id":"root-1","snapshots":[{"writer_run_id":"writer-1","key":"k-1","label":"after the build",)"));
}

TEST_CASE("workspace history --run keeps the snapshots of one writer", "[workspace][cli]") {
  auto const space = bench{};
  record(space, "root-1", "writer-1", "k-1");
  record(space, "root-1", "writer-2", "k-2", sample("second"));

  auto const shown = space.cli({"--json", "workspace", "history", "root-1", "--run", "writer-2"});
  REQUIRE(shown.code_ == 0);
  auto const document = parse(shown.out_);
  CHECK(string_at(document, "/snapshots/0/writer_run_id") == "writer-2");
  CHECK(document.root().at_pointer("/snapshots/1").has_value() == false);

  auto const none = space.cli({"workspace", "history", "root-1", "--run", "writer-9"});
  CHECK(none.code_ == 1);
  CHECK(none.err_ == "error: no workspace snapshot recorded for root-1\n");
}

TEST_CASE("workspace history says what is missing, and never creates a file", "[workspace][cli]") {
  auto const space = bench{};

  SECTION("no store file") {
    auto const shown = space.cli({"workspace", "history", "root-1"});
    CHECK(shown.code_ == 1);
    CHECK(shown.err_ == "error: no workspace snapshot recorded for root-1\n");
    CHECK(shown.out_.empty());
    CHECK_FALSE(fs::exists(space.store_path()));
    CHECK_FALSE(fs::exists(space.engine_database()));
  }
  SECTION("another run's snapshots") {
    record(space, "root-1", "writer-1", "k-1");
    auto const shown = space.cli({"workspace", "history", "root-2"});
    CHECK(shown.code_ == 1);
    CHECK(shown.err_ == "error: no workspace snapshot recorded for root-2\n");
    CHECK_FALSE(fs::exists(space.engine_database()));
  }
  SECTION("a store that has no snapshot table yet is read as it is") {
    {
      auto opened = store::database::open(sqlite::options{.path_ = space.store_path()});
      REQUIRE(opened.has_value());
    }
    auto const shown = space.cli({"workspace", "history", "root-1"});
    CHECK(shown.code_ == 1);
    CHECK(shown.err_ == "error: no workspace snapshot recorded for root-1\n");
  }
  SECTION("an empty --run") {
    auto const shown = space.cli({"workspace", "history", "root-1", "--run", ""});
    CHECK(shown.code_ == 2);
  }
}

TEST_CASE("workspace history reads a store of another engine database with a warning, and refuses a newer store",
          "[workspace][cli]") {
  auto const space = bench{};
  SECTION("another engine database") {
    {
      auto other = store::open_writer(space.store_path(), "/somewhere/else/centurion.db");
      REQUIRE(other.has_value());
      REQUIRE(store::put_workspace_snapshot(*other, "root-1", "writer-1", "k-1", sample()).has_value());
    }
    auto const shown = space.cli({"workspace", "history", "root-1"});
    CHECK(shown.code_ == 0);
    CHECK(shown.err_.contains("warning: "));
    CHECK(shown.err_.contains("/somewhere/else/centurion.db"));
    CHECK(shown.out_.contains("k-1"));
  }
  SECTION("a store written by a newer Centurion") {
    record(space, "root-1", "writer-1", "k-1");
    {
      auto scripts = std::vector<std::pair<std::string, std::string>>{};
      for (auto const& file : store::migration_files()) {
        scripts.emplace_back(std::string{file.name_}, std::string{file.sql_});
      }
      scripts.emplace_back("0012_later.up.sql", "create table later (a integer);");
      scripts.emplace_back("0012_later.down.sql", "drop table later;");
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
    auto const shown = space.cli({"workspace", "history", "root-1"});
    CHECK(shown.code_ == 2);
    CHECK(shown.out_.empty());
  }
}
