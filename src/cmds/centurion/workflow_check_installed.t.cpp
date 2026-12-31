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
import centurion.engine.json;
import centurion.host;
import centurion.store;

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

// Whether an update has to ask, and with which words. This program is 0.5.0, so "from 0.4.0" is an update to it and
// "from 0.5.0" is none.
namespace {

// One tool of each sort: gone in this release, gone before it, going later, and changed without asking anything.
constexpr auto gone = R"({"tool":"centurion.agent@1","kind":"activity","change":"removed","in":"0.5.0","must_change":true,
  "replaced_by":["centurion.agent@2"],"what":"The old agent is gone."})";
constexpr auto library_change = R"({"tool":"wf.parallel","kind":"library","change":"changed","in":"0.5.0","must_change":true,
  "what":"It starts other children."})";
constexpr auto gone_before    = R"({"tool":"centurion.check@1","kind":"activity","change":"removed","in":"0.4.0",
  "must_change":true,"what":"The old check is gone."})";
constexpr auto going   = R"({"tool":"centurion.check@2","kind":"activity","change":"announced","in":"0.6.0","must_change":true,
  "what":"The second check goes."})";
constexpr auto behaves = R"({"tool":"agent.run","kind":"capability","change":"changed","in":"0.5.0","must_change":false,
  "what":"It behaves otherwise."})";

constexpr auto uses_gone   = R"(local t = "centurion.agent@1" return "{}")";
constexpr auto uses_none   = R"(return "{}")";
constexpr auto passed_on   = R"(local wf = require("centurion.workflow") local x = wf return "{}")";
constexpr auto unread_tool = R"(return capability.call(name, {}))";

struct answer {
  bool        found_{};
  bool        asks_{};
  std::size_t lines_{};
  std::string say_{};
};

auto answer_of(engine::json::value value) -> answer {
  auto out   = answer{.found_ = true};
  out.asks_  = value.at_key("asks").and_then([](auto v) { return v.template get<bool>(); }).value_or(false);
  auto lines = value.at_key("say").and_then([](auto v) { return v.get_array(); });
  CHECK(value.at_key("asks").has_value());
  CHECK(lines.has_value());
  if (lines) {
    for (auto const line : *lines) {
      auto const text = line.template get<std::string_view>().value_or("");
      CHECK_FALSE(text.contains('\n'));
      out.say_ += std::string{text} + "\n";
      ++out.lines_;
    }
  }
  return out;
}

// What the check said: of the whole, of the first folder's workflow or the installed one named, of the first unread
// folder and of the database.
struct answers {
  bool        asks_{};
  answer      folder_{};
  answer      installed_one_{};
  answer      unread_{};
  answer      installed_{};
  std::string out_{};
};

auto check_asks(bench const& at, std::vector<std::string_view> const& entries, std::vector<std::string> words,
                std::string_view name = {}) -> answers {
  auto list = std::string{R"({"schema_version":1,"entries":[)"};
  for (auto const& each : entries) {
    list += std::string{list.back() == '[' ? "" : ","} + std::string{each};
  }
  bench::write(at.root_ / "asks.json", list + "]}");
  words.insert(words.begin(), {"--json", "workflow", "check"});
  words.insert(words.end(), {"--changes", (at.root_ / "asks.json").string()});
  auto const done     = at.cli(words);
  auto       out      = answers{.out_ = done.out_ + done.err_};
  auto const document = engine::json::document::parse(done.out_);
  INFO(out.out_);
  REQUIRE(document.has_value());
  auto const root = document->root();
  CHECK(root.at_key("asks").has_value());
  out.asks_        = root.at_key("asks").and_then([](auto v) { return v.template get<bool>(); }).value_or(false);
  auto const first = [](engine::json::value of, std::string_view key, std::string_view named) {
    if (auto const all = of.at_key(key).and_then([](auto v) { return v.get_array(); })) {
      for (auto const each : *all) {
        auto const its = each.at_key("name").and_then([](auto v) { return v.template get<std::string_view>(); });
        if (named.empty() || (its && *its == named)) {
          return answer_of(each);
        }
      }
    }
    return answer{};
  };
  out.folder_ = first(root, "workflows", {});
  out.unread_ = first(root, "unread", {});
  if (auto const held = root.at_key("installed")) {
    out.installed_     = answer_of(*held);
    out.installed_one_ = first(*held, "workflows", name);
  }
  return out;
}

