// `db backup` and `db restore` on the command line, and what else runs while a restore is unfinished. The files themselves
// are tested in `centurion.host.database_copy`. Every case works in a temporary folder of its own.
#include <catch2/catch_test_macros.hpp>

#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sqlite3.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

import centurion.cmd.centurion.application;
import centurion.daemon;
import centurion.engine.async;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.host;
import centurion.host.database_copy;
import std;

extern char** environ;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;

struct ran {
  int         code_{};
  std::string out_;
  std::string err_;
};

// A home with a migrated database.
struct installed {
  fs::path                         root_;
  engine::async::thread_executor   executor_;
  engine::runtime::runtime_options base_;

  installed() {
    static auto count = 0;
    auto const  made  = fs::temp_directory_path() / std::format("centurion-db-cli-{}-{}", ::getpid(), ++count);
    fs::remove_all(made);
    fs::create_directories(made);
    root_           = fs::canonical(made);
    auto extensions = centurion::host::make_extensions(executor_);
    REQUIRE(extensions.has_value());
    // An activity with contracts, as the program has: with none, a writable opening writes nothing a test could see.
    REQUIRE(centurion::host::add_agent_activity(**extensions).has_value());
    base_ = centurion::host::runtime_options(root_ / "centurion.db", std::move(*extensions));
    REQUIRE(cli({"db", "migrate"}).code_ == 0);
  }
  installed(installed const&)                    = delete;
  auto operator=(installed const&) -> installed& = delete;
  ~installed() {
    auto ignored = std::error_code{};
    fs::remove_all(root_, ignored);
  }

  auto cli(std::vector<std::string> words) const -> ran {
    words.insert(words.begin(), {"centurion", "--database", base_.database_.path_.string()});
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
};

auto field(ran const& result, std::string_view pointer) -> std::string {
  INFO(result.out_ << result.err_);
  auto const document = engine::json::document::parse(result.out_);
  REQUIRE(document.has_value());
  auto const found = document->root().at_pointer(pointer).and_then([](engine::json::value v) { return v.get<std::string>(); });
  REQUIRE(found.has_value());
  return *found;
}

} // namespace

TEST_CASE("db backup and db restore say what they did, as text and as JSON", "[centurion][database_copy]") {
  auto const at   = installed{};
  auto const made = at.cli({"--json", "db", "backup"});
  INFO(made.out_ << made.err_);
  REQUIRE(made.code_ == 0);
  CHECK(field(made, "/format") == "centurion.db-backup.v1");
  CHECK(field(made, "/kind") == "backup");
  CHECK(field(made, "/files/0/name") == "engine.db");
  auto const folder = field(made, "/folder");
  CHECK(folder == (at.root_ / "backups" / "centurion.db" / "000001").string());

  auto const checked = at.cli({"--json", "db", "restore", "--check"});
  INFO(checked.out_ << checked.err_);
  REQUIRE(checked.code_ == 0);
  CHECK(field(checked, "/chosen") == folder);
  CHECK(field(checked, "/backups/0/version") == field(made, "/version"));

  // The backup is of this version, so nothing is asked.
  auto const put = at.cli({"--json", "db", "restore"});
  INFO(put.out_ << put.err_);
  REQUIRE(put.code_ == 0);
  CHECK(field(put, "/format") == "centurion.db-restore.v1");
  CHECK(field(put, "/set_aside") == (at.root_ / "backups" / "centurion.db" / "000002").string());
  CHECK(put.out_.contains(R"("done":true)"));
  auto const listed = at.cli({"bundle", "list"});
  INFO(listed.out_ << listed.err_);
  CHECK(listed.code_ == 0);
}

TEST_CASE("a command writes its version into the store before it opens the database", "[centurion][database_copy]") {
  auto const at   = installed{};
  auto const last = [&] { return field(at.cli({"--json", "db", "backup"}), "/version"); };
  auto const own  = at.cli({"version"}).out_;
  auto const mine = last();
  CHECK(own.contains(mine));
  auto const other = [&] {
    auto* open = static_cast<sqlite3*>(nullptr);
    REQUIRE(sqlite3_open((at.root_ / "centurion-store.db").c_str(), &open) == SQLITE_OK);
    REQUIRE(sqlite3_exec(open, "DELETE FROM version_uses; INSERT INTO version_uses (version) VALUES ('0.1.0')", nullptr, nullptr,
                         nullptr) == SQLITE_OK);
    sqlite3_close(open);
  };
  // Commands that write the engine database; each fails or not, but records first.
  for (auto const& words : std::vector<std::vector<std::string>>{{"db", "migrate"},
                                                                 {"run", "cancel", "none"},
                                                                 {"run", "prune-effects", "none"},
                                                                 {"bundle", "retire", "none"},
                                                                 {"grant", "remove", "none"}}) {
    INFO(words.front() << " " << words.at(1));
    other();
    CHECK(last() == "0.1.0");
    static_cast<void>(at.cli(words));
    CHECK(last() == mine);
  }
  // What only reads, or looks after the daemon or the backups, writes nothing.
  for (auto const& words : std::vector<std::vector<std::string>>{{"run", "list"},
                                                                 {"bundle", "list"},
                                                                 {"actor", "list"},
                                                                 {"version"},
                                                                 {"workflow", "changes"},
                                                                 {"serve", "status"},
                                                                 {"serve", "stop"},
                                                                 {"db", "status"},
                                                                 {"db", "restore", "--check"},
                                                                 {"run", "--help"}}) {
    INFO(words.front() << " " << words.at(words.size() - 1));
    other();
    static_cast<void>(at.cli(words));
    CHECK(last() == "0.1.0");
  }
}

