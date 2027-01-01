// `db rejoin` on the command line: a home that was moved or copied. Every case works in temporary folders of its own, on
// what the released 0.3.0 program stored.
#include <catch2/catch_test_macros.hpp>

#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sqlite3.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

import centurion.cmd.centurion.application;
import centurion.engine.async;
import centurion.engine.commands;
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

auto slurp(fs::path const& path) -> std::string {
  auto in = std::ifstream{path, std::ios::binary};
  return {std::istreambuf_iterator<char>{in}, {}};
}

// Every file below @p root but the lock files.
auto bytes_in(fs::path const& root) -> std::map<std::string, std::string> {
  auto out = std::map<std::string, std::string>{};
  for (auto const& each : fs::recursive_directory_iterator{root}) {
    if (each.is_regular_file() && each.path().extension() != ".lock") {
      out.emplace(fs::relative(each.path(), root).string(), slurp(each.path()));
    }
  }
  return out;
}

auto sql(fs::path const& database, std::string const& text) -> std::vector<std::string> {
  auto* open = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open(database.c_str(), &open) == SQLITE_OK);
  auto rows = std::vector<std::string>{};
  INFO(text.substr(0, 200));
  REQUIRE(sqlite3_exec(
              open, text.c_str(),
              [](void* into, int, char** values, char**) {
                static_cast<std::vector<std::string>*>(into)->emplace_back(values[0] == nullptr ? "" : values[0]);
                return 0;
              },
              &rows, nullptr) == SQLITE_OK);
  sqlite3_close(open);
  return rows;
}

// Temporary folders: `old` holds a home as 0.3.0 left it.
struct homes {
  fs::path                       root_;
  engine::async::thread_executor executor_;

  homes() {
    static auto count = 0;
    auto const  made  = fs::temp_directory_path() / std::format("centurion-rejoin-{}-{}", ::getpid(), ++count);
    fs::remove_all(made);
    fs::create_directories(made / "old");
    root_ = fs::canonical(made);
    load("engine.sql", old_database());
    load("store.sql", root_ / "old" / "centurion-store.db");
  }
  homes(homes const&)                    = delete;
  auto operator=(homes const&) -> homes& = delete;
  ~homes() {
    auto ignored = std::error_code{};
    fs::remove_all(root_, ignored);
  }

  auto old_database() const -> fs::path {
    return root_ / "old" / "centurion.db";
  }
  auto new_database() const -> fs::path {
    return root_ / "new" / "centurion.db";
  }
  auto new_store() const -> fs::path {
    return root_ / "new" / "centurion-store.db";
  }
  auto move() const -> void {
    fs::rename(root_ / "old", root_ / "new");
  }
  auto copy() const -> void {
    fs::copy(root_ / "old", root_ / "new", fs::copy_options::recursive);
  }

  auto load(std::string_view script, fs::path const& to) const -> void {
    auto text = slurp(fs::path{CENTURION_HOME_030} / script);
    if (auto const at = text.find("@DATABASE@"); at != std::string::npos) {
      text.replace(at, std::string_view{"@DATABASE@"}.size(), old_database().string());
    }
    sql(to, text);
    sql(to, "PRAGMA journal_mode = wal");
  }

  auto cli(fs::path const& database, std::vector<std::string> words) -> ran {
    words.insert(words.begin(), {"centurion", "--database", database.string(), "--daemon", "never"});
    auto extensions = centurion::host::make_extensions(executor_);
    REQUIRE(extensions.has_value());
    REQUIRE(centurion::host::add_agent_activity(**extensions).has_value());
    auto application = app::make_application(centurion::host::runtime_options(database, std::move(*extensions)),
                                             engine::commands::daemon_mode::join);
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

  auto rejoin(bool check = false) -> ran {
    return check ? cli(new_database(), {"--json", "db", "rejoin", "--check"}) : cli(new_database(), {"--json", "db", "rejoin"});
  }
};

// Cancels every tree of runs that has not ended in @p database, as the refusal says to, each by its owner.
auto cancel_all(homes& at, fs::path const& database) -> void {
  auto const roots = sql(database, "SELECT r.id || ' ' || o.principal FROM workflow_runs r JOIN run_owners o ON o.run_id = r.id "
                                   "WHERE r.parent_run_id IS NULL AND r.status LIKE 'waiting%'");
  CHECK(roots.size() == 4);
  for (auto const& each : roots) {
    auto const space = each.find(' ');
    auto const done  = at.cli(database, {"--principal", each.substr(space + 1), "run", "cancel", each.substr(0, space)});
    INFO(done.out_ << done.err_);
    CHECK(done.code_ == 0);
  }
}

auto count(std::string_view text, std::string_view part) -> std::size_t {
  auto out = std::size_t{0};
  for (auto at = text.find(part); at != std::string_view::npos; at = text.find(part, at + 1)) {
    ++out;
  }
  return out;
}

// `CENTURION_STORE` while this lives.
struct named_store {
  explicit named_store(fs::path const& path) {
    REQUIRE(::setenv("CENTURION_STORE", path.c_str(), 1) == 0);
  }
  named_store(named_store const&)                    = delete;
  auto operator=(named_store const&) -> named_store& = delete;
  ~named_store() {
    ::unsetenv("CENTURION_STORE");
  }
};

// The built program on the new home, with a home and a folder for temporary files of its own.
auto spawn(homes const& at, std::vector<std::string> words, std::string const& output = "/dev/null") -> ::pid_t {
  words.insert(words.begin(), {CENTURION_BIN, "--database", at.new_database().string()});
  fs::create_directories(at.root_ / "tmp");
  auto vars = std::vector<std::string>{"CENTURION_HOME=" + (at.root_ / "home").string(), "TMPDIR=" + (at.root_ / "tmp").string()};
  for (auto* const* each = environ; *each != nullptr; ++each) {
    auto const text = std::string_view{*each};
    if (!text.starts_with("CENTURION_") && !text.starts_with("TMPDIR=")) {
      vars.emplace_back(text);
    }
  }
  auto argv = std::vector<char*>{};
  auto envp = std::vector<char*>{};
  for (auto& word : words) {
    argv.push_back(word.data());
  }
  for (auto& var : vars) {
    envp.push_back(var.data());
  }
  argv.push_back(nullptr);
  envp.push_back(nullptr);
  auto actions = ::posix_spawn_file_actions_t{};
  REQUIRE(::posix_spawn_file_actions_init(&actions) == 0);
  REQUIRE(::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600) == 0);
  REQUIRE(::posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO) == 0);
  auto child = ::pid_t{};
  REQUIRE(::posix_spawn(&child, CENTURION_BIN, &actions, nullptr, argv.data(), envp.data()) == 0);
  ::posix_spawn_file_actions_destroy(&actions);
  return child;
}