// A folder of the person's with one workflow.
auto written(bench const& at, std::string_view lua, std::string_view needs = {}) -> std::string {
  auto const folder = at.root_ / "folders" / "mine";
  bench::write(folder / "bundle.json", std::format(R"({{"schema_version":2,"name":"mine","version":1,"purpose":"p",
          "requires":["r"],"effects":{{"writes":[],"never":[]}},"entry":"main.lua","lua_version":"5.5",
          "engine_version":"lua-5.5-v13",
          "input_contract":{{"schema_version":1,"additional_properties":true,"required":{{}}}},
          "output_contract":{{"required":{{}}}},"authorized_principals":["local"],"needs":[{}],"pools":{{}},"options":{{}},
          "steps":[],"gates":[],"children":[],"slots":[]}})",
                                                   needs));
  bench::write(folder / "main.lua", lua);
  return folder.string();
}

auto store_of(bench const& at) -> fs::path {
  return at.root_ / "centurion-store.db";
}

void store_sql(bench const& at, char const* statements) {
  auto* open = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open(store_of(at).c_str(), &open) == SQLITE_OK);
  CHECK(sqlite3_exec(open, statements, nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(open);
}

// A database that these versions used, in this order.
void used(bench const& at, std::initializer_list<std::string_view> versions) {
  if (!fs::exists(at.database())) {
    auto opened = engine::store::database::open({.path_ = at.database()});
    REQUIRE(opened.has_value());
    REQUIRE(engine::store::migrate(*opened).has_value());
  }
  auto const identity = centurion::store::identity_of(at.database());
  REQUIRE(centurion::store::record_use(store_of(at), identity, "0.0.1").has_value());
  store_sql(at, "DELETE FROM version_uses");
  for (auto const version : versions) {
    REQUIRE(centurion::store::record_use(store_of(at), identity, version).has_value());
  }
}

// The released 0.4.0's database: a bundle installed and published, and a run of it that waits.
void of_0_4_0(bench const& at) {
  auto const source = fs::path{CENTURION_LUA} / "..";
  auto const text   = [](fs::path const& file) {
    auto in = std::ifstream{file};
    return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
  };
  auto migrations = std::vector<fs::path>{};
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
}

} // namespace

TEST_CASE("an update asks of a bundle installed by 0.4.0 and names its waiting run", "[tool_changes][asks]") {
  auto const at = bench{};
  of_0_4_0(at);
  auto const found = check_asks(at, {R"({"tool":"manifest@1","kind":"manifest","change":"removed","in":"0.5.0","must_change":true,
                                    "replaced_by":["manifest@2"],"what":"The old form is refused."})"},
                                {"--installed"}, "fan");
  INFO(found.out_);
  CHECK(found.asks_);
  CHECK(found.installed_one_.asks_);
  CHECK(found.installed_one_.say_.contains("fan@1 (installed): "));
  CHECK(found.installed_one_.say_.contains("The old form is refused."));
  CHECK(found.installed_one_.say_.contains("manifest@2"));
  CHECK(found.installed_one_.say_.contains("(waiting_signal)"));
  CHECK_FALSE(found.installed_.asks_);
  CHECK(found.installed_.lines_ == 0);
  CHECK_FALSE(fs::exists(store_of(at)));
}

TEST_CASE("an update asks nothing of a workflow that uses no changed tool", "[tool_changes][asks]") {
  auto const at = bench{};
  used(at, {"0.4.0"});
  auto const found = check_asks(at, {gone, library_change, behaves}, {written(at, uses_none)});
  INFO(found.out_);
  CHECK_FALSE(found.asks_);
  CHECK_FALSE(found.folder_.asks_);
  CHECK(found.folder_.lines_ == 0);
}

TEST_CASE("an update asks of code it cannot read only when a change since the last version may be behind it",
          "[tool_changes][asks]") {
  auto const at     = bench{};
  auto const folder = written(at, passed_on);
  used(at, {"0.4.0"});
  auto const before = check_asks(at, {library_change}, {folder});
  INFO(before.out_);
  CHECK(before.folder_.asks_);
  CHECK(before.folder_.say_.contains("mine@1 (" + folder));
  CHECK(before.folder_.say_.contains("wf.parallel"));
  used(at, {"0.5.0"});
  auto const after = check_asks(at, {library_change}, {folder});
  INFO(after.out_);
  CHECK_FALSE(after.asks_);
  CHECK(after.folder_.lines_ == 0);
}

