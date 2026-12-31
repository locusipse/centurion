// Backups of the database and the store, and putting one back. Every case works in a temporary folder of its own.
#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>

import centurion.engine.store;
import centurion.host.database_copy;
import centurion.store;
import std;

namespace {

namespace copies = centurion::host::database_copy;
namespace fs     = std::filesystem;

// An open database in WAL mode that does not checkpoint by itself, so that what was written last is in the log only.
struct live {
  sqlite3* open_ = nullptr;

  explicit live(fs::path const& file) {
    REQUIRE(sqlite3_open(file.c_str(), &open_) == SQLITE_OK);
    run("PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; CREATE TABLE IF NOT EXISTS t(v TEXT)");
  }
  live(live const&)                    = delete;
  auto operator=(live const&) -> live& = delete;
  ~live() {
    sqlite3_close(open_);
  }
  auto run(std::string const& sql) const -> void {
    REQUIRE(sqlite3_exec(open_, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
  }
  auto add(std::string const& value) const -> void {
    run(std::format("INSERT INTO t VALUES('{}')", value));
  }
};

auto values(fs::path const& file) -> std::string {
  auto* open = static_cast<sqlite3*>(nullptr);
  REQUIRE(sqlite3_open(file.c_str(), &open) == SQLITE_OK);
  auto out = std::string{};
  REQUIRE(sqlite3_exec(
              open, "SELECT v FROM t ORDER BY rowid",
              [](void* into, int, char** row, char**) {
                static_cast<std::string*>(into)->append(row[0]).append(";");
                return 0;
              },
              &out, nullptr) == SQLITE_OK);
  sqlite3_close(open);
  return out;
}

auto bytes(fs::path const& file) -> std::string {
  auto in = std::ifstream{file, std::ios::binary};
  return {std::istreambuf_iterator<char>{in}, {}};
}

// A home with a database and a store that hold `old`.
struct home {
  fs::path root_;
  fs::path database_;
  fs::path store_;

  home() {
    static auto count = 0;
    auto const  made  = fs::temp_directory_path() / std::format("centurion-db-copy-{}-{}", ::getpid(), ++count);
    fs::remove_all(made);
    fs::create_directories(made / "data");
    root_     = fs::canonical(made);
    database_ = root_ / "data" / "centurion.db";
    store_    = root_ / "data" / "centurion-store.db";
    write("old");
    used_by("1.0");
  }
  home(home const&)                    = delete;
  auto operator=(home const&) -> home& = delete;
  ~home() {
    auto ignored = std::error_code{};
    fs::remove_all(root_, ignored);
  }
  auto write(std::string const& value) const -> void {
    live{database_}.add(value);
    live{store_}.add(value);
  }
  [[nodiscard]] auto files() const -> copies::selection {
    auto out = copies::select(database_);
    REQUIRE(out.has_value());
    return *out;
  }
  // A backup made by 2.0, moved to `name` so that the numbered folders stay free for what is set aside.
  [[nodiscard]] auto copy(std::string const& name) const -> copies::manifest {
    auto out = copies::backup(files(), "2.0");
    REQUIRE(out.has_value());
    fs::rename(out->folder_, root_ / name);
    out->folder_ = root_ / name;
    return *out;
  }
  [[nodiscard]] auto slot(int number) const -> fs::path {
    return copies::backups_folder(files()) / std::format("{:06}", number);
  }
  [[nodiscard]] auto back(fs::path const& from, copies::probes const& probe = {}) const {
    return copies::restore(files(), from.is_absolute() ? from : root_ / from, "2.0", {}, probe);
  }
  auto used_by(std::string const& version) const -> void {
    live{store_}.run(std::format(
        "CREATE TABLE IF NOT EXISTS version_uses(id INTEGER PRIMARY KEY, version TEXT); INSERT INTO version_uses(version) "
        "VALUES('{}')",
        version));
  }
  [[nodiscard]] auto state() const -> std::string {
    return values(database_) + "|" + values(store_);
  }
};

auto stop_at(std::string_view step) -> copies::probes {
  return {.free_ = {}, .reached_ = [step](std::string_view at) { return at != step; }};
}

// Runs @p work in a child process that ends without closing anything. Says whether it was killed by a signal.
template <typename Work> auto in_child(Work work) -> bool {
  auto const child = ::fork();
  REQUIRE(child >= 0);
  if (child == 0) {
    ::alarm(30);
    work();
    ::_exit(0);
  }
  auto status = 0;
  REQUIRE(::waitpid(child, &status, 0) == child);
  return WIFSIGNALED(status);
}

// Adds a value that stays in the write-ahead log, as a process that died leaves it.
auto leave_logged(fs::path const& file, std::string const& value) -> void {
  in_child([&] {
    auto* open = static_cast<sqlite3*>(nullptr);
    sqlite3_open(file.c_str(), &open);
    auto const sql = std::format("PRAGMA wal_autocheckpoint=0; INSERT INTO t VALUES('{}')", value);
    sqlite3_exec(open, sql.c_str(), nullptr, nullptr, nullptr);
    ::_exit(0);
  });
}

// Restores in a child process that is killed, with SIGKILL, when it reaches the @p nth step. False when it has no such step.
auto killed_at(home const& at, int nth, std::string const& from) -> bool {
  return in_child([&] {
    auto       count = 0;
    auto const probe = copies::probes{.free_ = {}, .reached_ = [&](std::string_view) {
                                        if (++count == nth) {
                                          ::kill(::getpid(), SIGKILL);
                                        }
                                        return true;
                                      }};
    static_cast<void>(at.back(from, probe));
  });
}

auto put_u32(std::string const& bytes_, std::size_t at) -> std::uint32_t {
  auto out = std::uint32_t{0};
  for (auto index = std::size_t{0}; index < 4; ++index) {
    out = (out << 8U) | static_cast<unsigned char>(bytes_[at + index]);
  }
  return out;
}

// What a checkpoint that was cut off leaves: every other page of the log written into the file, and the log still there.
auto half_checkpoint(fs::path const& file) -> void {
  in_child([&] {
    auto* open = static_cast<sqlite3*>(nullptr);
    sqlite3_open(file.c_str(), &open);
    sqlite3_exec(open,
                 "PRAGMA wal_autocheckpoint=0; CREATE TABLE big(a INTEGER PRIMARY KEY, b TEXT); CREATE INDEX big_b ON big(b);"
                 "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<3000) "
                 "INSERT INTO big SELECT i, (i*7919%3001)||hex(zeroblob(100)) FROM n",
                 nullptr, nullptr, nullptr);
    ::_exit(0);
  });
  auto const log   = bytes(file.string() + "-wal");
  auto const size  = put_u32(log, 8);
  auto       pages = std::map<std::uint32_t, std::string>{};
  for (auto at = std::size_t{32}; at + 24 + size <= log.size(); at += 24 + size) {
    pages[put_u32(log, at)] = log.substr(at + 24, size);
  }
  auto out   = std::fstream{file, std::ios::binary | std::ios::in | std::ios::out};
  auto every = 0;
  for (auto const& [page, body] : pages) {
    if (every++ % 2 == 0) {
      out.seekp(static_cast<std::streamoff>(page - 1) * size);
      out.write(body.data(), static_cast<std::streamsize>(body.size()));
    }
  }
}

// Spoils every page after the first of a database that has no log.
auto spoil(fs::path const& file) -> void {
  auto const size = fs::file_size(file);
  auto       out  = std::fstream{file, std::ios::binary | std::ios::in | std::ios::out};
  auto const junk = std::string(size - 100, 'j');
  out.seekp(100);
  out.write(junk.data(), static_cast<std::streamsize>(junk.size()));
}

} // namespace

TEST_CASE("a copy holds what is in the write-ahead log, and putting it back keeps what stood", "[database_copy]") {
  auto const at = home{};
  {
    leave_logged(at.database_, "logged");
    REQUIRE(fs::file_size(at.database_.string() + "-wal") > 0);
    auto const before = bytes(at.database_);
    auto const made   = at.copy("one");
    CHECK(bytes(at.database_) == before);
    CHECK(fs::file_size(at.database_.string() + "-wal") > 0);
    CHECK(made.files_[0].from_ == at.database_);
    CHECK(made.files_[1].from_ == at.store_);
    CHECK(made.version_ == "1.0");
  }
  CHECK(values(at.root_ / "one" / "engine.db") == "old;logged;");
  at.write("new");
  auto const aside = at.back("one");
  REQUIRE(aside.has_value());
  CHECK(*aside == at.slot(1));
  CHECK(at.state() == "old;logged;|old;");
  CHECK(values(at.slot(1) / "engine.db") == "old;logged;new;");
  CHECK_FALSE(fs::exists(copies::journal_file(at.database_)));
}

TEST_CASE("a backup is put back only on its files, and whole", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  at.write("new");
  auto const state   = at.state();
  auto const refused = [&](auto const& result, copies::code why) {
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == why);
    CHECK(at.state() == state);
    CHECK_FALSE(fs::exists(at.slot(1)));
  };