// Kills @p child, which this test started, and says whether the kill is what ended it.
auto kill_and_wait(::pid_t child) -> bool {
  ::kill(child, SIGKILL);
  auto status = 0;
  REQUIRE(::waitpid(child, &status, 0) == child);
  return WIFSIGNALED(status);
}

auto held(fs::path const& lock) -> bool {
  auto const open = ::open(lock.c_str(), O_RDONLY);
  if (open < 0) {
    return false;
  }
  auto const taken = ::flock(open, LOCK_SH | LOCK_NB) != 0;
  ::close(open);
  return taken;
}

auto remembered(fs::path const& store) -> std::string {
  return sql(store, "SELECT engine_database FROM store_identity").front();
}

// Runs the built program to its end, with @p home's folders, and gives everything it printed.
auto run_program(homes const& at, std::vector<std::string> words) -> ran {
  auto const output = at.root_ / "output.txt";
  auto const child  = spawn(at, std::move(words), output.string());
  auto       status = 0;
  REQUIRE(::waitpid(child, &status, 0) == child);
  REQUIRE(WIFEXITED(status));
  return {.code_ = WEXITSTATUS(status), .out_ = slurp(output), .err_ = {}};
}

// A database kept open with something in its log, so that it can only be read from a copy.
struct logged {
  sqlite3* open_{};

  explicit logged(fs::path const& database, std::string_view write = "CREATE TABLE junk (text TEXT)") {
    REQUIRE(sqlite3_open(database.c_str(), &open_) == SQLITE_OK);
    auto const text = std::format("PRAGMA wal_autocheckpoint = 0; {}", write);
    REQUIRE(sqlite3_exec(open_, text.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
  }
  logged(logged const&)                    = delete;
  auto operator=(logged const&) -> logged& = delete;
  ~logged() {
    sqlite3_close(open_);
  }
};

} // namespace

TEST_CASE("db rejoin joins the store of a moved home to its database again", "[centurion][database_rejoin]") {
  auto       at   = homes{};
  auto const runs = sql(at.old_database(), "SELECT id FROM workflow_runs WHERE status = 'waiting_signal' LIMIT 1");
  at.move();

  auto const refused = at.cli(at.new_database(), {"steer", runs.front(), "n"});
  INFO(refused.err_);
  CHECK(refused.code_ != 0);
  CHECK(refused.err_.contains("the store belongs to the engine database"));
  CHECK(refused.err_.contains(std::format("centurion --database {} db rejoin --check", at.new_database().string())));

  auto const before  = bytes_in(at.root_);
  auto const checked = at.rejoin(true);
  INFO(checked.out_ << checked.err_);
  REQUIRE(checked.code_ == 0);
  CHECK(checked.out_.contains(R"("format":"centurion.db-rejoin.v1","done":false)"));
  CHECK(checked.out_.contains(R"("state":"other_database","would":"rewrite","held":false,"refusal":null)"));
  CHECK(checked.out_.contains(R"("shared":[],"compared":false)"));
  CHECK(count(checked.out_, R"("root_run_id")") == 5); // every principal's, and the child
  CHECK(checked.out_.contains(R"("principal":"alice")"));
  CHECK(bytes_in(at.root_) == before); // no file changed or made

  auto const done = at.rejoin();
  INFO(done.out_ << done.err_);
  REQUIRE(done.code_ == 0);
  CHECK(done.out_.contains(R"("done":true)"));
  auto const again = at.rejoin();
  INFO(again.out_ << again.err_);
  CHECK(again.code_ == 0);
  CHECK(again.out_.contains(R"("done":false)"));
  CHECK(again.out_.contains(R"("state":"belongs","would":"nothing")"));
  auto const steered = at.cli(at.new_database(), {"steer", runs.front(), "n"});
  INFO(steered.err_);
  CHECK(steered.code_ == 0);
}

TEST_CASE("db rejoin refuses a copy while a run could go on in both, until it is cancelled here",
          "[centurion][database_rejoin]") {
  auto at = homes{};
  at.copy();
  auto const old     = bytes_in(at.root_ / "old");
  auto const store   = slurp(at.new_store());
  auto const refused = at.rejoin();
  INFO(refused.out_ << refused.err_);
  CHECK(refused.code_ == 1);
  CHECK(refused.out_.contains(R"("would":"refused")"));
  CHECK(refused.out_.contains(R"("code":"shared_runs")"));
  CHECK(refused.out_.contains(R"("here":"waiting_signal","there":"waiting_signal")"));
  CHECK(count(refused.out_, R"("here":)") == 5);
  CHECK(refused.err_.contains("error: shared_runs: "));
  CHECK(refused.err_.contains(
      std::format("centurion --database {} --principal alice --daemon never run cancel ", at.new_database().string())));
  CHECK(refused.err_.contains("copy it again"));
  CHECK(slurp(at.new_store()) == store);
  CHECK(bytes_in(at.root_ / "old") == old);

  cancel_all(at, at.new_database());
  CHECK(sql(at.new_database(), "SELECT id FROM workflow_runs WHERE status NOT IN ('completed', 'cancelled')").empty());
  auto const done = at.rejoin();
  INFO(done.out_ << done.err_);
  CHECK(done.code_ == 0); // still open in the old home, which is no obstacle
  CHECK(done.out_.contains(R"("done":true)"));
  CHECK(bytes_in(at.root_ / "old") == old);
}

TEST_CASE("db rejoin refuses a run that has ended in the old home and not here", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.copy();
  cancel_all(at, at.old_database());
  auto const refused = at.rejoin();
  INFO(refused.out_ << refused.err_);
  CHECK(refused.code_ == 1);
  CHECK(refused.out_.contains(R"("here":"waiting_signal","there":"cancelled")"));
}

TEST_CASE("db rejoin says why it cannot compare, and changes nothing", "[centurion][database_rejoin]") {
  auto       at     = homes{};
  auto const expect = [&](std::string_view code) {
    auto const store  = slurp(at.new_store());
    auto const result = at.rejoin();
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 1);
    CHECK(result.err_.contains(std::format("error: {}: ", code)));
    CHECK(slurp(at.new_store()) == store);
  };

