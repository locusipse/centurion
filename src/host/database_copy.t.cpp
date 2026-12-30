// Copies of the database and the store, and putting one back. Every case works in a temporary folder of its own.
#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>

import centurion.host.database_copy;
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
  [[nodiscard]] auto copy(std::string const& name, std::string const& of = "1.0") const -> copies::manifest {
    auto out = copies::copy(files(), root_ / name, of, "2.0");
    REQUIRE(out.has_value());
    return *out;
  }
  [[nodiscard]] auto back(std::string const& from, std::string const& aside, copies::probes const& probe = {},
                          std::string const& for_version = "1.0") const {
    return copies::restore(
        files(),
        {.from_ = root_ / from, .for_ = for_version, .standing_ = "2.0", .keep_aside_ = root_ / aside, .written_by_ = "2.0"}, {},
        probe);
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
auto killed_at(home const& at, int nth, std::string const& from, std::string const& aside, std::string const& for_version)
    -> bool {
  return in_child([&] {
    auto       count = 0;
    auto const probe = copies::probes{.free_ = {}, .reached_ = [&](std::string_view) {
                                        if (++count == nth) {
                                          ::kill(::getpid(), SIGKILL);
                                        }
                                        return true;
                                      }};
    static_cast<void>(at.back(from, aside, probe, for_version));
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
    CHECK(made.of_ == "1.0");
  }
  CHECK(values(at.root_ / "one" / "engine.db") == "old;logged;");
  at.write("new");
  auto const aside = at.back("one", "aside");
  REQUIRE(aside.has_value());
  CHECK(*aside == at.root_ / "aside");
  CHECK(at.state() == "old;logged;|old;");
  CHECK(values(at.root_ / "aside" / "engine.db") == "old;logged;new;");
  CHECK_FALSE(fs::exists(copies::journal_file(at.database_)));
}

TEST_CASE("a copy is put back only for its Centurion, on its files, and whole", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  at.write("new");
  auto const state   = at.state();
  auto const refused = [&](auto const& result, copies::code why) {
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == why);
    CHECK(at.state() == state);
    CHECK_FALSE(fs::exists(at.root_ / "aside"));
  };

  refused(at.back("one", "aside", {}, "1.1"), copies::code::other_centurion);
  refused(at.back("nothing", "aside"), copies::code::not_a_copy);
  fs::create_directory(at.root_ / "begun");
  fs::copy_file(at.root_ / "one" / "engine.db", at.root_ / "begun" / "engine.db");
  refused(at.back("begun", "aside"), copies::code::not_a_copy);

  auto const elsewhere = copies::select(at.root_ / "data" / "another.db");
  REQUIRE(elsewhere.has_value());
  auto const other = copies::check(*elsewhere, at.root_ / "one", "1.0");
  REQUIRE_FALSE(other.has_value());
  CHECK(other.error().code_ == copies::code::other_files);

  CHECK(copies::check(at.files(), at.root_ / "one", "1.0").has_value());
  CHECK(at.state() == state);

  std::ofstream{at.root_ / "one" / "store.db", std::ios::app} << "x";
  refused(at.back("one", "aside"), copies::code::damaged);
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
    auto const copied = copies::copy(at.files(), at.root_ / "two", "1.0", "2.0");
    REQUIRE_FALSE(copied.has_value());
    CHECK(copied.error().code_ == copies::code::busy);
    CHECK_FALSE(fs::exists(at.root_ / "two"));
    auto const put = at.back("one", "aside");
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
  CHECK(copies::copy(at.files(), at.root_ / "one", "1.0", "2.0", {.serve_ = serve, .work_ = work}).has_value());
  // Still held: another open file cannot lock it.
  auto const other = ::open((at.database_.string() + ".serve.lock").c_str(), O_RDONLY);
  CHECK(::flock(other, LOCK_SH | LOCK_NB) != 0);
  // A descriptor of another file, or of the lock another holds, is no proof.
  auto const wrong = copies::copy(at.files(), at.root_ / "two", "1.0", "2.0", {.serve_ = work, .work_ = work});
  REQUIRE_FALSE(wrong.has_value());
  CHECK(wrong.error().code_ == copies::code::failed);
  auto const not_held = copies::copy(at.files(), at.root_ / "two", "1.0", "2.0", {.serve_ = other, .work_ = work});
  REQUIRE_FALSE(not_held.has_value());
  CHECK(not_held.error().code_ == copies::code::busy);
  CHECK_FALSE(fs::exists(at.root_ / "two"));
  ::close(other);
  ::close(serve);
  ::close(work);
}

TEST_CASE("without room, or over a folder that is there, nothing is written", "[database_copy]") {
  auto const at   = home{};
  auto const full = copies::probes{.free_ = [](fs::path const&) { return std::uint64_t{0}; }, .reached_ = {}};
  auto const none = copies::copy(at.files(), at.root_ / "one", "1.0", "2.0", {}, full);
  REQUIRE_FALSE(none.has_value());
  CHECK(none.error().code_ == copies::code::no_room);
  CHECK_FALSE(fs::exists(at.root_ / "one"));
  static_cast<void>(at.copy("one"));
  auto const again = copies::copy(at.files(), at.root_ / "one", "1.0", "2.0");
  REQUIRE_FALSE(again.has_value());
  CHECK(again.error().code_ == copies::code::exists);
  CHECK(copies::check(at.files(), at.root_ / "one", "1.0").has_value());
  at.write("new");
  auto const put = at.back("one", "aside", full);
  REQUIRE_FALSE(put.has_value());
  CHECK(put.error().code_ == copies::code::no_room);
  auto const over = at.back("one", "one");
  REQUIRE_FALSE(over.has_value());
  CHECK(over.error().code_ == copies::code::exists);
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
      auto const stopped = at.back("one", "aside", stop_at(step));
      REQUIRE_FALSE(stopped.has_value());
      CHECK(stopped.error().code_ == copies::code::unfinished);
      auto const owed = copies::unfinished(at.database_);
      REQUIRE(owed.has_value());
      REQUIRE(owed->has_value());
      CHECK((**owed).from_ == at.root_ / "one");
      CHECK((**owed).set_aside_ == at.root_ / "aside");

      auto const refused = at.back("unrelated", "aside-2");
      REQUIRE_FALSE(refused.has_value());
      CHECK(refused.error().code_ == copies::code::unfinished);
      auto const copied = copies::copy(at.files(), at.root_ / "three", "1.0", "2.0");
      REQUIRE_FALSE(copied.has_value());
      CHECK(copied.error().code_ == copies::code::unfinished);

      auto const done = undo ? at.back("aside", "aside-2", {}, "2.0") : at.back("one", "aside-2");
      REQUIRE(done.has_value());
      CHECK(at.state() == (undo ? "old;new;|old;new;" : "old;|old;"));
      CHECK(fs::exists(at.root_ / "aside-2" / "copy.json"));
      CHECK_FALSE(fs::exists(copies::journal_file(at.database_)));
    }
  }
}