  refused(at.back("nothing"), copies::code::not_a_copy);
  fs::create_directory(at.root_ / "begun");
  fs::copy_file(at.root_ / "one" / "engine.db", at.root_ / "begun" / "engine.db");
  refused(at.back("begun"), copies::code::not_a_copy);

  auto const elsewhere = copies::select(at.root_ / "data" / "another.db");
  REQUIRE(elsewhere.has_value());
  auto const other = copies::check(*elsewhere, at.root_ / "one");
  REQUIRE_FALSE(other.has_value());
  CHECK(other.error().code_ == copies::code::other_files);

  CHECK(copies::check(at.files(), at.root_ / "one").has_value());
  CHECK(at.state() == state);

  std::ofstream{at.root_ / "one" / "store.db", std::ios::app} << "x";
  refused(at.back("one"), copies::code::damaged);
}

TEST_CASE("a backup says which Centurion used the files last, and the newest is first", "[database_copy]") {
  auto const at = home{};
  at.used_by("1.1");
  auto const first = copies::backup(at.files(), "2.0");
  REQUIRE(first.has_value());
  CHECK(first->folder_ == at.slot(1));
  CHECK(first->version_ == "1.1");
  CHECK(first->written_by_ == "2.0");
  CHECK_FALSE(first->set_aside_);
  at.used_by("1.2");
  auto const second = copies::backup(at.files(), "2.0");
  REQUIRE(second.has_value());
  CHECK(second->folder_ == at.slot(2));
  auto const all = copies::candidates(at.files());
  REQUIRE(all.size() == 2);
  CHECK(all.front().version_ == "1.2");
  // What a restore set aside is kept, and is never taken without being named.
  REQUIRE(copies::restore(at.files(), second->folder_, "2.0").has_value());
  CHECK(copies::kept(at.files()).size() == 3);
  CHECK(copies::candidates(at.files()).size() == 2);
}

TEST_CASE("without a record the files are 0.4.0's unless a migration is newer than it applies", "[database_copy]") {
  auto const at      = home{};
  auto const applied = [&](fs::path const& file, std::string const& table, int version) {
    live{file}.run(std::format("CREATE TABLE IF NOT EXISTS {0}(version INTEGER, installed_on TEXT); DELETE FROM {0};"
                               "INSERT INTO {0} VALUES({1}, 'then')",
                               table, version));
  };
  live{at.store_}.run("DROP TABLE version_uses");
  applied(at.database_, "_engine_migrations", 13);
  applied(at.store_, "_centurion_migrations", 20);
  CHECK(copies::standing_version(at.files()) == "0.4.0");
  applied(at.database_, "_engine_migrations", 14);
  CHECK(copies::standing_version(at.files()) == "unknown");
  auto const made = copies::backup(at.files(), "2.0");
  REQUIRE(made.has_value());
  CHECK(made->version_ == "unknown");
  CHECK(made->database_id_ == "then");
  // It is restored only when named.
  CHECK(copies::candidates(at.files()).empty());
  CHECK(copies::check(at.files(), made->folder_).has_value());
  applied(at.database_, "_engine_migrations", 13);
  applied(at.store_, "_centurion_migrations", 21);
  CHECK(copies::standing_version(at.files()) == "unknown");
}

TEST_CASE("nothing is copied or replaced while a daemon or a run is at work", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  at.write("new");
  for (auto const* suffix : {".serve.lock", ".centuriond.lock"}) {
    auto const path = at.database_.string() + suffix;
    auto const held = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    REQUIRE(held >= 0);
    REQUIRE(::flock(held, LOCK_EX | LOCK_NB) == 0);
    auto const copied = copies::backup(at.files(), "2.0");
    REQUIRE_FALSE(copied.has_value());
    CHECK(copied.error().code_ == copies::code::busy);
    CHECK_FALSE(fs::exists(at.slot(1)));
    auto const put = at.back("one");
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code_ == copies::code::busy);
    CHECK(at.state() == "old;new;|old;new;");
    ::close(held);
  }
}