  SECTION("the old database cannot be read") {
    at.copy();
    std::ofstream{at.old_database(), std::ios::trunc} << "not a database, and long enough to be taken for a damaged one\n";
    expect("old_unreadable");
  }
  SECTION("the store is of another database") {
    at.move();
    fs::remove(at.new_database());
    REQUIRE(at.cli(at.new_database(), {"db", "migrate"}).code_ == 0);
    expect("unrelated");
  }
  SECTION("something holds this database") {
    at.move();
    auto const lock = ::open((at.new_database().string() + ".serve.lock").c_str(), O_RDWR | O_CREAT, 0600);
    REQUIRE(::flock(lock, LOCK_EX | LOCK_NB) == 0);
    auto const checked = at.rejoin(true);
    CHECK(checked.code_ == 1);
    CHECK(checked.out_.contains(R"("held":true,"refusal":{"code":"busy")"));
    expect("busy");
    ::close(lock);
  }
  SECTION("something holds the old database, which hides nothing else that is wrong") {
    at.copy();
    auto const lock = ::open((at.old_database().string() + ".serve.lock").c_str(), O_RDWR | O_CREAT, 0600);
    REQUIRE(::flock(lock, LOCK_EX | LOCK_NB) == 0);
    auto const old     = bytes_in(at.root_ / "old");
    auto const checked = at.rejoin(true);
    CHECK(checked.out_.contains(R"("code":"shared_runs")"));
    expect("shared_runs");
    cancel_all(at, at.new_database());
    auto const alone = at.rejoin(true);
    CHECK(alone.out_.contains(R"("code":"old_in_use")"));
    expect("old_in_use");
    CHECK(bytes_in(at.root_ / "old") == old);
    ::close(lock);
  }
  SECTION("something holds an old database whose store is of another") {
    at.copy();
    fs::remove(at.new_database());
    REQUIRE(at.cli(at.new_database(), {"db", "migrate"}).code_ == 0);
    auto const lock = ::open((at.old_database().string() + ".serve.lock").c_str(), O_RDWR | O_CREAT, 0600);
    REQUIRE(::flock(lock, LOCK_EX | LOCK_NB) == 0);
    expect("unrelated");
    ::close(lock);
  }
}

TEST_CASE("db rejoin reads a database with a log of its own without touching its files", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.copy();
  auto* open = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open(at.old_database().c_str(), &open) == SQLITE_OK);
  // Only in the log: what a run waits for has changed, and a reader that misses the log would not know.
  REQUIRE(sqlite3_exec(
              open, "PRAGMA wal_autocheckpoint = 0; UPDATE workflow_runs SET status = 'runnable' WHERE status = 'waiting_signal'",
              nullptr, nullptr, nullptr) == SQLITE_OK);
  auto const old     = bytes_in(at.root_ / "old");
  auto const checked = at.rejoin(true);
  INFO(checked.out_ << checked.err_);
  CHECK(checked.code_ == 1);
  CHECK(count(checked.out_, R"("there":"runnable")") == 3);
  CHECK(bytes_in(at.root_ / "old") == old);
  sqlite3_close(open);
}

TEST_CASE("db rejoin names a file that is no database of the engine, and never writes it", "[centurion][database_rejoin]") {
  auto       at    = homes{};
  auto const other = at.root_ / "other";
  fs::create_directories(other);
  sql(other / "notes.db", "CREATE TABLE notes (text TEXT)");
  std::ofstream{other / "empty.db"};
  auto const before = bytes_in(other);
  for (auto const* name : {"notes.db", "empty.db"}) {
    for (auto const check : {true, false}) {
      auto words = std::vector<std::string>{"--json", "db", "rejoin"};
      if (check) {
        words.emplace_back("--check");
      }
      auto const result = at.cli(other / name, words);
      INFO(result.out_ << result.err_);
      CHECK(result.code_ == 1);
      CHECK(result.err_.contains("error: not_engine_database: "));
    }
  }
  CHECK(bytes_in(other) == before); // nothing written, nothing made
  CHECK(std::distance(fs::directory_iterator{other}, fs::directory_iterator{}) == 2);
}

// A caller finds out by this line whether the program has the command.
TEST_CASE("db --help lists rejoin at the start of a line", "[centurion][database_rejoin]") {
  auto       at     = homes{};
  auto const result = at.cli(at.old_database(), {"db", "--help"});
  INFO(result.out_ << result.err_);
  CHECK(result.code_ == 0);
  CHECK(result.out_.contains("\n  backup "));
  CHECK(result.out_.contains("\n  rejoin "));
}