TEST_CASE("stopped before the journal, the databases are as they were", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  at.write("new");
  REQUIRE_FALSE(at.back("one", "aside", stop_at("staged")).has_value());
  CHECK(at.state() == "old;new;|old;new;");
  CHECK_FALSE(fs::exists(copies::journal_file(at.database_)));
  CHECK(at.back("one", "aside-2").has_value());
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
  REQUIRE(at.back("one", "aside").has_value());
  CHECK(fs::is_symlink(at.database_));
  CHECK(at.state() == "old;|old;");
}

TEST_CASE("a file the copy does not hold is removed after it was set aside", "[database_copy]") {
  auto const at = home{};
  fs::remove(at.store_);
  auto const made = at.copy("one");
  CHECK(made.files_[1].sha256_.empty());
  at.write("new");
  REQUIRE(at.back("one", "aside").has_value());
  CHECK_FALSE(fs::exists(at.store_));
  CHECK(values(at.root_ / "aside" / "store.db") == "new;");
}

TEST_CASE("there is nothing to copy without a file", "[database_copy]") {
  auto const at = home{};
  CHECK_FALSE(copies::select(":memory:").has_value());
  auto const empty = copies::select(at.root_ / "none" / "centurion.db");
  REQUIRE(empty.has_value());
  auto const copied = copies::copy(*empty, at.root_ / "one", "1.0", "2.0");
  REQUIRE_FALSE(copied.has_value());
  CHECK(copied.error().code_ == copies::code::no_database);
  CHECK_FALSE(fs::exists(at.root_ / "one"));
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
    auto const copied = copies::copy(at.files(), at.root_ / "two", "1.0", "2.0");
    REQUIRE_FALSE(copied.has_value());
    CHECK(copied.error().code_ == copies::code::busy);
    auto const put = at.back("one", "aside");
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code_ == copies::code::busy);
    CHECK_FALSE(fs::exists(at.root_ / "aside"));
    CHECK_FALSE(fs::exists(at.root_ / "two"));
    CHECK_FALSE(fs::exists(copies::journal_file(at.database_)));
  }
  CHECK(at.back("one", "aside").has_value());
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
  auto const asked     = copies::request{
      .from_ = at.root_ / "one", .for_ = "1.0", .standing_ = "2.0", .keep_aside_ = at.root_ / "aside", .written_by_ = "2.0"};
  for (auto const* suffix : {".serve.lock", ".centuriond.lock"}) {
    auto const path = at.database_.string() + suffix;
    auto const held = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    REQUIRE(::flock(held, LOCK_EX | LOCK_NB) == 0);
    auto const put = copies::restore(*linked, asked);
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code_ == copies::code::busy);
    ::close(held);
  }
  REQUIRE_FALSE(copies::restore(*linked, asked, {}, stop_at("journal")).has_value());
  for (auto const& name : {at.database_, at.root_ / "data" / "link.db"}) {
    auto const owed = copies::unfinished(name);
    REQUIRE(owed.has_value());
    CHECK(owed->has_value());
  }
  CHECK(at.back("one", "aside-2").has_value());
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
      if (!killed_at(at, nth, "one", "aside", "1.0")) {
        done = true;
        break;
      }
      ++kills;
      auto const owed = copies::unfinished(at.database_);
      REQUIRE(owed.has_value());
      if (!owed->has_value()) {
        CHECK(at.state() == "old;new;|old;new;");
        CHECK(at.back("one", "aside-2").has_value());
        continue;
      }
      auto const ended = undo ? at.back("aside", "aside-2", {}, "2.0") : at.back("one", "aside-2");
      REQUIRE(ended.has_value());
      CHECK(at.state() == (undo ? "old;new;|old;new;" : "old;|old;"));
      // What stood half way is kept, and is never put back by itself.
      auto const half = copies::check(at.files(), at.root_ / "aside-2", "2.0");
      REQUIRE_FALSE(half.has_value());
      CHECK(half.error().code_ == copies::code::not_a_copy);
      CHECK_FALSE(at.back("aside-2", "aside-3", {}, "2.0").has_value());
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
    REQUIRE(killed_at(at, nth, "one", "aside", "1.0"));
    REQUIRE(at.back("one", "aside-2").has_value());
    // What stood when it was killed was whole by itself: a checked copy of it could be made.
    CHECK(fs::exists(at.root_ / "aside-2" / "copy.json"));
    CHECK(at.state() == "old;|old;");
  }
}