TEST_CASE("a caller's own locks are used when it passes them, and stay its own", "[database_copy]") {
  auto const at    = home{};
  auto const serve = ::open((at.database_.string() + ".serve.lock").c_str(), O_RDWR | O_CREAT, 0600);
  auto const work  = ::open((at.database_.string() + ".centuriond.lock").c_str(), O_RDWR | O_CREAT, 0600);
  REQUIRE(::flock(serve, LOCK_EX | LOCK_NB) == 0);
  REQUIRE(::flock(work, LOCK_EX | LOCK_NB) == 0);
  CHECK(copies::backup(at.files(), "2.0", {.serve_ = serve, .work_ = work}).has_value());
  // Still held: another open file cannot lock it.
  auto const other = ::open((at.database_.string() + ".serve.lock").c_str(), O_RDONLY);
  CHECK(::flock(other, LOCK_SH | LOCK_NB) != 0);
  // A descriptor of another file, or of the lock another holds, is no proof.
  auto const wrong = copies::backup(at.files(), "2.0", {.serve_ = work, .work_ = work});
  REQUIRE_FALSE(wrong.has_value());
  CHECK(wrong.error().code_ == copies::code::failed);
  auto const not_held = copies::backup(at.files(), "2.0", {.serve_ = other, .work_ = work});
  REQUIRE_FALSE(not_held.has_value());
  CHECK(not_held.error().code_ == copies::code::busy);
  CHECK_FALSE(fs::exists(at.slot(2)));
  ::close(other);
  ::close(serve);
  ::close(work);
}

TEST_CASE("without room nothing is written", "[database_copy]") {
  auto const at   = home{};
  auto const full = copies::probes{.free_ = [](fs::path const&) { return std::uint64_t{0}; }, .reached_ = {}};
  auto const none = copies::backup(at.files(), "2.0", {}, full);
  REQUIRE_FALSE(none.has_value());
  CHECK(none.error().code_ == copies::code::no_room);
  CHECK_FALSE(fs::exists(at.slot(1)));
  static_cast<void>(at.copy("one"));
  at.write("new");
  auto const put = at.back("one", full);
  REQUIRE_FALSE(put.has_value());
  CHECK(put.error().code_ == copies::code::no_room);
  CHECK(at.state() == "old;new;|old;new;");
}

TEST_CASE("an interrupted restore can be finished, or undone", "[database_copy]") {
  for (auto const* step : {"journal", "replaced"}) {
    for (auto const undo : {false, true}) {
      INFO(step << (undo ? " undo" : " finish"));
      auto const at = home{};
      static_cast<void>(at.copy("one"));
      at.write("new");
      static_cast<void>(at.copy("unrelated"));
      auto const stopped = at.back("one", stop_at(step));
      REQUIRE_FALSE(stopped.has_value());
      CHECK(stopped.error().code_ == copies::code::unfinished);
      auto const owed = copies::unfinished(at.database_);
      REQUIRE(owed.has_value());
      REQUIRE(owed->has_value());
      CHECK((**owed).from_ == at.root_ / "one");
      CHECK((**owed).set_aside_ == at.slot(1));

      auto const refused = at.back("unrelated");
      REQUIRE_FALSE(refused.has_value());
      CHECK(refused.error().code_ == copies::code::unfinished);
      auto const copied = copies::backup(at.files(), "2.0");
      REQUIRE_FALSE(copied.has_value());
      CHECK(copied.error().code_ == copies::code::unfinished);

      auto const done = undo ? at.back(at.slot(1)) : at.back("one");
      REQUIRE(done.has_value());
      CHECK(at.state() == (undo ? "old;new;|old;new;" : "old;|old;"));
      CHECK(fs::exists(at.slot(2) / "copy.json"));
      CHECK_FALSE(fs::exists(copies::journal_file(at.database_)));
    }
  }
}