TEST_CASE("a backup of another version is put back only after a yes", "[centurion][database_copy]") {
  auto const at   = installed{};
  auto*      open = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open((at.root_ / "centurion-store.db").c_str(), &open) == SQLITE_OK);
  static_cast<void>(at.cli({"run", "list"}));
  REQUIRE(sqlite3_exec(open, "DELETE FROM version_uses; INSERT INTO version_uses (version) VALUES ('0.1.0')", nullptr, nullptr,
                       nullptr) == SQLITE_OK);
  sqlite3_close(open);
  REQUIRE(at.cli({"db", "backup"}).code_ == 0);
  auto const aside = at.root_ / "backups" / "centurion.db" / "000002";

  auto asked  = std::string{};
  auto answer = std::optional<std::string>{};
  app::set_restore_prompt([&](std::string_view question) {
    asked = question;
    return answer;
  });
  // Nobody to ask, then a no.
  for (auto const& given : {std::optional<std::string>{}, std::optional<std::string>{"y"}}) {
    answer             = given;
    auto const refused = at.cli({"db", "restore"});
    CHECK(refused.code_ == 1);
    CHECK(refused.err_.starts_with("error: unconfirmed: This backup is from 0.1.0, but this is Centurion "));
    CHECK_FALSE(fs::exists(aside));
  }
  CHECK(asked.starts_with("This backup is from 0.1.0"));
  answer = "yes";
  CHECK(at.cli({"db", "restore"}).code_ == 0);
  CHECK(fs::exists(aside));
  asked.clear();
  CHECK(at.cli({"db", "restore", "--yes"}).code_ == 0);
  CHECK(asked.empty());
  app::set_restore_prompt({});
}

TEST_CASE("when several backups are kept, none is taken without being named", "[centurion][database_copy]") {
  auto const at = installed{};
  CHECK(at.cli({"db", "restore"}).err_.starts_with("error: no_backup: "));
  // Two versions, so both backups are kept.
  auto* open = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open((at.root_ / "centurion-store.db").c_str(), &open) == SQLITE_OK);
  static_cast<void>(at.cli({"run", "list"}));
  REQUIRE(sqlite3_exec(open, "DELETE FROM version_uses; INSERT INTO version_uses (version) VALUES ('0.1.0')", nullptr, nullptr,
                       nullptr) == SQLITE_OK);
  sqlite3_close(open);
  REQUIRE(at.cli({"db", "backup"}).code_ == 0);
  static_cast<void>(at.cli({"db", "migrate"}));
  auto const second = at.cli({"db", "backup"});
  CHECK(second.out_.contains("kept " + (at.root_ / "backups" / "centurion.db" / "000001").string() + ": "));
  auto const folder  = at.root_ / "backups" / "centurion.db";
  auto const refused = at.cli({"db", "restore", "--yes"});
  CHECK(refused.code_ == 1);
  CHECK(refused.err_.starts_with("error: several: "));
  CHECK(refused.err_.contains((folder / "000001").string()));
  CHECK(refused.err_.contains((folder / "000002").string()));
  CHECK_FALSE(fs::exists(folder / "000003"));
  CHECK(at.cli({"--json", "db", "restore", "--check"}).out_.contains(R"("chosen":null)"));
  // The older one is of another version: it is put back when named and agreed to.
  CHECK(at.cli({"db", "restore", "--from", (folder / "000001").string()}).err_.starts_with("error: unconfirmed: "));
  CHECK(at.cli({"db", "restore", "--from", (folder / "000001").string(), "--yes"}).code_ == 0);
}

TEST_CASE("db backup says which older backup it removed", "[centurion][database_copy]") {
  auto const at = installed{};
  REQUIRE(at.cli({"db", "backup"}).code_ == 0);
  auto const first  = (at.root_ / "backups" / "centurion.db" / "000001").string();
  auto const second = at.cli({"db", "backup"});
  CHECK(second.code_ == 0);
  CHECK(second.out_.contains("removed " + first + ", which this backup replaces"));
  CHECK_FALSE(fs::exists(first));
  auto const third = at.cli({"--json", "db", "backup"});
  CHECK(field(third, "/format") == "centurion.db-backup.v1");
  CHECK(third.err_.contains("removed "));
  auto const folder = (at.root_ / "backups" / "centurion.db" / "000002").string();
  CHECK(field(third, "/removed/0/folder") == folder);
  CHECK(field(third, "/removed/0/version") == field(third, "/version"));
  CHECK_FALSE(field(third, "/removed/0/made").empty());
  CHECK(third.out_.contains(R"("kept":[])"));
  // One that the newer does not replace is named with the reason.
  auto const stands = (at.root_ / "backups" / "centurion.db" / "000003").string();
  std::ofstream{fs::path{stands} / "engine.db", std::ios::app} << "x";
  auto const fourth = at.cli({"--json", "db", "backup"});
  INFO(fourth.out_);
  CHECK(fourth.out_.contains(R"("removed":[])"));
  CHECK(field(fourth, "/kept/0/folder") == stands);
  CHECK_FALSE(field(fourth, "/kept/0/version").empty());
  CHECK_FALSE(field(fourth, "/kept/0/made").empty());
  CHECK_FALSE(field(fourth, "/kept/0/reason").empty());
}