TEST_CASE("an update asks of a removed tool a workflow uses, and nothing where nothing listed may be behind a doubt",
          "[tool_changes][asks]") {
  auto const at = bench{};
  used(at, {"0.4.0"});
  auto const uses = check_asks(at, {gone}, {written(at, uses_gone)});
  INFO(uses.out_);
  CHECK(uses.folder_.asks_);
  CHECK(uses.folder_.say_.contains("The old agent is gone."));
  CHECK(uses.folder_.say_.contains("centurion.agent@2"));
  auto const not_used = check_asks(at, {gone}, {written(at, unread_tool)});
  INFO(not_used.out_);
  CHECK_FALSE(not_used.asks_);
  CHECK(not_used.folder_.lines_ == 0);
}

TEST_CASE("an update only says what was broken before it and what goes later", "[tool_changes][asks]") {
  auto const at = bench{};
  used(at, {"0.4.0"});
  auto const broken = check_asks(at, {gone_before}, {written(at, R"(local t = "centurion.check@1" return "{}")")});
  INFO(broken.out_);
  CHECK_FALSE(broken.asks_);
  CHECK(broken.folder_.lines_ == 1);
  CHECK(broken.folder_.say_.contains("The old check is gone."));
  used(at, {"0.5.0"});
  auto const later = check_asks(at, {going}, {written(at, R"(local t = "centurion.check@2" return "{}")")});
  INFO(later.out_);
  CHECK_FALSE(later.asks_);
  CHECK(later.folder_.lines_ == 1);
  CHECK(later.folder_.say_.contains("0.6.0"));
  CHECK(later.folder_.say_.contains("The second check goes."));
}

TEST_CASE("an update says once of a tool that behaves otherwise, and does not ask", "[tool_changes][asks]") {
  auto const at     = bench{};
  auto const folder = written(at, R"(capability.call("agent.run", {}) return capability.call("agent.run", {}))");
  used(at, {"0.4.0"});
  auto const known = check_asks(at, {behaves, behaves}, {folder});
  INFO(known.out_);
  CHECK_FALSE(known.asks_);
  CHECK(known.folder_.lines_ == 1);
  CHECK(known.folder_.say_.contains("It behaves otherwise."));
  fs::remove(store_of(at));
  fs::remove(at.database());
  auto const unknown = check_asks(at, {behaves}, {folder});
  INFO(unknown.out_);
  CHECK_FALSE(unknown.asks_);
  CHECK(unknown.folder_.lines_ == 1);
}

TEST_CASE("an unread folder asks only when something changed since the last version", "[tool_changes][asks]") {
  auto const at     = bench{};
  auto const folder = written(at, uses_none);
  bench::write(fs::path{folder} / "bundle.json", "{");
  used(at, {"0.4.0"});
  auto const before = check_asks(at, {gone}, {folder});
  INFO(before.out_);
  CHECK(before.asks_);
  CHECK(before.unread_.asks_);
  CHECK(before.unread_.say_.contains(folder));
  used(at, {"0.5.0"});
  auto const after = check_asks(at, {gone}, {folder});
  INFO(after.out_);
  CHECK_FALSE(after.asks_);
  CHECK_FALSE(after.unread_.asks_);
  CHECK(after.unread_.say_.contains(folder));
}

TEST_CASE("an installed bundle that cannot be read asks when something changed", "[tool_changes][asks]") {
  auto const at = bench{};
  at.install("odd", "return '{}'");
  at.install_unjudged("odd2", "", "");
  // Stored Lua that does not parse, as nothing but damage leaves it.
  at.sql("DROP TRIGGER workflow_definitions_are_not_updated; UPDATE workflow_definitions SET source = '(' WHERE name = 'odd2'");
  used(at, {"0.4.0"});
  auto const found = check_asks(at, {gone}, {"--installed"}, "odd2");
  INFO(found.out_);
  CHECK(found.out_.contains("cannot_be_read"));
  CHECK(found.installed_one_.asks_);
  CHECK(found.installed_one_.say_.contains("odd2@1 (installed): "));
}

TEST_CASE("a refusal of an install or a start asks unless this version used the database last", "[tool_changes][asks]") {
  auto const at = bench{};
  fs::create_directories(at.root_ / "repository" / ".git");
  auto const needs  = std::format(R"({{"capability":"workspace.changes","limits":{{"repository":"{}","nonsense":1}}}})",
                                  (at.root_ / "repository").string());
  auto const folder = written(at, uses_none, needs);
  used(at, {"0.4.0"});
  auto const before = check_asks(at, {}, {folder});
  INFO(before.out_);
  CHECK(before.folder_.asks_);
  CHECK(before.folder_.say_.contains("grant_refused"));
  used(at, {"0.5.0"});
  auto const after = check_asks(at, {}, {folder});
  INFO(after.out_);
  CHECK_FALSE(after.asks_);
  CHECK(after.folder_.say_.contains("grant_refused"));
}