TEST_CASE("stopped before the journal, the databases are as they were", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  at.write("new");
  REQUIRE_FALSE(at.back("one", stop_at("staged")).has_value());
  CHECK(at.state() == "old;new;|old;new;");
  CHECK_FALSE(fs::exists(copies::journal_file(at.database_)));
  CHECK(at.back("one").has_value());
  CHECK(at.state() == "old;|old;");
}

TEST_CASE("the files a link leads to are replaced, not the link", "[database_copy]") {
  auto const at = home{};
  fs::create_directory(at.root_ / "far");
  fs::rename(at.database_, at.root_ / "far" / "real.db");
  fs::create_symlink(at.root_ / "far" / "real.db", at.database_);
  CHECK(at.files().database_ == at.root_ / "far" / "real.db");
  static_cast<void>(at.copy("one"));
  at.write("new");
  REQUIRE(at.back("one").has_value());
  CHECK(fs::is_symlink(at.database_));
  CHECK(at.state() == "old;|old;");
}

TEST_CASE("a file the copy does not hold is removed after it was set aside", "[database_copy]") {
  auto const at = home{};
  fs::remove(at.store_);
  auto const made = at.copy("one");
  CHECK(made.files_[1].sha256_.empty());
  at.write("new");
  REQUIRE(at.back("one").has_value());
  CHECK_FALSE(fs::exists(at.store_));
  CHECK(values(at.slot(1) / "store.db") == "new;");
}

TEST_CASE("there is nothing to copy without a file", "[database_copy]") {
  auto const at = home{};
  CHECK_FALSE(copies::select(":memory:").has_value());
  auto const empty = copies::select(at.root_ / "none" / "centurion.db");
  REQUIRE(empty.has_value());
  auto const copied = copies::backup(*empty, "2.0");
  REQUIRE_FALSE(copied.has_value());
  CHECK(copied.error().code_ == copies::code::no_database);
  CHECK_FALSE(fs::exists(copies::backups_folder(*empty)));
}

TEST_CASE("an open connection refuses a copy and a restore, by whatever name it has the files", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  at.write("new");
  fs::create_symlink(at.database_, at.root_ / "second.db");
  for (auto const& name : {at.database_, at.root_ / "second.db", at.store_}) {
    INFO(name);
    auto const open = live{name};
    open.add("held");
    auto const copied = copies::backup(at.files(), "2.0");
    REQUIRE_FALSE(copied.has_value());
    CHECK(copied.error().code_ == copies::code::busy);
    auto const put = at.back("one");
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code_ == copies::code::busy);
    CHECK_FALSE(fs::exists(at.slot(1)));
    CHECK_FALSE(fs::exists(copies::journal_file(at.database_)));
  }
  CHECK(at.back("one").has_value());
}

TEST_CASE("the locks and the journal of a linked database are found by every name", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  at.write("new");
  fs::create_symlink(at.database_, at.root_ / "data" / "link.db");
  auto linked = copies::select(at.root_ / "data" / "link.db");
  REQUIRE(linked.has_value());
  linked->store_       = at.store_;
  linked->named_store_ = at.store_;
  for (auto const* suffix : {".serve.lock", ".centuriond.lock"}) {
    auto const path = at.database_.string() + suffix;
    auto const held = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    REQUIRE(::flock(held, LOCK_EX | LOCK_NB) == 0);
    auto const put = copies::restore(*linked, at.root_ / "one", "2.0");
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code_ == copies::code::busy);
    ::close(held);
  }
  REQUIRE_FALSE(copies::restore(*linked, at.root_ / "one", "2.0", {}, stop_at("journal")).has_value());
  for (auto const& name : {at.database_, at.root_ / "data" / "link.db"}) {
    auto const owed = copies::unfinished(name);
    REQUIRE(owed.has_value());
    CHECK(owed->has_value());
  }
  CHECK(at.back("one").has_value());
}

TEST_CASE("a restore that is killed at any step can be finished, or undone", "[database_copy]") {
  auto kills = 0;
  for (auto nth = 1;; ++nth) {
    auto done = false;
    for (auto const undo : {false, true}) {
      INFO("step " << nth << (undo ? " undo" : " finish"));
      auto const at = home{};
      static_cast<void>(at.copy("one"));
      leave_logged(at.database_, "new");
      leave_logged(at.store_, "new");
      if (!killed_at(at, nth, "one")) {
        done = true;
        break;
      }
      ++kills;
      auto const owed = copies::unfinished(at.database_);
      REQUIRE(owed.has_value());
      if (!owed->has_value()) {
        // Before the first change, or after both files were replaced.
        auto const state = at.state();
        CHECK((state == "old;new;|old;new;" || state == "old;|old;"));
        CHECK(at.back("one").has_value());
        continue;
      }
      auto const ended = undo ? at.back(at.slot(1)) : at.back("one");
      REQUIRE(ended.has_value());
      CHECK(at.state() == (undo ? "old;new;|old;new;" : "old;|old;"));
      // What stood half way is kept: never taken by itself, but put back when named.
      CHECK(std::ranges::none_of(copies::candidates(at.files()), [&](auto const& each) { return each.folder_ == at.slot(2); }));
      CHECK(copies::check(at.files(), at.slot(2)).has_value());
      CHECK(at.back(at.slot(2)).has_value());
    }
    if (done) {
      break;
    }
  }
  CHECK(kills >= 16);
}