TEST_CASE("db backup names a file that was not there", "[centurion][database_copy]") {
  auto const at = installed{};
  fs::remove(at.root_ / "centurion-store.db");
  auto const made = at.cli({"db", "backup"});
  INFO(made.out_ << made.err_);
  CHECK(made.code_ == 0);
  CHECK(made.out_.contains(std::format("there is no file at {}", (at.root_ / "centurion-store.db").string())));
}

TEST_CASE("while a restore is unfinished, only the commands that change nothing or end it run", "[centurion][database_copy]") {
  auto const at      = installed{};
  auto const journal = fs::path{at.root_ / "centurion.db.restore.json"};
  std::ofstream{journal} << R"({"format":"centurion.db-restore-journal.v1","from":"/a/copy","for":"1.0",)"
                         << R"("set_aside":"/a/aside","standing":"2.0"})";
  for (auto const& words : std::vector<std::vector<std::string>>{
           // A daemon that is not refused ends at once, so that a missing refusal is a failure and not a wait.
           {"bundle", "list"},
           {"run", "list"},
           {"serve", "--idle-exit", "0"},
           {"--json", "grant", "list"},
           {"db", "migrate"},
           // Where an option stands, and what its value is, change nothing.
           {"db", "--json", "migrate"},
           {"db", "status"},
           {"db", "backup"},
           {"run", "start", "first", "--key", "--help"},
           {"run", "start", "first", "--key", "-h", "--local"}}) {
    auto const refused = at.cli(words);
    INFO(refused.out_ << refused.err_);
    CHECK(refused.code_ == 1);
    CHECK(refused.err_.starts_with("error: unfinished: A restore is unfinished"));
    auto const named = std::format("`centurion --database {} db restore", at.base_.database_.path_.string());
    CHECK(refused.err_.contains("Finish it with " + named + "`"));
    CHECK(refused.err_.contains(named + " --from /a/aside"));
  }
  for (auto const& words : std::vector<std::vector<std::string>>{{"version"},
                                                                 {"serve", "status"},
                                                                 {"serve", "--json", "status"},
                                                                 {"serve", "stop"},
                                                                 {"bundle", "list", "--help"},
                                                                 {"db", "migrate", "-h"}}) {
    auto const allowed = at.cli(words);
    INFO(allowed.out_ << allowed.err_);
    CHECK(allowed.code_ == 0);
  }
  CHECK(field(at.cli({"--json", "db", "restore", "--status"}), "/unfinished/from") == "/a/copy");
  fs::remove(journal);
  CHECK(at.cli({"--json", "db", "restore", "--status"}).out_.contains(R"("unfinished":null)"));
  CHECK(at.cli({"bundle", "list"}).code_ == 0);
}

TEST_CASE("db restore refuses options that do not go together", "[centurion][database_copy]") {
  auto const at = installed{};
  for (auto const& words : std::vector<std::vector<std::string>>{{"db", "restore", "--status", "--from", "x"},
                                                                 {"db", "restore", "--status", "--check"}}) {
    auto const result = at.cli(words);
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 2);
  }
}

TEST_CASE("a daemon serving the database refuses a restore by any of its names", "[centurion][database_copy]") {
  auto const at     = installed{};
  auto const real   = at.root_ / "centurion.db";
  auto const folder = at.root_ / "backups" / "centurion.db" / "000001";
  REQUIRE(at.cli({"db", "backup"}).code_ == 0);
  fs::create_directory(at.root_ / "one");
  fs::create_directory(at.root_ / "two");
  fs::create_symlink(real, at.root_ / "one" / "link.db");
  fs::create_symlink(real, at.root_ / "two" / "link.db");
  auto const inode = [&] {
    struct ::stat found{};
    REQUIRE(::stat(real.c_str(), &found) == 0);
    return found.st_ino;
  };
  // The store is beside the database's own name, which a link in another folder does not say.
  REQUIRE(::setenv("CENTURION_STORE", (at.root_ / "centurion-store.db").c_str(), 1) == 0);
  for (auto const& served : {real, at.root_ / "two" / "link.db"}) {
    INFO(served);
    auto const output = (at.root_ / "daemon.log").string();
    auto       words  = std::vector<std::string>{CENTURIOND_BIN, "--database", served.string(), "--idle-exit", "60s"};
    auto       argv   = std::vector<char*>{};
    for (auto& word : words) {
      argv.push_back(word.data());
    }
    argv.push_back(nullptr);
    auto actions = ::posix_spawn_file_actions_t{};
    REQUIRE(::posix_spawn_file_actions_init(&actions) == 0);
    REQUIRE(::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600) == 0);
    REQUIRE(::posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO) == 0);
    auto child = ::pid_t{};
    REQUIRE(::posix_spawn(&child, CENTURIOND_BIN, &actions, nullptr, argv.data(), environ) == 0);
    ::posix_spawn_file_actions_destroy(&actions);
    struct ended {
      ::pid_t pid_;
      ~ended() {
        ::kill(pid_, SIGTERM);
        auto status = 0;
        ::waitpid(pid_, &status, 0);
      }
    } const stop{child};
    auto up = false;
    for (auto tries = 0; tries < 200 && !up; ++tries) {
      std::this_thread::sleep_for(std::chrono::milliseconds{50});
      up = at.cli({"--database", served.string(), "serve", "status"}).out_.contains("pid ");
    }
    REQUIRE(up);
    auto const before = inode();
    for (auto const& name : {real, at.root_ / "one" / "link.db", at.root_ / "two" / "link.db"}) {
      INFO(name);
      auto const put = at.cli({"--database", name.string(), "db", "restore", "--from", folder.string(), "--yes"});
      INFO(put.out_ << put.err_);
      CHECK(put.code_ == 1);
      CHECK(put.err_.starts_with("error: busy: "));
      auto const copied = at.cli({"--database", name.string(), "db", "backup"});
      CHECK(copied.err_.starts_with("error: busy: "));
    }
    CHECK(inode() == before);
    CHECK_FALSE(fs::exists(folder.parent_path() / "000002"));
    CHECK(at.cli({"--database", served.string(), "bundle", "list"}).code_ == 0);
  }
  ::unsetenv("CENTURION_STORE");
}