TEST_CASE("a missing folder and a child that is not installed are said and do not ask", "[tool_changes][asks]") {
  auto const at = bench{};
  fs::create_directories(at.root_ / "repository" / ".git");
  auto const folder = written(
      at, uses_none,
      std::format(R"({{"capability":"workspace.read","limits":{{"repository":"{}"}}}})", (at.root_ / "nowhere").string()));
  at.install_unjudged(
      "alone",
      std::format(R"({{"capability":"workspace.changes","limits":{{"repository":"{}"}}}})", (at.root_ / "repository").string()),
      "", R"("nokid@1")");
  used(at, {"0.4.0"});
  auto const found = check_asks(at, {}, {folder, "--installed"}, "alone");
  INFO(found.out_);
  CHECK_FALSE(found.asks_);
  CHECK(found.folder_.say_.contains("nowhere"));
  CHECK(found.installed_one_.say_.contains("nokid@1"));
}

TEST_CASE("a database that cannot be checked asks", "[tool_changes][asks]") {
  auto const at = bench{};
  used(at, {"0.5.0"});
  at.sql("INSERT INTO _engine_migrations (version, description, success, checksum, execution_time) "
         "VALUES (999, 'later', 1, x'00', 0)");
  auto const newer = check_asks(at, {}, {"--installed"});
  INFO(newer.out_);
  CHECK(newer.asks_);
  CHECK(newer.installed_.asks_);
  CHECK(newer.installed_.lines_ == 1);
  fs::remove(at.database());
  bench::write(at.database(), "this is not a database\n");
  auto const damaged = check_asks(at, {}, {"--installed"});
  INFO(damaged.out_);
  CHECK(damaged.installed_.asks_);
  CHECK(damaged.installed_.lines_ == 1);
}

TEST_CASE("with a store that cannot tell the last version, every change up to this one asks", "[tool_changes][asks]") {
  auto const at     = bench{};
  auto const folder = written(at, R"(local t = "centurion.check@1" return "{}")");
  used(at, {"0.5.0"});
  store_sql(at, "UPDATE store_identity SET engine_database = 'another'");
  auto const foreign = check_asks(at, {gone_before}, {folder});
  INFO(foreign.out_);
  CHECK(foreign.folder_.asks_);
  CHECK(foreign.folder_.say_.contains("The old check is gone."));
  bench::write(store_of(at), "this is not a database\n");
  auto const damaged = check_asks(at, {gone_before}, {folder});
  INFO(damaged.out_);
  CHECK(damaged.folder_.asks_);
  fs::remove(store_of(at));
  used(at, {"0.9.0"});
  auto const ahead = check_asks(at, {gone_before}, {folder});
  INFO(ahead.out_);
  CHECK(ahead.folder_.asks_);
}

TEST_CASE("with no database a broken folder asks and a sound one does not", "[tool_changes][asks]") {
  auto const at     = bench{};
  auto const broken = check_asks(at, {gone}, {written(at, uses_gone)});
  INFO(broken.out_);
  CHECK(broken.folder_.asks_);
  auto const sound = check_asks(at, {gone}, {written(at, uses_none), "--installed"});
  INFO(sound.out_);
  CHECK_FALSE(sound.asks_);
  CHECK(sound.folder_.lines_ == 0);
  CHECK_FALSE(sound.installed_.asks_);
  CHECK(sound.installed_.lines_ == 0);
  CHECK_FALSE(fs::exists(at.database()));
}

TEST_CASE("an update asks of a retired bundle that a run still waits on", "[tool_changes][asks]") {
  auto const at = bench{};
  at.install("old", waits);
  auto const started = at.cli({"run", "start", "old", "--wait", "--timeout", "3"});
  INFO(started.out_ << started.err_);
  auto const retired = at.cli({"bundle", "retire", "old@1"});
  INFO(retired.out_ << retired.err_);
  REQUIRE(retired.code_ == 0);
  used(at, {"0.4.0"});
  auto const found = check_asks(at, {gone}, {"--installed"}, "old");
  INFO(found.out_);
  CHECK(found.out_.contains(R"("admission":"retired")"));
  CHECK(found.installed_one_.asks_);
  CHECK(found.installed_one_.say_.contains("(waiting_signal)"));
}