TEST_CASE("a log that the standing file still needs is written into it before it is removed", "[database_copy]") {
  for (auto nth = 3; nth <= 6; ++nth) {
    INFO("step " << nth);
    auto const at = home{};
    static_cast<void>(at.copy("one"));
    half_checkpoint(at.database_);
    REQUIRE(killed_at(at, nth, "one"));
    REQUIRE(at.back("one").has_value());
    // What stood when it was killed was whole by itself: a checked copy of it could be made.
    CHECK(fs::exists(at.slot(2) / "copy.json"));
    CHECK(at.state() == "old;|old;");
  }
}

TEST_CASE("a restore already begun ends although what stands is damaged", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  at.write("new");
  REQUIRE_FALSE(at.back("one", stop_at("journal")).has_value());
  spoil(at.database_);
  auto const done = at.back("one");
  REQUIRE(done.has_value());
  CHECK(at.state() == "old;|old;");
  CHECK(bytes(at.slot(2) / "engine.db").contains("jjjj"));
  CHECK_FALSE(fs::exists(at.slot(2) / "copy.json"));
}

TEST_CASE("a damaged database that stands is reported, refused, and can be moved away", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  at.write("new");
  spoil(at.database_);
  auto const checked = copies::check(at.files(), at.root_ / "one");
  REQUIRE(checked.has_value());
  CHECK(checked->standing_ == "damaged");
  auto const refused = at.back("one");
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == copies::code::damaged);
  CHECK(refused.error().message_.contains("make an empty file"));
  CHECK_FALSE(fs::exists(at.slot(1)));
  fs::rename(at.database_, at.root_ / "damaged.db");
  std::ofstream{at.database_}.close();
  REQUIRE(at.back("one").has_value());
  CHECK(at.state() == "old;|old;");
}

TEST_CASE("a check tells a sound copy from a lack of room", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  auto const full  = copies::probes{.free_ = [](fs::path const&) { return std::uint64_t{0}; }, .reached_ = {}};
  auto const found = copies::check(at.files(), at.root_ / "one", full);
  REQUIRE(found.has_value());
  CHECK(found->no_room_.contains("MB of free space are needed"));
  CHECK(found->standing_ == "sound");
  auto const roomy = copies::check(at.files(), at.root_ / "one");
  REQUIRE(roomy.has_value());
  CHECK(roomy->no_room_.empty());
}

TEST_CASE("a link that leads nowhere is an error, never no file", "[database_copy]") {
  auto const at = home{};
  fs::remove(at.database_);
  fs::create_symlink(at.root_ / "not-mounted" / "centurion.db", at.database_);
  auto const selected = copies::select(at.database_);
  REQUIRE_FALSE(selected.has_value());
  CHECK(selected.error().message_.contains("leads nowhere"));
  fs::remove(at.database_);
  fs::rename(at.root_ / "data", at.root_ / "moved");
  fs::create_symlink(at.root_ / "not-mounted", at.root_ / "data");
  CHECK_FALSE(copies::select(at.database_).has_value());
}

TEST_CASE("left files are cleared away", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  std::ofstream{at.database_.string() + ".restore-new"} << "left";
  CHECK(at.copy("two").files_.size() == 2);
  CHECK_FALSE(fs::exists(at.database_.string() + ".restore-new"));
  // A rollback journal left beside a file that is gone would be read into the one that comes.
  fs::remove(at.database_);
  std::ofstream{at.database_.string() + "-journal"} << "left";
  auto const put = at.back("one/");
  REQUIRE(put.has_value());
  CHECK(*put == at.slot(1));
  CHECK_FALSE(fs::exists(at.database_.string() + "-journal"));
  CHECK(at.state() == "old;|old;");
}

TEST_CASE("a file moved over a database while it is restored is not replaced", "[database_copy]") {
  for (auto const* step : {"checkpointed", "cleared"}) {
    INFO(step);
    auto const at = home{};
    static_cast<void>(at.copy("one"));
    at.write("new");
    auto const other = at.root_ / "other.db";
    live{other}.add("other");
    auto const swap = copies::probes{.free_ = {}, .reached_ = [&](std::string_view reached) {
                                       if (reached == step && fs::exists(other)) {
                                         fs::rename(other, at.database_);
                                       }
                                       return true;
                                     }};
    auto const put  = at.back("one", swap);
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code_ == copies::code::unfinished);
    CHECK(put.error().message_.contains("replaced by another file"));
    CHECK(values(at.database_) == "other;");
    REQUIRE(at.back("one").has_value());
    CHECK(at.state() == "old;|old;");
    CHECK(values(at.slot(2) / "engine.db") == "other;");
  }
}

TEST_CASE("where nothing stood, the words say how to do without a copy that is gone", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  fs::remove(at.database_);
  fs::remove(at.store_);
  REQUIRE_FALSE(at.back("one", stop_at("journal")).has_value());
  fs::remove_all(at.root_ / "one");
  auto const owed = copies::unfinished(at.database_);
  REQUIRE(owed.has_value());
  REQUIRE(owed->has_value());
  CHECK(copies::advice(**owed).contains("delete the database, the store and " + copies::journal_file(at.database_).string()));
}

