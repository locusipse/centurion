// `workflow check --installed`: what a database holds, read without changing it.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.async;
import centurion.engine.commands;
import centurion.engine.runtime;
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
    auto extensions = centurion::host::make_extensions(executor_);
    REQUIRE(extensions.has_value());
    base_ = centurion::host::runtime_options(database(), std::move(*extensions));
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    before_ ? ::setenv("CENTURION_HOME", before_->c_str(), 1) : ::unsetenv("CENTURION_HOME");
    auto ignored = std::error_code{};
    fs::remove_all(root_, ignored);
  }

  [[nodiscard]] auto database() const -> fs::path {
    return root_ / "centurion.db";
  }

  static void write(fs::path const& file, std::string_view text) {
    fs::create_directories(file.parent_path());
    std::ofstream{file, std::ios::binary | std::ios::trunc} << text;
  }

  // Installs a bundle whose entry is @p lua.
  void install(std::string_view name, std::string_view lua) const {
    auto const folder = root_ / "bundles" / name;
    write(folder / "bundle.json", std::format(R"({{"schema_version":2,"name":"{}","version":1,"purpose":"p","requires":["r"],
            "effects":{{"writes":[],"never":[]}},"entry":"main.lua","lua_version":"5.5","engine_version":"lua-5.5-v13",
            "input_contract":{{"schema_version":1,"additional_properties":true,"required":{{}}}},
            "output_contract":{{"required":{{}}}},"authorized_principals":["local"],"needs":[],"pools":{{}},"options":{{}},
            "steps":[],"gates":[],"children":[],"slots":[]}})",
                                              name));
    write(folder / "main.lua", lua);
    auto const done = cli({"bundle", "install", folder.string()});
    INFO(done.out_ << done.err_);
    REQUIRE(done.code_ == 0);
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
    words.insert(words.begin(), {"centurion", "--database", database().string()});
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

TEST_CASE("an older database is read without migrating it, and says so", "[tool_changes]") {
  auto const at = bench{};
  at.install("old", "return '{}'");
  // As the release before left it: the newest migration undone, and a manifest of the earlier form.
  auto down = std::ifstream{fs::path{CENTURION_LUA} / "../extern/centurion-engine/migrations/0016_run_slots.down.sql"};
  at.sql(std::string{std::istreambuf_iterator<char>{down}, std::istreambuf_iterator<char>{}});
  at.sql("DELETE FROM _engine_migrations WHERE version = 16;"
         "DROP TRIGGER workflow_bundle_manifests_immutable;"
         "UPDATE workflow_bundle_manifests SET manifest_json = json_set(manifest_json, '$.schema_version', 1);");
  auto const before = at.bytes();
  auto const found  = at.cli({"--json", "workflow", "check", "--installed"});
  INFO(found.out_ << found.err_);
  CHECK(found.code_ == 1);
  CHECK(found.out_.contains(R"("older":true)"));
  CHECK(found.out_.contains(R"("tool":"manifest@1")"));
  CHECK(found.out_.contains(R"("stops":true)"));
  CHECK(at.bytes() == before);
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