namespace {

auto slurp(fs::path const& path) -> std::string {
  auto file = std::ifstream{path, std::ios::binary};
  return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

// Every file of a home but the locks, with its bytes. SQLite's index of a log, and a log with nothing in it, which a
// connection that only reads leaves behind, hold no data.
auto bytes_in(fs::path const& root) -> std::map<std::string, std::string> {
  auto out = std::map<std::string, std::string>{};
  for (auto const& each : fs::recursive_directory_iterator{root}) {
    auto const name = each.path().filename().string();
    if (each.is_regular_file() && each.path().extension() != ".lock" && !name.ends_with("-shm") &&
        !(name.ends_with("-wal") && each.file_size() == 0)) {
      out.emplace(fs::relative(each.path(), root).string(), slurp(each.path()));
    }
  }
  return out;
}

// Puts one of the two databases of a 0.4.0 home at @p to.
auto load_0_4_0(fs::path const& database, fs::path const& to, std::string_view script) -> void {
  for (auto const* suffix : {"", "-wal", "-shm"}) {
    fs::remove(to.string() + suffix);
  }
  auto text = slurp(fs::path{CENTURION_HOME_040} / script);
  if (auto const at_path = text.find("@DATABASE@"); at_path != std::string::npos) {
    text.replace(at_path, std::string_view{"@DATABASE@"}.size(), database.string());
  }
  auto* open = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open(to.c_str(), &open) == SQLITE_OK);
  REQUIRE(sqlite3_exec(open, text.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_exec(open, "PRAGMA journal_mode = wal", nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(open);
}

auto put_store_0_4_0(installed const& at) -> void {
  load_0_4_0(at.root_ / "centurion.db", at.root_ / "centurion-store.db", "store.sql");
}

// Puts a home as the released 0.4.0 left it, with two finished runs, in place of @p at's. Gives one run's id.
auto put_0_4_0(installed const& at) -> std::string {
  auto const database = at.root_ / "centurion.db";
  load_0_4_0(database, database, "engine.sql");
  put_store_0_4_0(at);
  auto* open = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open_v2(("file:" + database.string() + "?immutable=1").c_str(), &open, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI,
                          nullptr) == SQLITE_OK);
  auto run = std::string{};
  REQUIRE(sqlite3_exec(
              open, "SELECT id FROM workflow_runs LIMIT 1",
              [](void* into, int, char** values, char**) {
                *static_cast<std::string*>(into) = values[0];
                return 0;
              },
              &run, nullptr) == SQLITE_OK);
  sqlite3_close(open);
  return run;
}

// The command paths of the surface file that have no command below them.
auto leaves() -> std::vector<std::string> {
  auto all  = std::vector<std::string>{};
  auto text = std::istringstream{slurp(CENTURION_SURFACE)};
  for (auto line = std::string{}; std::getline(text, line);) {
    if (line.starts_with("command ") && !line.contains('[')) {
      all.push_back(line.substr(8));
    }
  }
  auto out = all;
  std::erase_if(out, [&](std::string const& path) {
    return std::ranges::any_of(all, [&](std::string const& other) { return other.starts_with(path + " "); });
  });
  return out;
}

// The commands that write the engine database. Any other leaves an older home as it is, byte for byte.
auto const writing = std::set<std::string>{
    "actor add",     "actor grant", "actor revoke",      "annotate send", "bundle install",     "bundle publish",
    "bundle retire", "db backup",   "db migrate",        "db restore",    "delivery start",     "gate answer",
    "gate approve",  "gate reject", "grant carry",       "grant remove",  "interaction answer", "pool run",
    "run cancel",    "run pause",   "run prune-effects", "run resume",    "run signal",         "run start",
    "script run",    "serve",       "spec ready",        "steer",         "workflow install"};

auto arguments(installed const& at, std::string const& run, fs::path const& script)
    -> std::map<std::string, std::vector<std::string>> {
  return {{"annotate history", {run}},
          {"annotate list", {run}},
          {"annotate show", {run}},
          {"definition modules", {run}},
          {"plan show", {run}},
          {"pr show", {run}},
          {"recording export", {run}},
          {"request show", {run}},
          {"review show", {run}},
          {"run effects", {run}},
          {"run export", {run}},
          {"run history", {run}},
          {"run metrics", {run}},
          {"run replay", {run}},
          {"run show", {run}},
          {"run watch", {run}},
          {"turn progress", {run}},
          {"workspace history", {run}},
          {"gate list", {run}},
          {"script check", {script.string()}},
          {"workflow check", {at.root_.string()}},
          {"workflow digest", {at.root_.string()}}};
}

auto words_of(std::string const& path) -> std::vector<std::string> {
  auto words = std::vector<std::string>{};
  for (auto const part : std::views::split(path, ' ')) {
    words.emplace_back(part.begin(), part.end());
  }
  return words;
}

// How many rows a query of the store gives.
auto counted(installed const& at, std::string const& sql) -> int {
  auto* open = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open((at.root_ / "centurion-store.db").c_str(), &open) == SQLITE_OK);
  auto rows = 0;
  REQUIRE(sqlite3_exec(
              open, sql.c_str(),
              [](void* into, int, char**, char**) {
                ++*static_cast<int*>(into);
                return 0;
              },
              &rows, nullptr) == SQLITE_OK);
  sqlite3_close(open);
  return rows;
}

// Runs a command and calls @p first when it first writes something.
struct calling : std::stringbuf {
  std::function<void()> first_;
  auto                  xsputn(char const* from, std::streamsize count) -> std::streamsize override {
    if (auto call = std::exchange(first_, nullptr)) {
      call();
    }
    return std::stringbuf::xsputn(from, count);
  }
  auto overflow(int_type value) -> int_type override {
    if (auto call = std::exchange(first_, nullptr)) {
      call();
    }
    return std::stringbuf::overflow(value);
  }
};

} // namespace

TEST_CASE("every command says what it does with the database, and no other does", "[centurion][database_copy]") {
  auto listed = std::set<std::string>{};
  for (auto const& each : centurion::daemon::command_uses()) {
    CHECK(listed.emplace(each.command_).second);
  }
  auto tree = std::set<std::string>{};
  for (auto const& path : leaves()) {
    tree.insert(path);
  }
  CHECK(listed == tree);
}

TEST_CASE("no reading command migrates a store that is behind", "[centurion][database_copy]") {
  auto const at     = installed{};
  auto const run    = put_0_4_0(at);
  auto const script = at.root_ / "done.lua";
  std::ofstream{script} << "workflow.complete('{}')\n";
  // The engine's database is current; only the store is that of 0.4.0.
  REQUIRE(at.cli({"db", "migrate"}).code_ == 0);
  auto const args = arguments(at, run, script);
  for (auto const& each : centurion::daemon::command_uses()) {
    if (each.use_ != centurion::daemon::database_use::reads) {
      continue;
    }
    auto const path = std::string{each.command_};
    INFO(path);
    static_cast<void>(put_0_4_0(at));
    REQUIRE(at.cli({"db", "migrate"}).code_ == 0);
    // `db migrate` brought the store along; put that of 0.4.0 back.
    put_store_0_4_0(at);
    auto words = words_of(path);
    if (auto const given = args.find(path); given != args.end()) {
      words.insert(words.end(), given->second.begin(), given->second.end());
    }
    if (path == "actor list") {
      words.emplace_back("--local");
    }
    auto const result = at.cli(words);
    INFO(result.out_ << result.err_);
    CHECK(counted(at, "SELECT 1 FROM sqlite_master WHERE name = 'version_uses'") == 0);
  }
}

TEST_CASE("a reader migrates nothing while something holds or looks at the daemon's lock", "[centurion][database_copy]") {
  auto const at       = installed{};
  auto const database = at.root_ / "centurion.db";
  struct holder {
    std::string_view who_;
    int              how_;
  };
  for (auto const holder : {holder{"a backup", LOCK_EX}, holder{"another command that probes", LOCK_SH},
                            holder{"a daemon that is starting", LOCK_EX}}) {
    INFO(holder.who_);
    auto const run    = put_0_4_0(at);
    auto const script = at.root_ / "done.lua";
    std::ofstream{script} << "workflow.complete('{}')\n";
    auto const engine = slurp(database);
    auto const store  = slurp(at.root_ / "centurion-store.db");
    auto const lock   = ::open((database.string() + ".serve.lock").c_str(), O_RDWR | O_CREAT, 0600);
    REQUIRE(lock >= 0);
    REQUIRE(::flock(lock, holder.how_ | LOCK_NB) == 0);
    auto const listed = at.cli({"run", "list"});
    CHECK(listed.code_ == 1);
    CHECK(listed.err_.contains("older_database"));
    auto const args = arguments(at, run, script);
    for (auto const& each : centurion::daemon::command_uses()) {
      if (each.use_ != centurion::daemon::database_use::reads) {
        continue;
      }
      auto const path = std::string{each.command_};
      INFO(path);
      auto words = words_of(path);
      if (auto const given = args.find(path); given != args.end()) {
        words.insert(words.end(), given->second.begin(), given->second.end());
      }
      if (path == "actor list") {
        words.emplace_back("--local");
      }
      static_cast<void>(at.cli(words));
      CHECK(slurp(database) == engine);
      CHECK(slurp(at.root_ / "centurion-store.db") == store);
    }
    ::close(lock);
  }
}

TEST_CASE("a reader's opening cannot migrate, whatever was asked before it", "[centurion][database_copy]") {
  auto const at = installed{};
  static_cast<void>(put_0_4_0(at));
  auto const database     = at.root_ / "centurion.db";
  auto const engine       = slurp(database);
  auto const argv         = std::array{"centurion", "--database", database.c_str(), "run", "list"};
  auto const reads        = centurion::daemon::reading_scope{argv, "run list"};
  auto       options      = at.base_;
  options.database_.path_ = database;
  auto const host         = centurion::daemon::open_runtime(options);
  REQUIRE_FALSE(host.has_value());
  CHECK(host.error().code() == engine::runtime::error_code::schema_older);
  CHECK(std::string{host.error().message()}.contains("older_database"));
  CHECK(std::string{host.error().message()}.contains("db backup"));
  CHECK(slurp(database) == engine);
}

TEST_CASE("every reading command works on a database only the migrator has written", "[centurion][database_copy]") {
  auto const at     = installed{};
  auto const run    = put_0_4_0(at);
  auto const script = at.root_ / "done.lua";
  std::ofstream{script} << "workflow.complete('{}')\n";
  REQUIRE(at.cli({"db", "migrate"}).code_ == 0);
  // No activity contract is recorded, as after `db migrate` on a new home.
  auto const database = at.root_ / "centurion.db";
  auto*      raw      = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open(database.c_str(), &raw) == SQLITE_OK);
  REQUIRE(sqlite3_exec(raw, "PRAGMA foreign_keys = OFF; DELETE FROM activity_contracts", nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(raw);
  auto const engine = slurp(database);
  auto const args   = arguments(at, run, script);
  for (auto const& each : centurion::daemon::command_uses()) {
    if (each.use_ != centurion::daemon::database_use::reads) {
      continue;
    }
    auto const path = std::string{each.command_};
    INFO(path);
    auto words = words_of(path);
    if (auto const given = args.find(path); given != args.end()) {
      words.insert(words.end(), given->second.begin(), given->second.end());
    }
    if (path == "actor list") {
      words.emplace_back("--local");
    }
    auto const result = at.cli(words);
    INFO(result.out_ << result.err_);
    CHECK_FALSE(result.err_.contains("readonly"));
    CHECK_FALSE(result.err_.contains("reading only"));
    CHECK_FALSE(result.err_.contains("older_database"));
    CHECK(slurp(database) == engine);
    // A write may still lie in the log, where the file's bytes don't show it: ask SQLite.
    auto* open = static_cast<sqlite3*>(nullptr);
    REQUIRE(sqlite3_open(database.c_str(), &open) == SQLITE_OK);
    auto recorded = 0;
    REQUIRE(sqlite3_exec(
                open, "SELECT 1 FROM activity_contracts",
                [](void* into, int, char**, char**) {
                  ++*static_cast<int*>(into);
                  return 0;
                },
                &recorded, nullptr) == SQLITE_OK);
    sqlite3_close(open);
    CHECK(recorded == 0);
  }
  CHECK(at.cli({"run", "list", "--all"}).out_.contains(run));
}

TEST_CASE("the words for an older database name the database they were asked about", "[centurion][database_copy]") {
  auto const at = installed{};
  static_cast<void>(put_0_4_0(at));
  auto const listed = at.cli({"run", "list"});
  auto const named  = std::format("centurion --database {} db ", at.base_.database_.path_.string());
  CHECK(listed.err_.contains(named + "backup"));
  CHECK(listed.err_.contains(named + "migrate"));
}

TEST_CASE("a command beside a restore refuses, and a restore beside a command does", "[centurion][database_copy]") {
  namespace copies = centurion::host::database_copy;
  auto const at    = installed{};
  auto const run   = put_0_4_0(at);
  REQUIRE(at.cli({"db", "migrate"}).code_ == 0);
  REQUIRE(at.cli({"db", "backup"}).code_ == 0);
  auto const files = copies::select(at.root_ / "centurion.db");
  REQUIRE(files.has_value());
  auto const folder = at.root_ / "backups" / "centurion.db" / "000001";

  // Held at its first step: nothing is written yet, so only the lock can tell.
  auto       looked   = 0;
  auto const probe    = copies::probes{.free_ = {}, .reached_ = [&](std::string_view step) {
                                      if (step != "set-aside") {
                                        return true;
                                      }
                                      for (auto const& words :
                                           std::vector<std::vector<std::string>>{{"run", "show", run}, {"run", "cancel", run}}) {
                                        auto const beside = at.cli(words);
                                        ++looked;
                                        CHECK(beside.code_ == 1);
                                        CHECK(beside.err_.contains("a restore is at work"));
                                      }
                                      return true;
                                       }};
  auto const restored = copies::restore(*files, folder, "9.0", {}, probe);
  REQUIRE(restored.has_value());
  CHECK(looked == 2);

  auto application = app::make_application(at.base_, engine::commands::daemon_mode::join);
  REQUIRE(application.has_value());
  auto out_buffer   = calling{};
  auto tried        = false;
  out_buffer.first_ = [&] {
    tried             = true;
    auto const during = copies::restore(*files, folder, "9.0", {}, {});
    REQUIRE_FALSE(during.has_value());
    CHECK(during.error().code_ == copies::code::busy);
  };
  auto       out      = std::ostream{&out_buffer};
  auto       err      = std::ostringstream{};
  auto const database = at.base_.database_.path_.string();
  auto const words    = std::array<char const*, 6>{"centurion", "--database", database.c_str(), "run", "show", run.c_str()};
  CHECK(application->run(words, out, err) == 0);
  CHECK(tried);
}

TEST_CASE("a database given as a file: URI is refused, and a store elsewhere leaves no older label behind",
          "[centurion][database_copy]") {
  auto const at  = installed{};
  auto const uri = "file:" + at.base_.database_.path_.string();
  auto const as  = at.cli({"--database", uri, "run", "list"});
  CHECK(as.code_ == 1);
  CHECK(as.err_.contains("database_uri"));

  REQUIRE(counted(at, "SELECT 1 FROM version_uses") == 1);
  auto* open = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open((at.root_ / "centurion-store.db").c_str(), &open) == SQLITE_OK);
  REQUIRE(sqlite3_exec(open, "DELETE FROM version_uses", nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(open);
  REQUIRE(::setenv("CENTURION_STORE", (at.root_ / "elsewhere.db").c_str(), 1) == 0);
  static_cast<void>(at.cli({"run", "cancel", "none"}));
  REQUIRE(::unsetenv("CENTURION_STORE") == 0);
  CHECK(counted(at, "SELECT 1 FROM version_uses") == 1);
}

TEST_CASE("db restore names the backups it will not take by itself", "[centurion][database_copy]") {
  auto const at = installed{};
  REQUIRE(at.cli({"db", "backup"}).code_ == 0);
  auto const folder = at.root_ / "backups" / "centurion.db" / "000001";
  auto       text   = slurp(folder / "copy.json");
  auto const from   = text.find(R"("version":")") + 11;
  text.replace(from, text.find('"', from) - from, "unknown");
  std::ofstream{folder / "copy.json"} << text;
  auto const put = at.cli({"db", "restore"});
  CHECK(put.code_ == 1);
  CHECK(put.err_.contains(folder.string() + ": which Centurion it is for is not known"));
  CHECK(put.err_.contains("--from"));
  auto const kept = at.cli({"db", "backup"});
  CHECK(kept.out_.contains("to delete a kept backup, remove its folder"));
}

TEST_CASE("a command that does not write leaves a 0.4.0 home byte for byte", "[centurion][database_copy]") {
  auto const at     = installed{};
  auto const run    = put_0_4_0(at);
  auto const script = at.root_ / "done.lua";
  std::ofstream{script} << "workflow.complete('{}')\n";
  auto const before = bytes_in(at.root_);
  auto const args   = arguments(at, run, script);
  for (auto const& path : leaves()) {
    if (writing.contains(path)) {
      continue;
    }
    INFO(path);
    auto words = std::vector<std::string>{};
    for (auto const part : std::views::split(path, ' ')) {
      words.emplace_back(part.begin(), part.end());
    }
    if (auto const given = args.find(path); given != args.end()) {
      words.insert(words.end(), given->second.begin(), given->second.end());
    }
    auto const result = at.cli(words);
    INFO(result.out_ << result.err_);
    auto const after = bytes_in(at.root_);
    CHECK(after == before);
    if (after != before) {
      static_cast<void>(put_0_4_0(at));
    }
  }
  // One that would have to change the database to read it says so.
  auto const listed = at.cli({"run", "list"});
  CHECK(listed.code_ == 1);
  CHECK(listed.err_.contains("db backup"));
  CHECK(listed.err_.contains("db migrate"));
  // The backup of it is 0.4.0's.
  CHECK(field(at.cli({"--json", "db", "backup"}), "/version") == "0.4.0");
}

// What an older Centurion reads of the two databases: the runs, their events and the migrations applied.
auto seen(installed const& at) -> std::string {
  auto       out = std::string{};
  auto const ask = [&](fs::path const& file, char const* sql) {
    auto* open = static_cast<sqlite3*>(nullptr);
    REQUIRE(sqlite3_open_v2(file.c_str(), &open, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_exec(
                open, sql,
                [](void* into, int count, char** values, char**) {
                  for (auto at = 0; at < count; ++at) {
                    *static_cast<std::string*>(into) += std::string{values[at] != nullptr ? values[at] : ""} + "|";
                  }
                  return 0;
                },
                &out, nullptr) == SQLITE_OK);
    sqlite3_close(open);
  };
  auto const database = fs::path{at.base_.database_.path_};
  ask(database, "SELECT id, status FROM workflow_runs ORDER BY id");
  ask(database, "SELECT run_id, count(*) FROM workflow_events GROUP BY run_id ORDER BY run_id");
  ask(database, "SELECT max(version) FROM _engine_migrations");
  ask(at.root_ / "centurion-store.db", "SELECT max(version) FROM _centurion_migrations");
  return out;
}

TEST_CASE("from a 0.4.0 home the check, a backup, a new daemon and a restore lead back to what 0.4.0 reads",
          "[centurion][database_copy]") {
  auto const at = installed{};
  static_cast<void>(put_0_4_0(at));
  auto const was    = seen(at);
  auto const before = bytes_in(at.root_);

  auto const checked = at.cli({"--json", "workflow", "check", "--installed"});
  INFO(checked.out_ << checked.err_);
  CHECK(checked.code_ == 0);
  CHECK(bytes_in(at.root_) == before);

  auto const backed = at.cli({"--json", "db", "backup"});
  INFO(backed.out_ << backed.err_);
  REQUIRE(backed.code_ == 0);
  CHECK(field(backed, "/version") == "0.4.0");

  auto application = centurion::daemon::make_application(at.base_);
  REQUIRE(application.has_value());
  auto const database = at.base_.database_.path_.string();
  auto const words    = std::array<char const*, 5>{"centuriond", "--database", database.c_str(), "--idle-exit", "1s"};
  auto const full     = centurion::daemon::serve_arguments(words);
  auto       argv     = std::vector<char const*>{};
  for (auto const& word : full) {
    argv.push_back(word.c_str());
  }
  auto out = std::ostringstream{};
  auto err = std::ostringstream{};
  REQUIRE(application->run(argv, out, err) == 0);
  CHECK(seen(at) != was);

  auto const restored = at.cli({"db", "restore", "--yes"});
  INFO(restored.out_ << restored.err_);
  REQUIRE(restored.code_ == 0);
  CHECK(seen(at) == was);
}

TEST_CASE("a database a daemon creates is recorded from its start", "[centurion][database_copy]") {
  auto const at = installed{};
  for (auto const* name : {"centurion.db", "centurion-store.db"}) {
    for (auto const* suffix : {"", "-wal", "-shm"}) {
      fs::remove(at.root_ / (std::string{name} + suffix));
    }
  }
  auto application = centurion::daemon::make_application(at.base_);
  REQUIRE(application.has_value());
  auto const database = at.base_.database_.path_.string();
  auto const words    = std::array<char const*, 5>{"centuriond", "--database", database.c_str(), "--idle-exit", "1s"};
  auto       out      = std::ostringstream{};
  auto       err      = std::ostringstream{};
  auto const full     = centurion::daemon::serve_arguments(words);
  auto       argv     = std::vector<char const*>{};
  for (auto const& word : full) {
    argv.push_back(word.c_str());
  }
  auto const code = application->run(argv, out, err);
  INFO(err.str());
  REQUIRE(code == 0);
  auto const version = field(at.cli({"--json", "db", "backup"}), "/version");
  CHECK(at.cli({"version"}).out_.contains(version));
}

TEST_CASE("actor list on an older database without a store makes none", "[centurion][database_copy]") {
  auto const at = installed{};
  static_cast<void>(put_0_4_0(at));
  auto const database = at.root_ / "centurion.db";
  auto const store    = at.root_ / "centurion-store.db";
  for (auto const* suffix : {"", "-wal", "-shm"}) {
    fs::remove(store.string() + suffix);
  }
  auto const engine = slurp(database);
  auto const listed = at.cli({"actor", "list", "--local"});
  CHECK(listed.code_ == 1);
  CHECK(listed.err_.contains("older_database"));
  CHECK_FALSE(fs::exists(store));
  CHECK(slurp(database) == engine);
}

TEST_CASE("a daemon records its version before it migrates the store", "[centurion][database_copy]") {
  auto const at    = installed{};
  auto const store = at.root_ / "centurion-store.db";
  auto*      raw   = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open(store.c_str(), &raw) == SQLITE_OK);
  // A migration still to run, which fails: as a daemon killed in the middle of one that a later version adds.
  REQUIRE(sqlite3_exec(raw,
                       "DELETE FROM version_uses; DELETE FROM _centurion_migrations WHERE version = "
                       "(SELECT max(version) FROM _centurion_migrations)",
                       nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(raw);
  auto application = centurion::daemon::make_application(at.base_);
  REQUIRE(application.has_value());
  auto const database = at.base_.database_.path_.string();
  auto const words    = std::array<char const*, 5>{"centuriond", "--database", database.c_str(), "--idle-exit", "1s"};
  auto const full     = centurion::daemon::serve_arguments(words);
  auto       argv     = std::vector<char const*>{};
  for (auto const& word : full) {
    argv.push_back(word.c_str());
  }
  auto out = std::ostringstream{};
  auto err = std::ostringstream{};
  CHECK(application->run(argv, out, err) != 0);
  CHECK(counted(at, "SELECT 1 FROM version_uses") == 1);
}

TEST_CASE("db restore --check says what stands and fails when nothing can be put back", "[centurion][database_copy]") {
  auto const at   = installed{};
  auto const none = at.cli({"--json", "db", "restore", "--check"});
  CHECK(none.code_ == 1);
  CHECK(none.out_.contains(R"("sound":false)"));
  CHECK(none.out_.contains(R"("standing":"sound")"));
  REQUIRE(at.cli({"db", "backup"}).code_ == 0);
  auto const folder = at.root_ / "backups" / "centurion.db" / "000001";
  CHECK(at.cli({"db", "restore", "--check"}).code_ == 0);
  std::ofstream{folder / "engine.db", std::ios::app} << "x";
  auto const bad = at.cli({"--json", "db", "restore", "--check"});
  CHECK(bad.code_ == 1);
  CHECK(bad.out_.contains(R"("standing":"sound")"));
  auto const named = at.cli({"--json", "db", "restore", "--check", "--from", folder.string()});
  CHECK(named.code_ == 1);
  CHECK(named.out_.contains(R"("sound":false)"));
  // With nothing standing there is no version of it: a caller must not take a new install for an older Centurion's.
  for (auto const* file : {"centurion.db", "centurion-store.db"}) {
    for (auto const* suffix : {"", "-wal", "-shm"}) {
      fs::remove(at.root_ / (std::string{file} + suffix));
    }
  }
  auto const empty = at.cli({"--json", "db", "restore", "--check"});
  CHECK(empty.out_.contains(R"("standing":"none")"));
  CHECK(empty.out_.contains(R"("standing_version":null)"));
}