TEST_CASE("no other process can write while a backup is made or what stands is set aside", "[database_copy]") {
  REQUIRE(std::system("command -v sqlite3 >/dev/null") == 0);
  auto const at = home{};
  // Another program, not a fork of this one, which would inherit what SQLite remembers of its own locks.
  auto const writes = [](fs::path const& file) {
    return std::system(std::format("sqlite3 '{}' \"INSERT INTO t VALUES('other')\" >/dev/null 2>&1", file.string()).c_str()) == 0;
  };
  auto       looked = 0;
  auto const probe  = copies::probes{.free_ = {}, .reached_ = [&](std::string_view step) {
                                      if (step == "copied") {
                                        ++looked;
                                        CHECK_FALSE(writes(at.database_));
                                        CHECK_FALSE(writes(at.store_));
                                      }
                                      return true;
                                     }};
  auto const made   = copies::backup(at.files(), "2.0", {}, probe);
  REQUIRE(made.has_value());
  CHECK(looked == 2);
  CHECK(made->version_ == "1.0");
  REQUIRE(copies::restore(at.files(), made->folder_, "2.0", {}, probe).has_value());
  CHECK(looked == 4);
  CHECK(writes(at.database_));
}

namespace {

namespace estore = centurion::engine::store;

auto moment() -> estore::timestamp {
  return std::chrono::floor<estore::timestamp::duration>(std::chrono::system_clock::now());
}

// A home whose engine database is the engine's own, with runs.
struct working {
  home at_;

  working() {
    fs::remove(at_.database_);
    begin_database();
    live{at_.store_}.run("CREATE TABLE _centurion_migrations(version INTEGER, installed_on TEXT);"
                         "INSERT INTO _centurion_migrations VALUES(1, 'first')");
  }
  auto begin_database() const -> void {
    auto opened = estore::database::open({.path_ = at_.database_, .create_ = true});
    REQUIRE(opened.has_value());
    REQUIRE(estore::migrate(*opened).has_value());
    auto const defined = estore::workflow_repository{*opened}.insert_definition(estore::workflow_definition{
        .id_                    = "01980000-0000-7000-8000-000000000001",
        .name_                  = "waits",
        .version_               = 1,
        .source_                = "return 1\n",
        .source_sha256_         = std::string(64, 'a'),
        .lua_version_           = "5.5",
        .engine_version_        = "1",
        .capabilities_json_     = "{}",
        .default_policy_json_   = "{}",
        .origin_                = estore::workflow_origin::file,
        .created_by_session_id_ = std::nullopt,
        .created_at_            = moment(),
    });
    REQUIRE(defined.has_value());
  }
  auto add_run(int number, int first_event = 0) const -> void {
    auto opened = estore::database::open({.path_ = at_.database_, .create_ = false});
    REQUIRE(opened.has_value());
    auto const id      = [](int kind, int of) { return std::format("01980000-0000-7000-800{}-{:012}", kind, of); };
    auto const created = estore::workflow_repository{*opened}.create_run(estore::new_workflow_run{
        .id_                    = id(1, number),
        .definition_id_         = "01980000-0000-7000-8000-000000000001",
        .parent_run_id_         = std::nullopt,
        .root_run_id_           = std::nullopt,
        .continued_from_run_id_ = std::nullopt,
        .history_generation_    = 0,
        .parent_command_key_    = std::nullopt,
        .input_json_            = "{}",
        .policy_snapshot_json_  = "{}",
        .budget_snapshot_json_  = "{}",
        .auto_resume_           = true,
        .event_id_              = id(2, first_event == 0 ? number : first_event),
        .correlation_id_        = id(3, number),
        .started_payload_json_  = R"({"schema_version":1})",
        .created_at_            = moment(),
    });
    INFO((created ? std::string{} : std::string{created.error().message()}));
    REQUIRE(created.has_value());
  }
  [[nodiscard]] auto backup() const -> copies::manifest {
    auto made = copies::backup(at_.files(), "9.0");
    REQUIRE(made.has_value());
    return *made;
  }
  // Which of the older backups went.
  [[nodiscard]] auto pruned(copies::manifest const& newest) const -> std::vector<bool> {
    auto const older = copies::prune(at_.files(), newest);
    REQUIRE(older.has_value());
    auto out = std::vector<bool>{};
    for (auto const& each : *older) {
      CHECK(each.removed_ == !fs::exists(each.backup_.folder_));
      CHECK((each.removed_ || !each.why_.empty()));
      out.push_back(each.removed_);
    }
    return out;
  }
};

} // namespace

TEST_CASE("an older backup of the same version goes when the newer holds all of it", "[database_copy]") {
  auto const at = working{};
  at.add_run(1);
  static_cast<void>(at.backup());
  at.add_run(2);
  CHECK(at.pruned(at.backup()) == std::vector{true});
  CHECK(copies::candidates(at.at_.files()).size() == 1);
}

TEST_CASE("a backup by hand after an update keeps the way back, and three updates keep two versions", "[database_copy]") {
  auto const at = working{};
  at.add_run(1);
  at.at_.used_by("1.0");
  static_cast<void>(at.backup()); // before the first update
  at.at_.used_by("1.1");
  CHECK(at.pruned(at.backup()) == std::vector{false}); // by hand, on the newer
  CHECK(at.pruned(at.backup()) == std::vector{true, false});
  at.at_.used_by("1.2");
  // 1.0 now has backups of two newer versions.
  CHECK(at.pruned(at.backup()) == std::vector{false, true});
  auto versions = std::vector<std::string>{};
  for (auto const& each : copies::candidates(at.at_.files())) {
    versions.push_back(each.version_);
  }
  CHECK(versions == std::vector<std::string>{"1.2", "1.1"});
  // 1.10 is newer than 1.9.
  at.at_.used_by("1.9");
  static_cast<void>(at.pruned(at.backup()));
  at.at_.used_by("1.10");
  static_cast<void>(at.pruned(at.backup()));
  CHECK(copies::candidates(at.at_.files()).front().version_ == "1.10");
  CHECK(copies::candidates(at.at_.files()).back().version_ == "1.9");
}