TEST_CASE("the last version is the one that used the database last, not the newest", "[tool_changes][asks]") {
  auto const at     = bench{};
  auto const folder = written(at, uses_gone);
  used(at, {"0.5.0", "0.4.0"});
  auto const found = check_asks(at, {gone}, {folder});
  INFO(found.out_);
  CHECK(found.folder_.asks_);
  used(at, {"0.4.0", "0.5.0", "0.4.0"});
  auto const again = check_asks(at, {gone}, {folder});
  INFO(again.out_);
  CHECK(again.folder_.asks_);
  used(at, {"0.4.0", "0.5.0"});
  auto const current = check_asks(at, {gone}, {folder});
  INFO(current.out_);
  CHECK_FALSE(current.asks_);
  CHECK(current.folder_.lines_ == 1);
}

TEST_CASE("the text of a check has the same lines", "[tool_changes][asks]") {
  auto const at = bench{};
  used(at, {"0.4.0"});
  bench::write(at.root_ / "asks.json", std::format(R"({{"schema_version":1,"entries":[{}]}})", gone));
  auto const done = at.cli({"workflow", "check", written(at, uses_gone), "--changes", (at.root_ / "asks.json").string()});
  INFO(done.out_ << done.err_);
  CHECK(done.out_.contains("ask: mine@1 ("));
}

TEST_CASE("an update says every change of a tool, not only the first", "[tool_changes][asks]") {
  constexpr auto again  = R"({"tool":"centurion.agent@1","kind":"activity","change":"changed","in":"0.5.0","must_change":true,
      "what":"Its input changed too."})";
  constexpr auto softer = R"({"tool":"centurion.check@1","kind":"activity","change":"changed","in":"0.5.0","must_change":false,
      "what":"It answers otherwise."})";
  auto const     at     = bench{};
  used(at, {"0.4.0"});
  auto const both = check_asks(at, {gone, again}, {written(at, uses_gone)});
  INFO(both.out_);
  CHECK(both.folder_.asks_);
  CHECK(both.folder_.say_.contains("The old agent is gone."));
  CHECK(both.folder_.say_.contains("Its input changed too."));
  auto const since = check_asks(at, {gone_before, softer}, {written(at, R"(local t = "centurion.check@1" return "{}")")});
  INFO(since.out_);
  CHECK_FALSE(since.folder_.asks_);
  CHECK(since.folder_.say_.contains("The old check is gone."));
  CHECK(since.folder_.say_.contains("It answers otherwise."));
}

TEST_CASE("a child to list is not said to stand in a tool's place", "[tool_changes][asks]") {
  constexpr auto lists = R"({"tool":"wf.parallel","kind":"library","change":"changed","in":"0.5.0","must_change":true,
      "unless_listed":["centurion-agent-call@5"],"what":"It starts a child."})";
  auto const     at    = bench{};
  used(at, {"0.4.0"});
  auto const found = check_asks(
      at, {lists},
      {written(at, R"(local wf = require("centurion.workflow") wf.parallel({function() return "x" end}) return "{}")")});
  INFO(found.out_);
  CHECK(found.folder_.asks_);
  CHECK(found.folder_.say_.contains("To list in `children`: centurion-agent-call@5"));
  CHECK_FALSE(found.folder_.say_.contains("In its place: centurion-agent-call@5"));
}

TEST_CASE("code that cannot be read is said with what changed, not only the tool's name", "[tool_changes][asks]") {
  auto const at = bench{};
  used(at, {"0.4.0"});
  auto const found = check_asks(at, {library_change}, {written(at, passed_on)});
  INFO(found.out_);
  CHECK(found.folder_.asks_);
  CHECK(found.folder_.say_.contains("wf.parallel: It starts other children."));
}

TEST_CASE("what an earlier look at the database brought is said in words true also after a stop midway", "[tool_changes][asks]") {
  auto const at = bench{};
  used(at, {"0.5.0"});
  auto const found = check_asks(at, {gone}, {written(at, uses_gone)});
  INFO(found.out_);
  CHECK_FALSE(found.folder_.asks_);
  CHECK(found.folder_.lines_ >= 1);
  CHECK_FALSE(found.folder_.say_.contains("before this update"));
  CHECK(found.folder_.say_.contains("this database has been used by that release or a later one"));
}