TEST_CASE("db rejoin says what it found at the remembered path", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.move();
  auto const nothing = at.rejoin(true);
  INFO(nothing.out_ << nothing.err_);
  CHECK(nothing.out_.contains(R"("at_remembered":"nothing")"));

  // A file of something else holds no runs, so the rejoin goes on, and says what it found.
  fs::create_directories(at.root_ / "old");
  sql(at.old_database(), "CREATE TABLE notes (text TEXT)");
  auto const other  = bytes_in(at.root_ / "old");
  auto const json   = at.rejoin(true);
  auto const spoken = at.cli(at.new_database(), {"db", "rejoin"});
  INFO(json.out_ << json.err_ << spoken.out_ << spoken.err_);
  CHECK(json.code_ == 0);
  CHECK(json.out_.contains(R"("compared":false,"at_remembered":"not_engine_database")"));
  CHECK(spoken.code_ == 0);
  CHECK(spoken.out_.contains(
      std::format("what is at {} is not a database of the engine, so it holds no runs", at.old_database().string())));
  CHECK(bytes_in(at.root_ / "old") == other);
  CHECK(at.rejoin().out_.contains(R"("at_remembered":null)"));
}

TEST_CASE("db rejoin cannot tell where the store names no run and is not beside the database", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.move();
  auto const elsewhere = at.root_ / "elsewhere" / "store.db";
  fs::create_directories(elsewhere.parent_path());
  sql(elsewhere, "CREATE TABLE store_identity (id INTEGER PRIMARY KEY, engine_database TEXT NOT NULL); "
                 "INSERT INTO store_identity VALUES (1, '/nowhere/centurion.db')");
  auto const store = slurp(elsewhere);
  {
    auto const named  = named_store{elsewhere};
    auto const result = at.rejoin();
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 1);
    CHECK(result.err_.contains("error: cannot_tell: "));
  }
  CHECK(slurp(elsewhere) == store);
  // The same store beside the database is its own.
  fs::copy_file(elsewhere, at.new_store(), fs::copy_options::overwrite_existing);
  auto const beside = at.rejoin();
  INFO(beside.out_ << beside.err_);
  CHECK(beside.code_ == 0);
  CHECK(beside.out_.contains(R"("done":true)"));
}

TEST_CASE("db rejoin writes only the store beside this database while the old one is there", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.copy();
  auto const old    = bytes_in(at.root_ / "old");
  auto const named  = named_store{at.root_ / "old" / "centurion-store.db"};
  auto const result = at.rejoin();
  INFO(result.out_ << result.err_);
  CHECK(result.code_ == 1);
  CHECK(result.err_.contains("error: store_not_beside: "));
  CHECK(count(result.out_, R"("here":)") == 5);
  CHECK(result.out_.contains(R"("compared":true,"at_remembered":"engine_database")"));
  CHECK(bytes_in(at.root_ / "old") == old);
  // An old database that cannot be read comes first.
  std::ofstream{at.old_database(), std::ios::trunc} << "not a database, and long enough to be taken for a damaged one\n";
  auto const unread = at.rejoin();
  INFO(unread.out_ << unread.err_);
  CHECK(unread.err_.contains("error: old_unreadable: "));
}