TEST_CASE("a backup that holds what the newer does not is kept", "[database_copy]") {
  auto const at = working{};
  at.add_run(1);
  auto const early = at.backup();
  at.add_run(2);
  static_cast<void>(at.backup());
  // An older backup is copied by hand over the database: the same file, with other runs.
  fs::copy_file(early.folder_ / "engine.db", at.at_.database_, fs::copy_options::overwrite_existing);
  CHECK(at.pruned(at.backup()) == std::vector{false, true});
}

TEST_CASE("a backup of another database or store, or one that was set aside, is kept", "[database_copy]") {
  auto const at = working{};
  at.add_run(1);
  auto const first = at.backup();
  REQUIRE(copies::restore(at.at_.files(), first.folder_, "9.0").has_value());
  live{at.at_.store_}.run("UPDATE _centurion_migrations SET installed_on = 'again'");
  CHECK(at.pruned(at.backup()) == std::vector{false});
  CHECK(copies::kept(at.at_.files()).size() == 3);
  live{at.at_.store_}.run("UPDATE _centurion_migrations SET installed_on = 'first'");
  auto const second = at.backup();
  fs::remove(at.at_.database_);
  std::this_thread::sleep_for(std::chrono::milliseconds{1100});
  at.begin_database();
  at.add_run(1);
  for (auto const gone : at.pruned(at.backup())) {
    CHECK_FALSE(gone);
  }
  CHECK(fs::exists(second.folder_));
}

TEST_CASE("two stores begun in the same second are told apart by their random mark", "[database_copy]") {
  auto const at = working{};
  // A backup with no run is held by every newer one, so only the files' identity can keep it.
  static_cast<void>(at.backup());
  live{at.at_.store_}.run("CREATE TABLE store_marks(id INTEGER, value TEXT); INSERT INTO store_marks VALUES(1, 'one')");
  // The first was made before the store had a mark, as with a store of an earlier release: the times decide.
  CHECK(at.pruned(at.backup()) == std::vector{true});
  live{at.at_.store_}.run("UPDATE store_marks SET value = 'another'");
  CHECK(at.pruned(at.backup()) == std::vector{false});
}

TEST_CASE("a damaged backup is not one of two newer versions, and every kept one is named", "[database_copy]") {
  auto const at = working{};
  at.add_run(1);
  at.at_.used_by("1.0");
  static_cast<void>(at.backup());
  at.at_.used_by("1.1");
  auto const damaged = at.backup();
  std::ofstream{damaged.folder_ / "engine.db", std::ios::app} << "x";
  at.at_.used_by("1.2");
  CHECK(at.pruned(at.backup()) == std::vector{false, false});
  // One of an unknown version is named too.
  auto text = std::string{};
  {
    auto file = std::ifstream{damaged.folder_ / "copy.json"};
    text.assign(std::istreambuf_iterator<char>{file}, {});
  }
  auto const version = text.find(R"("version":"1.1")");
  REQUIRE(version != std::string::npos);
  text.replace(version, 15, R"("version":"unknown")");
  std::ofstream{damaged.folder_ / "copy.json"} << text;
  auto const older = copies::prune(at.at_.files(), at.backup());
  REQUIRE(older.has_value());
  CHECK(std::ranges::any_of(*older, [&](auto const& each) { return each.backup_.folder_ == damaged.folder_ && !each.removed_; }));
}

TEST_CASE("a backup that holds rows of the store which the newer does not is kept", "[database_copy]") {
  auto const at = working{};
  at.add_run(1);
  live{at.at_.store_}.run("CREATE TABLE people(id TEXT PRIMARY KEY, name TEXT); INSERT INTO people VALUES('a', 'anna')");
  static_cast<void>(at.backup());
  live{at.at_.store_}.run("DELETE FROM people");
  CHECK(at.pruned(at.backup()) == std::vector{false});
  // The same key with other words is not the same row.
  live{at.at_.store_}.run("INSERT INTO people VALUES('a', 'ann')");
  auto const older = at.pruned(at.backup());
  REQUIRE(older.size() == 2);
  CHECK_FALSE(older.back());
}

TEST_CASE("a backup of a history the newer did not take is kept, whatever the counts say", "[database_copy]") {
  auto const at    = working{};
  auto const empty = at.backup();
  at.add_run(1);
  auto const taken = at.backup();
  REQUIRE(copies::restore(at.at_.files(), empty.folder_, "9.0").has_value());
  // The same run with as many events, one of them another.
  at.add_run(1, 7);
  static_cast<void>(at.pruned(at.backup()));
  CHECK(fs::exists(taken.folder_));
}

TEST_CASE("a restore cut off after both files were replaced leaves only its note", "[database_copy]") {
  auto const at = working{};
  at.add_run(1);
  auto const first = at.backup();
  at.add_run(2);
  auto replaced  = 0;
  auto probe     = copies::probes{};
  probe.reached_ = [&](std::string_view step) { return step != "replaced" || ++replaced < 2; };
  REQUIRE_FALSE(copies::restore(at.at_.files(), first.folder_, "9.0", {}, probe).has_value());
  auto const owed = copies::unfinished(at.at_.database_);
  REQUIRE(owed.has_value());
  CHECK_FALSE(owed->has_value());
  CHECK(copies::restore(at.at_.files(), first.folder_, "9.0").has_value());
  CHECK_FALSE(fs::exists(copies::journal_file(at.at_.database_)));
}