TEST_CASE("a restore already begun ends although what stands is damaged", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  at.write("new");
  REQUIRE_FALSE(at.back("one", "aside", stop_at("journal")).has_value());
  spoil(at.database_);
  auto const done = at.back("one", "aside-2");
  REQUIRE(done.has_value());
  CHECK(at.state() == "old;|old;");
  CHECK(bytes(at.root_ / "aside-2" / "engine.db").contains("jjjj"));
  CHECK_FALSE(fs::exists(at.root_ / "aside-2" / "copy.json"));
}

TEST_CASE("a damaged database that stands is reported, refused, and can be moved away", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  at.write("new");
  spoil(at.database_);
  auto const checked = copies::check(at.files(), at.root_ / "one", "1.0");
  REQUIRE(checked.has_value());
  CHECK(checked->standing_ == "damaged");
  auto const refused = at.back("one", "aside");
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == copies::code::damaged);
  CHECK(refused.error().message_.contains("make an empty file"));
  CHECK_FALSE(fs::exists(at.root_ / "aside"));
  fs::rename(at.database_, at.root_ / "damaged.db");
  std::ofstream{at.database_}.close();
  REQUIRE(at.back("one", "aside").has_value());
  CHECK(at.state() == "old;|old;");
}

TEST_CASE("a check tells a sound copy from a lack of room", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  auto const full  = copies::probes{.free_ = [](fs::path const&) { return std::uint64_t{0}; }, .reached_ = {}};
  auto const found = copies::check(at.files(), at.root_ / "one", "1.0", full);
  REQUIRE(found.has_value());
  CHECK(found->no_room_.contains("MB of free space are needed"));
  CHECK(found->standing_ == "sound");
  auto const roomy = copies::check(at.files(), at.root_ / "one", "1.0");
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

TEST_CASE("folder names may end in a separator, and left files are cleared away", "[database_copy]") {
  auto const at   = home{};
  auto const made = copies::copy(at.files(), at.root_ / "one" / "", "1.0", "2.0");
  REQUIRE(made.has_value());
  CHECK(made->folder_ == at.root_ / "one");
  std::ofstream{at.database_.string() + ".restore-new"} << "left";
  CHECK(at.copy("two").files_.size() == 2);
  CHECK_FALSE(fs::exists(at.database_.string() + ".restore-new"));
  // A rollback journal left beside a file that is gone would be read into the one that comes.
  fs::remove(at.database_);
  std::ofstream{at.database_.string() + "-journal"} << "left";
  auto const put = at.back("one", "aside/");
  REQUIRE(put.has_value());
  CHECK(*put == at.root_ / "aside");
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
    auto const put  = at.back("one", "aside", swap);
    REQUIRE_FALSE(put.has_value());
    CHECK(put.error().code_ == copies::code::unfinished);
    CHECK(put.error().message_.contains("replaced by another file"));
    CHECK(values(at.database_) == "other;");
    REQUIRE(at.back("one", "aside-2").has_value());
    CHECK(at.state() == "old;|old;");
    CHECK(values(at.root_ / "aside-2" / "engine.db") == "other;");
  }
}

TEST_CASE("where nothing stood, the words say how to do without a copy that is gone", "[database_copy]") {
  auto const at = home{};
  static_cast<void>(at.copy("one"));
  fs::remove(at.database_);
  fs::remove(at.store_);
  REQUIRE_FALSE(at.back("one", "aside", stop_at("journal")).has_value());
  fs::remove_all(at.root_ / "one");
  auto const owed = copies::unfinished(at.database_);
  REQUIRE(owed.has_value());
  REQUIRE(owed->has_value());
  CHECK(copies::advice(**owed).contains("delete the database, the store and " + copies::journal_file(at.database_).string()));
}