TEST_CASE("db rejoin killed before its write leaves the old path, and no lock", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.move();
  auto const before = remembered(at.new_store());
  auto*      open   = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open(at.new_store().c_str(), &open) == SQLITE_OK);
  // The program gets as far as its write and waits there.
  REQUIRE(sqlite3_exec(open, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
  auto const child = spawn(at, {"db", "rejoin"});
  auto const lock  = fs::path{at.new_database().string() + ".serve.lock"};
  for (auto tries = 0; tries < 500 && !held(lock); ++tries) {
    ::usleep(10'000);
  }
  auto const working = held(lock);
  ::usleep(500'000);
  CHECK(kill_and_wait(child));
  CHECK(working);
  REQUIRE(sqlite3_exec(open, "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(open);
  CHECK(remembered(at.new_store()) == before);
  auto const again = at.rejoin();
  INFO(again.out_ << again.err_);
  CHECK(again.code_ == 0);
  CHECK(again.out_.contains(R"("done":true)"));
}

TEST_CASE("db rejoin killed at any moment leaves the old path or the new one", "[centurion][database_rejoin]") {
  auto killed = 0;
  for (auto delay = 0; delay <= 120; delay += 8) {
    INFO("killed after " << delay << " ms");
    auto at = homes{};
    at.move();
    auto const before = remembered(at.new_store());
    auto const child  = spawn(at, {"db", "rejoin"});
    ::usleep(static_cast<useconds_t>(delay) * 1000);
    killed += kill_and_wait(child) ? 1 : 0;
    auto const now = remembered(at.new_store());
    CHECK((now == before || now == at.new_database().string()));
    auto const again = at.rejoin();
    INFO(again.out_ << again.err_);
    CHECK(again.code_ == 0);
    CHECK(remembered(at.new_store()) == at.new_database().string());
  }
  CHECK(killed > 0);
}

TEST_CASE("db rejoin goes on past runs that the store names and the database does not hold", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.move();
  // A store's rows may outlive their run, or come before it.
  sql(at.new_store(), "CREATE TABLE later (run_id TEXT); INSERT INTO later VALUES ('gone')");
  auto const checked = at.rejoin(true);
  INFO(checked.out_ << checked.err_);
  CHECK(checked.code_ == 0);
  CHECK(checked.out_.contains(R"("missing":1)"));
  auto const done = at.cli(at.new_database(), {"db", "rejoin"});
  INFO(done.out_ << done.err_);
  CHECK(done.code_ == 0);
  CHECK(done.out_.contains("1 of the runs that the store names is not in this database"));
}

// A record of an earlier version, on a database with the schema that version left: then a `run cancel` before the rejoin
// migrates it, and no version is written into a store of another database.
TEST_CASE("db rejoin leaves no label older than what used the database", "[centurion][database_rejoin]") {
  auto       at = homes{};
  auto const runs =
      sql(at.old_database(),
          "SELECT id FROM workflow_runs WHERE status IN ('waiting_signal', 'waiting_user') ORDER BY created_at LIMIT 2");
  REQUIRE(runs.size() == 2);
  REQUIRE(at.cli(at.old_database(), {"steer", runs[1], "n"}).code_ == 0); // brings the store's record of versions
  auto const record = [&](std::string_view version) {
    for (auto const* suffix : {"", "-wal", "-shm"}) {
      fs::remove(at.old_database().string() + suffix);
    }
    at.load("engine.sql", at.old_database());
    sql(at.root_ / "old" / "centurion-store.db", std::format("UPDATE version_uses SET version = '{}'", version));
  };
  auto const label = [&] {
    auto const made = at.cli(at.new_database(), {"--json", "db", "backup"});
    INFO(made.out_ << made.err_);
    REQUIRE(made.code_ == 0);
    auto const from = made.out_.find(R"("version":")") + 11;
    return made.out_.substr(from, made.out_.find('"', from) - from);
  };
  auto const cancel = [&] {
    auto const done = at.cli(at.new_database(), {"run", "cancel", runs[0]});
    INFO(done.out_ << done.err_);
    REQUIRE(done.code_ == 0);
  };
  record("0.4.1");

  SECTION("a cancel before the rejoin: not known, until a command records itself") {
    at.move();
    cancel();
    auto const done = at.cli(at.new_database(), {"db", "rejoin"});
    INFO(done.out_ << done.err_);
    REQUIRE(done.code_ == 0);
    CHECK(done.out_.contains("backups are labelled unknown"));
    CHECK(label() == "unknown");
    REQUIRE(at.cli(at.new_database(), {"steer", runs[1], "n"}).code_ == 0);
    CHECK(label() != "unknown");
    CHECK(label() != "0.4.1");
  }
  SECTION("nothing ran before the rejoin: the record holds") {
    at.move();
    REQUIRE(at.rejoin().code_ == 0);
    CHECK(label() == "0.4.1");
  }
}

TEST_CASE("db rejoin says that a newer Centurion wrote a database", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.copy();
  auto const newer = [](fs::path const& database) {
    sql(database, "INSERT INTO _engine_migrations SELECT 999, 'later', installed_on, success, checksum, execution_time "
                  "FROM _engine_migrations WHERE version = 1");
  };
  auto const expect = [&](std::string_view code) {
    auto const result = at.rejoin();
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 1);
    CHECK(result.err_.contains(std::format("error: {}: ", code)));
    CHECK(result.err_.contains("a newer Centurion wrote it; use that one"));
  };
  newer(at.old_database());
  expect("old_unreadable");
  newer(at.new_database());
  expect("unreadable");
}

TEST_CASE("db rejoin takes no store from a home that still uses it", "[centurion][database_rejoin]") {
  auto at = homes{};
  cancel_all(at, at.old_database()); // nothing is unfinished: only whose store it is matters
  at.copy();
  auto const refused = [&](fs::path const& database, fs::path const& store) {
    auto const named  = named_store{store};
    auto const before = slurp(store);
    auto const result = at.cli(database, {"--json", "db", "rejoin"});
    INFO(result.out_ << result.err_);
    CHECK(result.code_ == 1);
    CHECK(result.err_.contains("error: store_not_beside: "));
    CHECK(result.err_.contains("unset CENTURION_STORE"));
    CHECK(slurp(store) == before);
  };
  SECTION("a store kept elsewhere") {
    fs::create_directories(at.root_ / "st");
    fs::copy_file(at.root_ / "old" / "centurion-store.db", at.root_ / "st" / "s.db");
    refused(at.new_database(), at.root_ / "st" / "s.db");
  }
  SECTION("a second database in the old folder") {
    fs::copy_file(at.old_database(), at.root_ / "old" / "second.db");
    refused(at.root_ / "old" / "second.db", at.root_ / "old" / "centurion-store.db");
  }
  SECTION("a link to the old store, beside the new database") {
    fs::remove(at.new_store());
    fs::create_symlink(at.root_ / "old" / "centurion-store.db", at.new_store());
    auto const result = at.rejoin();
    INFO(result.out_ << result.err_);
    CHECK(result.err_.contains("error: store_not_beside: "));
    CHECK(result.err_.contains("is a link"));
    CHECK_FALSE(result.err_.contains("CENTURION_STORE"));
  }
}

TEST_CASE("db rejoin says what to do about a folder at the old path", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.move();
  fs::create_directories(at.old_database());
  auto const result = at.rejoin();
  INFO(result.out_ << result.err_);
  CHECK(result.err_.contains("error: old_unreadable: "));
  CHECK(result.err_.contains("is a folder"));
  CHECK(result.err_.contains("move or remove it"));
}

TEST_CASE("db rejoin takes a store that names runs which are missing only beside the database", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.move();
  fs::create_directories(at.root_ / "st");
  auto const elsewhere = at.root_ / "st" / "s.db";
  fs::copy_file(at.new_store(), elsewhere);
  sql(elsewhere, "CREATE TABLE later (run_id TEXT); INSERT INTO later VALUES ('gone')");
  auto const named  = named_store{elsewhere};
  auto const result = at.rejoin();
  INFO(result.out_ << result.err_);
  CHECK(result.code_ == 1);
  CHECK(result.err_.contains("error: cannot_tell: "));
  CHECK(result.out_.contains(R"("missing":1)"));
}

TEST_CASE("db rejoin warns where there is nothing to compare the unfinished runs with", "[centurion][database_rejoin]") {
  auto at = homes{};
  SECTION("moved") {
    at.move();
    auto const json = at.rejoin(true);
    auto const text = at.cli(at.new_database(), {"db", "rejoin", "--check"});
    INFO(json.out_ << text.out_);
    CHECK(json.out_.contains(R"("uncompared_runs":5)"));
    CHECK(text.out_.contains("5 unfinished runs here could not be compared"));
    CHECK(text.out_.contains("no other copy of this home may go on with them"));
  }
  SECTION("with the old home to compare with") {
    at.copy();
    CHECK(at.rejoin(true).out_.contains(R"("uncompared_runs":0)"));
  }
}

TEST_CASE("db rejoin says that the folder for temporary files is not there", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.move();
  auto const  open   = logged{at.new_database()};
  auto const* before = std::getenv("TMPDIR");
  auto const  saved  = before == nullptr ? std::optional<std::string>{} : std::optional<std::string>{before};
  REQUIRE(::setenv("TMPDIR", "/nowhere/at/all", 1) == 0);
  auto const result = at.rejoin(true);
  saved ? ::setenv("TMPDIR", saved->c_str(), 1) : ::unsetenv("TMPDIR");
  INFO(result.out_ << result.err_);
  CHECK(result.code_ == 1);
  CHECK(result.err_.contains("error: unreadable: "));
  CHECK(result.err_.contains("TMPDIR"));
}

TEST_CASE("db rejoin leaves no copy behind when it is interrupted", "[centurion][database_rejoin]") {
  struct copy {
    bool             of_store_;
    std::string_view folder_; // the store's copy is this command's, the database's is the engine's
  };
  for (auto const [signal, which] :
       {std::pair{SIGINT, copy{true, "centurion-rejoin-"}}, std::pair{SIGTERM, copy{true, "centurion-rejoin-"}},
        std::pair{SIGINT, copy{false, "centurion-engine-runs-"}}, std::pair{SIGTERM, copy{false, "centurion-engine-runs-"}}}) {
    INFO("signal " << signal << ", " << which.folder_);
    auto at = homes{};
    at.move();
    // Large, so that the copy is still being read when the signal comes.
    auto const open   = logged{which.of_store_ ? at.new_store() : at.new_database(),
                               "CREATE TABLE junk (bytes BLOB); INSERT INTO junk VALUES (randomblob(200000000))"};
    auto const tmp    = at.root_ / "tmp";
    auto const copies = [&] {
      auto error = std::error_code{};
      return std::ranges::count_if(fs::directory_iterator{tmp, error}, [&](fs::directory_entry const& each) {
        return each.path().filename().string().starts_with(which.folder_);
      });
    };
    auto const child = spawn(at, {"db", "rejoin"});
    for (auto tries = 0; tries < 20'000 && copies() == 0; ++tries) {
      ::usleep(500);
    }
    CHECK(copies() > 0);
    ::kill(child, signal);
    auto status = 0;
    REQUIRE(::waitpid(child, &status, 0) == child);
    CHECK(WIFSIGNALED(status));
    CHECK(copies() == 0);
  }
}

TEST_CASE("a cancel before db rejoin prints no error", "[centurion][database_rejoin]") {
  auto       at   = homes{};
  auto const runs = sql(at.old_database(), "SELECT id FROM workflow_runs WHERE status = 'waiting_user'");
  at.move();
  auto const done = run_program(at, {"--daemon", "never", "run", "cancel", runs.front()});
  INFO(done.out_);
  CHECK(done.code_ == 0);
  CHECK_FALSE(done.out_.contains("ERROR"));
}

TEST_CASE("db rejoin --check looks at the lock descriptors it is given", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.move();
  auto const lock = [&](std::string_view suffix) {
    auto const open = ::open((at.new_database().string() + std::string{suffix}).c_str(), O_RDWR | O_CREAT, 0600);
    REQUIRE(open >= 0);
    REQUIRE(::flock(open, LOCK_EX | LOCK_NB) == 0);
    return open;
  };
  auto const serve = lock(".serve.lock");
  auto const work  = lock(".centuriond.lock");
  auto const check = [&](int one, int other) {
    return at.cli(at.new_database(),
                  {"db", "rejoin", "--check", "--serve-lock-fd", std::to_string(one), "--work-lock-fd", std::to_string(other)});
  };
  auto const right = check(serve, work);
  INFO(right.out_ << right.err_);
  CHECK(right.code_ == 0);
  auto const swapped = check(work, serve);
  INFO(swapped.out_ << swapped.err_);
  CHECK(swapped.code_ == 1);
  CHECK(swapped.err_.contains("is not open on"));
  ::close(serve);
  ::close(work);
}

TEST_CASE("db rejoin counts a status it does not know as unfinished", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.move();
  sql(at.new_database(),
      "PRAGMA ignore_check_constraints = ON; UPDATE workflow_runs SET status = 'dozing' WHERE status = 'completed'");
  auto const checked = at.rejoin(true);
  INFO(checked.out_ << checked.err_);
  CHECK(checked.out_.contains(R"("state":"dozing")"));
}

// Runs, one by one, the commands a refusal gives on lines of their own that begin with @p program.
auto follow(std::string_view message, std::string_view program) -> int {
  auto ran   = 0;
  auto lines = std::istringstream{std::string{message}};
  for (auto line = std::string{}; std::getline(lines, line);) {
    if (line.starts_with(std::format("  {} ", program))) {
      CHECK(std::system(line.c_str()) == 0);
      ++ran;
    }
  }
  return ran;
}

TEST_CASE("following the advice about a store kept elsewhere still refuses shared runs", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.copy();
  fs::create_directories(at.root_ / "st");
  auto const elsewhere = at.root_ / "st" / "s.db";
  fs::rename(at.new_store(), elsewhere);
  auto const run = [&] {
    auto const named = named_store{elsewhere};
    return at.rejoin();
  };
  SECTION("no store beside the database") {
  }
  SECTION("a link to it beside the database") {
    fs::create_symlink(elsewhere, at.new_store());
  }
  auto const refused = run();
  INFO(refused.err_);
  CHECK(refused.err_.contains("error: store_not_beside: "));
  CHECK(refused.err_.contains("5 runs unfinished here are also in "));
  CHECK(refused.err_.find("irst put a copy of the store") < refused.err_.find("unset CENTURION_STORE"));
  follow(refused.err_, "rm");
  CHECK(follow(refused.err_, "cp") >= 1);
  CHECK_FALSE(fs::is_symlink(at.new_store()));
  auto const after = at.rejoin(); // the variable unset
  INFO(after.out_ << after.err_);
  CHECK(after.code_ == 1);
  CHECK(after.err_.contains("error: shared_runs: "));
  CHECK(after.err_.contains("after its daemon has stopped, with every file beside the database"));
}

TEST_CASE("db rejoin gives the cancel lines where the store beside already names the database", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.copy();
  fs::create_directories(at.root_ / "st");
  auto const elsewhere = at.root_ / "st" / "s.db";
  fs::copy_file(at.new_store(), elsewhere);
  // As after a command that wrote with the variable unset: the store beside names this database.
  sql(at.new_store(), std::format("UPDATE store_identity SET engine_database = '{}'", fs::canonical(at.new_database()).string()));
  auto const named   = named_store{elsewhere};
  auto const refused = at.rejoin();
  INFO(refused.err_);
  CHECK(refused.err_.contains("error: store_not_beside: "));
  CHECK(refused.err_.contains("Unset CENTURION_STORE"));
  CHECK_FALSE(refused.err_.contains(" db rejoin`"));
  // The cancel lines, run with the variable unset, as the words ask, by the program that was built.
  ::unsetenv("CENTURION_STORE");
  auto lines = std::istringstream{refused.err_};
  auto ran   = 0;
  for (auto line = std::string{}; std::getline(lines, line);) {
    if (line.starts_with("  centurion ")) {
      auto const command = std::format("CENTURION_HOME='{}' '{}'{} >/dev/null", (at.root_ / "home").string(), CENTURION_BIN,
                                       line.substr(std::string_view{"  centurion"}.size()));
      CHECK(std::system(command.c_str()) == 0);
      ++ran;
    }
  }
  CHECK(ran >= 1);
  auto const after = at.rejoin();
  INFO(after.out_ << after.err_);
  CHECK(after.code_ == 0);
}

TEST_CASE("db rejoin prints no command for the old home", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.copy();
  auto const refused = at.rejoin();
  INFO(refused.err_);
  CHECK(refused.err_.contains("error: shared_runs: "));
  // A command of this program on the old database would bring it up to date, and its own Centurion could not open it.
  CHECK_FALSE(refused.err_.contains(std::format("centurion --database {} ", at.old_database().string())));
  CHECK(refused.err_.find("centurion --database ") < refused.err_.find("with the Centurion of that home, not this one"));
}

TEST_CASE("db rejoin without a store warns of unfinished runs", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.move();
  fs::remove(at.new_store());
  auto const json = at.rejoin(true);
  auto const text = at.cli(at.new_database(), {"db", "rejoin"});
  INFO(json.out_ << text.out_);
  CHECK(json.code_ == 0);
  CHECK(text.code_ == 0);
  CHECK(json.out_.contains(R"("state":"no_store")"));
  CHECK(json.out_.contains(R"("uncompared_runs":5)"));
  CHECK(text.out_.contains("5 unfinished runs here could not be compared"));
  CHECK(text.out_.contains("no other copy of this home may go on with them"));
  CHECK(text.out_.contains("after its daemon has stopped, with every file beside the database"));
  CHECK_FALSE(text.out_.contains("nothing to do"));
}

TEST_CASE("db rejoin ends at once on a second signal", "[centurion][database_rejoin]") {
  for (auto const second : {SIGINT, SIGTERM}) {
    INFO("second signal " << second);
    auto at = homes{};
    at.move();
    // The engine's read of this takes a while, and does not look at a signal.
    auto const open =
        logged{at.new_database(), "CREATE TABLE junk (bytes BLOB); INSERT INTO junk VALUES (randomblob(400000000))"};
    auto const tmp    = at.root_ / "tmp";
    auto const copies = [&] {
      auto error = std::error_code{};
      return std::ranges::count_if(fs::directory_iterator{tmp, error}, [](fs::directory_entry const& each) {
        return each.path().filename().string().starts_with("centurion-engine-runs-");
      });
    };
    auto const child = spawn(at, {"db", "rejoin"});
    for (auto tries = 0; tries < 20'000 && copies() == 0; ++tries) {
      ::usleep(500);
    }
    CHECK(copies() > 0);
    ::kill(child, SIGINT);
    // Two equal signals become one while the program is in one long write, so the second is sent until it ends.
    auto status = 0;
    auto ended  = ::pid_t{0};
    for (auto tries = 0; tries < 4'000 && ended == 0; ++tries) {
      ::usleep(5'000);
      ::kill(child, second);
      ended = ::waitpid(child, &status, WNOHANG);
    }
    REQUIRE(ended == child);
    CHECK(WIFSIGNALED(status));
    CHECK(copies() == 1); // it did not wait for the read, so its copy is still there
  }
}

TEST_CASE("db rejoin gives a child without an owner its root's principal", "[centurion][database_rejoin]") {
  auto at = homes{};
  at.copy();
  auto const child = sql(at.new_database(), "SELECT id FROM workflow_runs WHERE parent_run_id IS NOT NULL").front();
  auto const root  = sql(at.new_database(), "SELECT parent_run_id FROM workflow_runs WHERE parent_run_id IS NOT NULL").front();
  for (auto const& trigger :
       sql(at.new_database(), "SELECT name FROM sqlite_master WHERE type = 'trigger' AND tbl_name = 'run_owners'")) {
    sql(at.new_database(), std::format("DROP TRIGGER {}", trigger));
  }
  auto const of_child = [&](std::string const& disowned, std::string_view principal) {
    sql(at.new_database(), std::format("DELETE FROM run_owners WHERE run_id = '{}'", disowned));
    auto const result = at.rejoin();
    INFO(result.out_ << result.err_);
    CHECK(result.out_.contains(
        std::format(R"("id":"{}","root_run_id":"{}","workflow":"kid","version":1,"state":"waiting_signal","principal":"{}")",
                    child, root, principal)));
    CHECK(result.err_.contains(std::format("run cancel {}", root)));
    CHECK_FALSE(result.err_.contains(std::format("run cancel {}", child)));
    CHECK_FALSE(result.err_.contains("--principal unknown"));
  };
  of_child(child, "local");
  of_child(root, "unknown");
}

// The runs of @p database with their states and the number of events of each.
auto progress_of(fs::path const& database) -> std::vector<std::string> {
  return sql(database, "SELECT id || ' ' || status || ' ' || (SELECT count(*) FROM workflow_events e WHERE e.run_id = r.id) "
                       "FROM workflow_runs r ORDER BY id");
}

// `bytes_in` without the files SQLite makes to read a store: its index and an empty log.
auto data_in(fs::path const& root) -> std::map<std::string, std::string> {
  auto out = bytes_in(root);
  std::erase_if(out, [](auto const& file) {
    return file.first.ends_with("-shm") || (file.first.ends_with("-wal") && file.second.empty());
  });
  return out;
}

TEST_CASE("a local run beside a store of another database carries out no other run", "[centurion][database_rejoin]") {
  auto       at    = homes{};
  auto const nap   = at.root_ / "nap.lua";
  auto const other = at.root_ / "other.lua";
  std::ofstream{nap} << "workflow.sleep('nap', 2000) return workflow.complete('1')";
  // It takes a while, so that a scheduler that runs it has time for every run that is due.
  std::ofstream{other} << "workflow.sleep('while', 1000) return workflow.complete('1')";
  auto const started =
      at.cli(at.old_database(), {"script", "run", nap.string(), "--engine-version", "lua-5.5-v15", "--wait", "--timeout", "1"});
  INFO(started.out_ << started.err_);
  REQUIRE(started.out_.contains("waiting_timer"));
  at.move();
  ::usleep(1'500'000); // the sleep is over, so any scheduler on this database would wake the run

  auto const before  = progress_of(at.new_database());
  auto const bytes   = data_in(at.root_);
  auto const refused = at.cli(at.new_database(), {"script", "run", other.string(), "--engine-version", "lua-5.5-v15", "--local",
                                                  "--wait", "--timeout", "30"});
  INFO(refused.out_ << refused.err_);
  CHECK(refused.code_ == 2);
  CHECK(refused.err_.contains("error: store_mismatch: the store belongs to the engine database"));
  CHECK(refused.err_.contains(std::format("centurion --database {} db rejoin --check", at.new_database().string())));
  CHECK(progress_of(at.new_database()) == before);
  CHECK(data_in(at.root_) == bytes);
}

TEST_CASE("every command that moves runs refuses a store of another database", "[centurion][database_rejoin]") {
  auto       at     = homes{};
  auto const script = at.root_ / "other.lua";
  std::ofstream{script} << "return workflow.complete('1')";
  at.move();
  auto const run      = sql(at.new_database(), "SELECT id FROM workflow_runs WHERE status = 'waiting_signal'").front();
  auto const bytes    = data_in(at.root_);
  auto const commands = std::vector<std::vector<std::string>>{
      {"actor", "add", "someone", "--kind", "human"},
      {"actor", "grant", "someone", "approve"},
      {"actor", "revoke", "someone", "approve"},
      {"annotate", "send", run, "gate"},
      {"delivery", "start", "delivery", "--local"},
      {"gate", "answer", run, "--option", "yes"},
      {"gate", "approve", run, "--local"},
      {"gate", "reject", run},
      {"interaction", "answer", run, "{}"},
      {"run", "pause", run},
      {"run", "resume", run},
      {"run", "signal", run, "go"},
      {"run", "start", "nothing@1"},
      {"script", "run", script.string()},
      {"spec", "ready", run},
      {"steer", run, "go on"},
  };
  for (auto const& words : commands) {
    INFO(words.at(0) << ' ' << words.at(1));
    auto const refused = at.cli(at.new_database(), words);
    INFO(refused.out_ << refused.err_);
    CHECK(refused.code_ == 2);
    CHECK(refused.err_.contains("error: store_mismatch: "));
  }
  CHECK(data_in(at.root_) == bytes);

  // Reading and cancelling go on: the way out uses them.
  for (auto const& words : {std::vector<std::string>{"run", "list"}, {"run", "show", run}, {"run", "cancel", run}}) {
    INFO(words.at(1));
    auto const done = at.cli(at.new_database(), words);
    INFO(done.out_ << done.err_);
    CHECK_FALSE(done.err_.contains("store_mismatch: "));
  }
}

TEST_CASE("a local run goes on where the store names no database or is not there", "[centurion][database_rejoin]") {
  auto       at     = homes{};
  auto const script = at.root_ / "other.lua";
  std::ofstream{script} << "return workflow.complete('1')";
  at.move();
  SECTION("no store") {
    fs::remove(at.new_store());
  }
  SECTION("a store that names no database") {
    sql(at.new_store(), "DELETE FROM store_identity");
  }
  auto const done = at.cli(at.new_database(), {"script", "run", script.string(), "--local", "--wait", "--timeout", "30"});
  INFO(done.out_ << done.err_);
  CHECK(done.code_ == 0);
}

TEST_CASE("a local run refuses where the store is there and cannot be read", "[centurion][database_rejoin]") {
  auto       at     = homes{};
  auto const script = at.root_ / "other.lua";
  std::ofstream{script} << "return workflow.complete('1')";
  at.move();
  // As a newer Centurion leaves a store: a migration this one does not know.
  auto const newer = [&] {
    sql(at.new_store(), "INSERT INTO _centurion_migrations SELECT 999, 'later', installed_on, success, checksum, "
                        "execution_time FROM _centurion_migrations LIMIT 1");
  };
  auto code = std::string{};
  SECTION("of another database, and of a newer Centurion") {
    newer();
    code = "store_mismatch";
  }
  SECTION("its own, of a newer Centurion") {
    sql(at.new_store(), std::format("UPDATE store_identity SET engine_database = '{}'", at.new_database().string()));
    newer();
    code = "version_skew";
  }
  SECTION("its identity cannot be read") {
    sql(at.new_store(), "ALTER TABLE store_identity RENAME COLUMN engine_database TO other");
    code = "storage";
  }
  auto const before  = progress_of(at.new_database());
  auto const refused = at.cli(at.new_database(), {"script", "run", script.string()});
  INFO(refused.out_ << refused.err_);
  CHECK(refused.code_ != 0);
  CHECK(refused.err_.contains(std::format("error: {}: ", code)));
  CHECK(progress_of(at.new_database()) == before);
}
