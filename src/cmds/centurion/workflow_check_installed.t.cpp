// `workflow check --installed`: what a database holds, read without changing it.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.async;
import centurion.engine.commands;
import centurion.engine.crypto;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.host;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

// A home of its own with a database, and folders beside it.
struct bench {
  fs::path                         root_;
  engine::async::thread_executor   executor_;
  engine::runtime::runtime_options base_;
  std::optional<std::string>       before_;
  std::optional<std::string>       temporary_before_;

  bench() {
    static auto count = 0;
    auto const  made  = fs::temp_directory_path() / std::format("centurion-installed-{}-{}", ::getpid(), ++count);
    fs::remove_all(made);
    fs::create_directories(made / "home");
    root_ = fs::canonical(made);
    if (auto const* value = std::getenv("CENTURION_HOME")) {
      before_ = value;
    }
    ::setenv("CENTURION_HOME", (root_ / "home").c_str(), 1);
    // A temporary directory of its own, where a check must leave nothing.
    if (auto const* value = std::getenv("TMPDIR")) {
      temporary_before_ = value;
    }
    fs::create_directories(temporary());
    ::setenv("TMPDIR", temporary().c_str(), 1);
    auto extensions = centurion::host::make_extensions(executor_);
    REQUIRE(extensions.has_value());
    base_ = centurion::host::runtime_options(database(), std::move(*extensions));
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    before_ ? ::setenv("CENTURION_HOME", before_->c_str(), 1) : ::unsetenv("CENTURION_HOME");
    temporary_before_ ? ::setenv("TMPDIR", temporary_before_->c_str(), 1) : ::unsetenv("TMPDIR");
    auto ignored = std::error_code{};
    fs::remove_all(root_, ignored);
  }

  [[nodiscard]] auto temporary() const -> fs::path {
    return root_ / "temporary";
  }

  [[nodiscard]] auto database() const -> fs::path {
    return root_ / "centurion.db";
  }

  static void write(fs::path const& file, std::string_view text) {
    fs::create_directories(file.parent_path());
    std::ofstream{file, std::ios::binary | std::ios::trunc} << text;
  }

  // Installs a bundle whose entry is @p lua.
  void install(std::string_view name, std::string_view lua, std::string_view needs = {}) const {
    auto const folder = root_ / "bundles" / name;
    write(folder / "bundle.json", std::format(R"({{"schema_version":2,"name":"{}","version":1,"purpose":"p","requires":["r"],
            "effects":{{"writes":[],"never":[]}},"entry":"main.lua","lua_version":"5.5","engine_version":"lua-5.5-v13",
            "input_contract":{{"schema_version":1,"additional_properties":true,"required":{{}}}},
            "output_contract":{{"required":{{}}}},"authorized_principals":["local"],"needs":[{}],"pools":{{}},"options":{{}},
            "steps":[],"gates":[],"children":[],"slots":[]}})",
                                              name, needs));
    write(folder / "main.lua", lua);
    auto const done = cli({"bundle", "install", folder.string()});
    INFO(done.out_ << done.err_);
    REQUIRE(done.code_ == 0);
  }

  // Installs through the engine alone, as a build that judged less than this one did.
  void install_unjudged(std::string_view name, std::string_view needs, std::string_view required, std::string_view children = {},
                        std::string_view more = {}, std::string_view surface = "lua-5.5-v13") const {
    auto const folder = root_ / "bundles" / name;
    write(folder / "bundle.json", std::format(R"({{"schema_version":2,"name":"{}","version":1,"purpose":"p","requires":["r"],
            "effects":{{"writes":[],"never":[]}},"entry":"main.lua","lua_version":"5.5","engine_version":"{}",
            "input_contract":{{"schema_version":1,"additional_properties":true,"required":{{{}}}}},
            "output_contract":{{"required":{{}}}},"authorized_principals":["local"],"needs":[{}],"pools":{{}},"options":{{}},
            "steps":[],"gates":[],"children":[{}],"slots":[]{}}})",
                                              name, surface, required, needs, children, more));
    write(folder / "steps" / "rank.lua", "return function(input) return input end");
    write(folder / "main.lua", "return 1");
    auto opened = engine::store::database::open({.path_ = database()});
    REQUIRE(opened.has_value());
    REQUIRE(engine::store::migrate(*opened).has_value());
    auto bundles     = engine::store::bundle_repository{*opened};
    auto identifiers = engine::crypto::uuid_v7_source{};
    auto done = engine::runtime::install_bundles(bundles, folder, [&] { return identifiers(); }, engine::runtime::utc_now());
    INFO((done ? "" : done.error().message()));
    REQUIRE(done.has_value());
  }

  void sql(std::string_view statements) const {
    auto* open = static_cast<sqlite3*>(nullptr);
    REQUIRE(sqlite3_open(database().c_str(), &open) == SQLITE_OK);
    auto* message = static_cast<char*>(nullptr);
    auto  text    = std::string{statements};
    auto  result  = sqlite3_exec(open, text.c_str(), nullptr, nullptr, &message);
    INFO((message == nullptr ? "" : message));
    sqlite3_free(message);
    CHECK(result == SQLITE_OK);
    sqlite3_close(open);
  }

  [[nodiscard]] auto bytes() const -> std::string {
    auto in = std::ifstream{database(), std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
  }

  auto cli(std::vector<std::string> words) const -> outcome {
    return cli_of(database(), std::move(words));
  }

  auto cli_of(fs::path const& file, std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", file.string()});
    auto application = app::make_application(base_, engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }

  // The check of what is installed against a list that says version 1 of the agent activity is gone.
  [[nodiscard]] auto check(bool json = true) const -> outcome {
    write(root_ / "list.json", R"({"schema_version":1,"entries":[
      {"tool":"centurion.agent@1","kind":"activity","change":"removed","in":"0.1.0","must_change":true,"what":"Gone."}]})");
    auto words = std::vector<std::string>{"workflow", "check", "--installed", "--changes", (root_ / "list.json").string()};
    if (json) {
      words.insert(words.begin(), "--json");
    }
    return cli(words);
  }
};