TEST_CASE("a copy set aside from an unfinished restore can be put back when named", "[database_copy]") {
  auto const at = working{};
  at.add_run(1);
  auto const first = at.backup();
  at.add_run(2);
  auto probe     = copies::probes{};
  probe.reached_ = [](std::string_view step) { return step != "replaced"; };
  REQUIRE_FALSE(copies::restore(at.at_.files(), first.folder_, "9.0", {}, probe).has_value());
  auto const half = copies::restore(at.at_.files(), first.folder_, "9.0");
  REQUIRE(half.has_value());
  auto const kept = copies::kept(at.at_.files());
  REQUIRE(kept.front().half_);
  CHECK(copies::restore(at.at_.files(), *half, "9.0").has_value());
}

TEST_CASE("a store that names another database gives no version", "[database_copy]") {
  auto const at = working{};
  live{at.at_.store_}.run("CREATE TABLE store_identity(id INTEGER, engine_database TEXT);"
                          "INSERT INTO store_identity VALUES(1, '/elsewhere/centurion.db')");
  CHECK(at.backup().version_ == "unknown");
}

TEST_CASE("a home that was really moved gives no version", "[database_copy]") {
  auto const at = home{};
  fs::remove(at.store_);
  REQUIRE(centurion::store::record_use(at.store_, centurion::store::identity_of(at.database_), "9.0").has_value());
  CHECK(copies::standing_version(at.files()) == "9.0");
  fs::rename(at.root_ / "data", at.root_ / "moved");
  auto const moved = copies::select(at.root_ / "moved" / "centurion.db");
  REQUIRE(moved.has_value());
  CHECK(copies::standing_version(*moved) == "unknown");
  auto const made = copies::backup(*moved, "9.1");
  REQUIRE(made.has_value());
  CHECK(made->version_ == "unknown");
}

TEST_CASE("a question about the version that fails is never all well", "[database_copy]") {
  auto const at = home{};
  // The column is not the one asked for, though the store has a version to give.
  CHECK(copies::standing_version(at.files()) == "1.0");
  live{at.store_}.run("CREATE TABLE store_identity(id INTEGER, other TEXT); INSERT INTO store_identity VALUES(1, 'x')");
  CHECK(copies::standing_version(at.files()) == "unknown");
}

TEST_CASE("a home moved while a restore is half way still has an unfinished restore", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  at.write("new");
  auto const stop = copies::probes{.free_ = {}, .reached_ = [](std::string_view step) { return step != "replaced"; }};
  REQUIRE_FALSE(at.back("one", stop).has_value());
  fs::rename(at.root_ / "data", at.root_ / "moved");
  auto const owed = copies::unfinished(at.root_ / "moved" / "centurion.db");
  REQUIRE(owed.has_value());
  REQUIRE(owed->has_value());
  auto const words = copies::advice(**owed);
  CHECK(words.contains("moved"));
  CHECK(words.contains((at.root_ / "data").string()));
}

TEST_CASE("what a cut-off backup or a failed restore leaves is removed", "[database_copy]") {
  auto const at = working{};
  at.add_run(1);
  auto const first = at.backup();
  auto       probe = copies::probes{};
  auto       cut   = fs::path{};
  probe.reached_   = [&](std::string_view step) {
    if (step != "copied") {
      return true;
    }
    cut = copies::backups_folder(at.at_.files()) / "000002";
    if (!fs::exists(cut.parent_path() / "000007")) {
      fs::copy(cut, cut.parent_path() / "000007", fs::copy_options::recursive);
    }
    return true;
  };
  static_cast<void>(copies::backup(at.at_.files(), "9.0", {}, probe));
  // Left as a killed backup leaves it, beside a folder that this command did not make.
  auto const left    = copies::backups_folder(at.at_.files()) / "000007";
  auto const foreign = copies::backups_folder(at.at_.files()) / "000008";
  fs::create_directories(foreign);
  auto const older = copies::prune(at.at_.files(), at.backup());
  REQUIRE(older.has_value());
  CHECK_FALSE(fs::exists(left));
  CHECK(fs::exists(foreign));
  // A restore that fails with nothing changed leaves no copy of its own behind.
  auto const newest = at.backup();
  auto const count  = copies::kept(at.at_.files()).size();
  fs::create_directory(at.at_.database_.string() + ".restore-new");
  std::ofstream{at.at_.database_.string() + ".restore-new/x"} << "x";
  CHECK_FALSE(copies::restore(at.at_.files(), newest.folder_, "9.0").has_value());
  CHECK(copies::kept(at.at_.files()).size() == count);
}

TEST_CASE("a command takes the use lock in a folder it may not write", "[centurion][database_copy]") {
  namespace fs      = std::filesystem;
  auto const folder = fs::temp_directory_path() / std::format("centurion-unwritable-{}", ::getpid());
  fs::remove_all(folder);
  fs::create_directories(folder);
  std::ofstream{folder / "centurion.db.use.lock"}.close();
  fs::permissions(folder / "centurion.db.use.lock", fs::perms::owner_read);
  fs::permissions(folder, fs::perms::owner_read | fs::perms::owner_exec);
  auto const held = centurion::host::database_copy::hold_use(folder / "centurion.db", false, std::chrono::milliseconds{0});
  CHECK(held.has_value());
  fs::permissions(folder, fs::perms::owner_all);
  fs::remove_all(folder);
}
