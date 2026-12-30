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
import centurion.engine.async;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.host;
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
    words.insert(words.begin(), {"centurion", "--database", base_.database_.path_});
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
    REQUIRE(sqlite3_exec(open, "INSERT INTO version_uses (version) VALUES ('0.1.0')", nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(open);
  };
  // Every command that may open the database; each fails or not, but writes first.
  for (auto const& words : std::vector<std::vector<std::string>>{{"run", "list"},
                                                                 {"run", "show", "none"},
                                                                 {"bundle", "list"},
                                                                 {"definition", "list"},
                                                                 {"gate", "list"},
                                                                 {"actor", "list"},
                                                                 {"grant", "list"},
                                                                 {"pool", "list"},
                                                                 {"plan", "show", "none"},
                                                                 {"workspace", "history", "none"},
                                                                 {"db", "migrate"},
                                                                 {"serve", "--idle-exit", "0"}}) {
    INFO(words.front() << " " << words.at(1));
    other();
    CHECK(last() == "0.1.0");
    static_cast<void>(at.cli(words));
    CHECK(last() == mine);
  }
  // What only looks after the daemon or the backups writes nothing.
  for (auto const& words : std::vector<std::vector<std::string>>{{"version"},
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
  REQUIRE(sqlite3_exec(open, "INSERT INTO version_uses (version) VALUES ('0.1.0')", nullptr, nullptr, nullptr) == SQLITE_OK);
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
  REQUIRE(sqlite3_exec(open, "INSERT INTO version_uses (version) VALUES ('0.1.0')", nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(open);
  REQUIRE(at.cli({"db", "backup"}).code_ == 0);
  static_cast<void>(at.cli({"run", "list"}));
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
    CHECK(refused.err_.contains("Finish it with `db restore`"));
    CHECK(refused.err_.contains("db restore --from /a/aside"));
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