// A workflow that waits for a signal, and only then would call the removed activity.
constexpr auto waits = R"(workflow.receive("go", "go")
return workflow.activity("a", "centurion.agent@1", "{}"))";

} // namespace

TEST_CASE("workflow check --installed reads the database's bundles, names the runs that wait and changes nothing",
          "[tool_changes]") {
  auto const at = bench{};
  at.install("fine", "return '{}'");
  at.install("old", waits);
  at.install("unclear", "return workflow.activity('a', name, '{}')");
  auto const started = at.cli({"run", "start", "old", "--wait", "--timeout", "3"});
  INFO(started.out_ << started.err_);
  auto const before = at.bytes();

  auto const found = at.check();
  INFO(found.out_ << found.err_);
  CHECK(found.code_ == 1);
  CHECK(found.out_.contains(R"("installed_read":true)"));
  CHECK(found.out_.contains(R"("state":"read")"));
  CHECK(found.out_.contains(R"("older":false)"));
  CHECK(found.out_.contains(R"("name":"old","version":1)"));
  CHECK(found.out_.contains(R"("verdict":"must_change")"));
  CHECK(found.out_.contains(R"("verdict":"cannot_tell")"));
  CHECK(found.out_.contains(R"("verdict":"fine")"));
  CHECK(found.out_.contains(R"("status":"waiting_signal")"));
  CHECK(found.out_.contains(R"("digest":")"));
  CHECK(at.bytes() == before);

  auto const text = at.check(false);
  CHECK(text.out_.contains("old@1: must change"));
  CHECK(text.out_.contains("1 run of it has not ended"));
  CHECK(text.out_.contains("waiting_signal"));

  // Beside a writer, as a daemon at work is one.
  auto* writer = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open(at.database().c_str(), &writer) == SQLITE_OK);
  REQUIRE(sqlite3_exec(writer, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
  auto const beside = at.check();
  CHECK(beside.out_.contains(R"("state":"read")"));
  sqlite3_close(writer);
}

TEST_CASE("workflow check --installed refuses a blank that a start would refuse", "[tool_changes]") {
  auto const at = bench{};
  at.install_unjudged(
      "blank", R"({"capability":"workspace.read","limits":{"repository":"/nowhere","max_read_bytes":{"from_input":"given"}}})",
      R"("given":"string")");
  auto const checked = at.check();
  INFO(checked.out_ << checked.err_);
  CHECK(checked.code_ == 1);
  CHECK(checked.out_.contains(R"("tool":"run start")"));
  CHECK(checked.out_.contains("is not taken here"));
}

TEST_CASE("workflow check --installed says what a start of a bundle would refuse", "[tool_changes]") {
  auto const at = bench{};
  fs::create_directories(at.root_ / "repository" / ".git");
  auto const repository = std::format(R"("repository":"{}")", (at.root_ / "repository").string());
  at.install("good", "return 1", std::format(R"({{"capability":"workspace.changes","limits":{{{}}}}})", repository));
  auto const good = at.check();
  INFO(good.out_ << good.err_);
  CHECK(good.code_ == 0);
  CHECK(good.out_.contains(R"("verdict":"fine")"));
  // No person has approved the folder: a start asks, and nothing has to change.
  CHECK_FALSE(fs::exists(at.root_ / "home" / "config.toml"));

  // `bundle install` takes it, and every start of it is refused.
  at.install("limited", "return 1",
             std::format(R"({{"capability":"workspace.changes","limits":{{{},"nonsense":1}}}})", repository));
  auto const before  = at.bytes();
  auto const limited = at.check();
  INFO(limited.out_ << limited.err_);
  CHECK(limited.code_ == 1);
  CHECK(limited.out_.contains(R"("tool":"run start")"));
  CHECK(limited.out_.contains("grant_refused"));
  CHECK(at.bytes() == before);
  CHECK(fs::is_empty(at.temporary()));
}

TEST_CASE("workflow check --installed says that a listed child is not installed", "[tool_changes]") {
  auto const at = bench{};
  fs::create_directories(at.root_ / "repository" / ".git");
  at.install_unjudged(
      "alone",
      std::format(R"({{"capability":"workspace.changes","limits":{{"repository":"{}"}}}})", (at.root_ / "repository").string()),
      "", R"("nokid@1")");
  auto const checked = at.check();
  INFO(checked.out_ << checked.err_);
  CHECK(checked.code_ == 1);
  CHECK(checked.out_.contains("starts nokid@1, which is not installed"));
}

TEST_CASE("workflow check --installed says that a child's child is not installed", "[tool_changes]") {
  auto const at = bench{};
  fs::create_directories(at.root_ / "repository" / ".git");
  at.install_unjudged(
      "top",
      std::format(R"({{"capability":"workspace.changes","limits":{{"repository":"{}"}}}})", (at.root_ / "repository").string()),
      "", R"("middle@1")");
  at.install_unjudged("middle", "", "", R"("nokid@1")");
  auto const checked = at.check();
  INFO(checked.out_ << checked.err_);
  CHECK(checked.code_ == 1);
  CHECK(checked.out_.contains("top@1 starts nokid@1, which is not installed"));
}

TEST_CASE("workflow check --installed reads a bundle's own steps", "[tool_changes]") {
  auto const at = bench{};
  at.install_unjudged("stepped", "", "", "",
                      R"(,"activities":[{"name":"rank","module":"steps.rank","surface":"lua-5.5-activity-v2"}])", "lua-5.5-v15");
  auto const checked = at.check();
  INFO(checked.out_ << checked.err_);
  CHECK_FALSE(checked.out_.contains("which is not one of the bundle's own files"));
  CHECK_FALSE(checked.out_.contains("could not check"));
}

// `testdata/database-0.4.0.sql` has the rows that the released 0.4.0 program left for a bundle installed and published and
// a run of it that waits for a signal, with a short stand-in for that release's copy of the library. The bundle calls
// `wf.parallel`.
TEST_CASE("a database of 0.4.0 is read: what stops, what its waiting run calls, and nothing is changed", "[tool_changes]") {
  auto const at   = bench{};
  auto const text = [](fs::path const& file) {
    auto in  = std::ifstream{file};
    auto out = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    INFO(file.string());
    REQUIRE_FALSE(out.empty());
    return out;
  };
  // The engine's migrations 1 to 13 are the schema of that release.
  auto const source     = fs::path{CENTURION_LUA} / "..";
  auto       migrations = std::vector<fs::path>{};
  for (auto const& entry : fs::directory_iterator{source / "extern/centurion-engine/migrations"}) {
    auto const name = entry.path().filename().string();
    if (name.ends_with(".up.sql") && name < "0014") {
      migrations.push_back(entry.path());
    }
  }
  std::ranges::sort(migrations);
  REQUIRE(migrations.size() == 13);
  at.sql("PRAGMA journal_mode=WAL;");
  for (auto const& migration : migrations) {
    at.sql(text(migration));
  }
  at.sql(text(source / "src/host/testdata/database-0.4.0.sql"));
  auto const before = at.bytes();

  auto const found = at.cli({"--json", "workflow", "check", "--installed"});
  INFO(found.out_ << found.err_);
  CHECK(found.code_ == 1);
  CHECK(found.out_.contains(R"("older":true)"));
  CHECK(found.out_.contains(R"("name":"fan","version":1)"));
  CHECK(found.out_.contains(R"("stored_manifest":false)"));
  CHECK(found.out_.contains(R"("verdict":"must_change")"));
  CHECK(found.out_.contains(R"("tool":"manifest@1","before":"0.5.0","stops":true)"));
  // The child that its copy of the library starts, and nothing of what this program's library would.
  CHECK(found.out_.contains(R"("tool":"centurion-agent-call@2","before":"0.5.0","stops":true)"));
  CHECK_FALSE(found.out_.contains(R"("tool":"wf.parallel")"));
  CHECK(found.out_.contains(R"("status":"waiting_signal")"));
  CHECK_FALSE(found.out_.contains("cannot_be_read"));
  CHECK(fs::is_empty(at.temporary()));
  CHECK(at.bytes() == before);
  CHECK_FALSE(fs::exists(at.database().string() + "-wal"));
  CHECK_FALSE(fs::exists(at.database().string() + "-shm"));
}

TEST_CASE("a database at rest gets no file beside it, also in a folder that may only be read", "[tool_changes]") {
  auto const at = bench{};
  at.install("fine", "return '{}'");
  REQUIRE_FALSE(fs::exists(at.database().string() + "-wal"));
  auto const found = at.check();
  CHECK(found.out_.contains(R"("state":"read")"));
  CHECK(fs::is_empty(at.temporary()));
  CHECK_FALSE(fs::exists(at.database().string() + "-wal"));
  CHECK_FALSE(fs::exists(at.database().string() + "-shm"));

  // The database alone in a folder that nothing may be made in.
  auto const sealed = at.root_ / "sealed";
  fs::create_directories(sealed);
  fs::copy_file(at.database(), sealed / "engine.db");
  fs::permissions(sealed, fs::perms::owner_read | fs::perms::owner_exec);
  auto const only_read = at.cli_of(sealed / "engine.db", {"--json", "workflow", "check", "--installed"});
  fs::permissions(sealed, fs::perms::owner_all);
  INFO(only_read.out_ << only_read.err_);
  CHECK(only_read.out_.contains(R"("state":"read")"));
}

TEST_CASE("no database, and one that cannot be read, are answers of their own", "[tool_changes]") {
  auto const at      = bench{};
  auto const missing = at.check();
  INFO(missing.out_ << missing.err_);
  CHECK(missing.code_ == 0);
  CHECK(missing.out_.contains(R"("state":"no_database")"));
  CHECK_FALSE(fs::exists(at.database()));

  bench::write(at.database(), "this is not a database, and stays as it is\n");
  auto const garbage = at.check();
  CHECK(garbage.code_ == 1);
  CHECK(garbage.out_.contains(R"("state":"not_checked")"));
  CHECK(garbage.out_.contains(R"("installed_read":false)"));
  CHECK(at.bytes() == "this is not a database, and stays as it is\n");

  fs::remove(at.database());
  at.install("fine", "return '{}'");
  at.sql("INSERT INTO _engine_migrations (version, description, success, checksum, execution_time) "
         "VALUES (999, 'later', 1, x'00', 0)");
  auto const newer = at.check();
  INFO(newer.out_);
  CHECK(newer.code_ == 1);
  CHECK(newer.out_.contains(R"("state":"not_checked")"));
}

TEST_CASE("installed workflows and folders are checked in one answer", "[tool_changes]") {
  auto const at = bench{};
  at.install("fine", "return '{}'");
  bench::write(at.root_ / "home" / "config.toml", "");
  auto const found = at.cli({"--json", "workflow", "check", "--installed", "--configured"});
  INFO(found.out_ << found.err_);
  CHECK(found.code_ == 0);
  CHECK(found.out_.contains(R"("state":"read")"));
}
