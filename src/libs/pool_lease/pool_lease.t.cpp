// What a lease lets its holder's commands do, and what a label hides.
#include <catch2/catch_test_macros.hpp>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

import std;
import centurion.pool_lease;

namespace {

namespace fs = std::filesystem;
using namespace centurion;

class temporary {
  fs::path _path;

public:
  temporary() {
    auto pattern = std::string{"/tmp/cn-lease-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _path = fs::canonical(pattern);
  }
  ~temporary() {
    auto ignored = std::error_code{};
    fs::remove_all(_path, ignored);
  }
  temporary(temporary const&)                                  = delete;
  auto               operator=(temporary const&) -> temporary& = delete;
  [[nodiscard]] auto path() const -> fs::path const& {
    return _path;
  }
};

auto label(std::vector<std::string> const& words) -> std::string {
  return pool_lease::label_of(words);
}

} // namespace

TEST_CASE("a lease is read only while its holder keeps it", "[pool-lease]") {
  auto const dir  = temporary{};
  auto const what = pool_lease::record{.database_ = (dir.path() / "c.db").string(), .holdings_ = {{"heavy", 2}}};
  auto       held = pool_lease::lease::make(what);
  REQUIRE(held.has_value());
  auto const path = held->path();
  auto const seen = pool_lease::read(path);
  REQUIRE(seen.has_value());
  CHECK(seen->database_ == what.database_);
  CHECK(seen->holdings_ == what.holdings_);

  SECTION("after it ends the name reads nothing") {
    held->end();
    CHECK_FALSE(pool_lease::read(path).has_value());
    CHECK_FALSE(fs::exists(path));
  }
  SECTION("a file no process keeps, as a killed holder leaves, reads nothing and is swept by the next lease") {
    auto const left = path.parent_path() / "left.lease";
    fs::copy_file(path, left);
    CHECK_FALSE(pool_lease::read(left).has_value());
    auto const next = pool_lease::lease::make(what);
    REQUIRE(next.has_value());
    CHECK_FALSE(fs::exists(left));
    CHECK(pool_lease::read(path).has_value()); // a kept one stays
  }
}

TEST_CASE("the leases a lease was taken under are followed while each is kept", "[pool-lease]") {
  auto const dir      = temporary{};
  auto const database = (dir.path() / "c.db").string();
  auto const ours     = [&](std::string_view named) { return named == database; };
  auto       outer    = pool_lease::lease::make({.database_ = database, .holdings_ = {{"heavy", 1}}});
  REQUIRE(outer.has_value());
  auto middle =
      pool_lease::lease::make({.database_ = database + "-other", .holdings_ = {{"heavy", 9}}, .parent_ = outer->path().string()});
  REQUIRE(middle.has_value());
  auto inner = pool_lease::lease::make({.database_ = database, .holdings_ = {{"gpu", 1}}, .parent_ = middle->path().string()});
  REQUIRE(inner.has_value());
  CHECK(pool_lease::holdings(inner->path(), ours) == std::vector<pool_lease::holding>{{"gpu", 1}, {"heavy", 1}});
  outer->end();
  CHECK(pool_lease::holdings(inner->path(), ours) == std::vector<pool_lease::holding>{{"gpu", 1}});

  // A lease that names itself ends the walk.
  auto const loop       = dir.path() / "c.db.leases" / "loop.lease";
  auto const text       = std::format("database {}\npool heavy 1\nparent {}\n", database, loop.string());
  auto const descriptor = ::open(loop.c_str(), O_WRONLY | O_CREAT, 0600);
  REQUIRE(descriptor >= 0);
  REQUIRE(::write(descriptor, text.data(), text.size()) == static_cast<::ssize_t>(text.size()));
  REQUIRE(::flock(descriptor, LOCK_EX) == 0);
  CHECK(pool_lease::holdings(loop, ours).size() == 1);
  // Another user could have written this one.
  REQUIRE(::fchmod(descriptor, 0666) == 0);
  CHECK(pool_lease::holdings(loop, ours).empty());
  ::close(descriptor);
}

TEST_CASE("a lease that drops its slots still leads to the ones above it", "[pool-lease]") {
  auto const dir      = temporary{};
  auto const database = (dir.path() / "c.db").string();
  auto const all      = [](std::string_view) { return true; };
  auto const outer    = pool_lease::lease::make({.database_ = database, .holdings_ = {{"heavy", 1}}});
  REQUIRE(outer.has_value());
  auto inner = pool_lease::lease::make({.database_ = database, .holdings_ = {{"gpu", 1}}, .parent_ = outer->path().string()});
  REQUIRE(inner.has_value());
  auto const path = inner->path();
  inner->drop_slots();
  CHECK(inner->path() == path);
  CHECK(pool_lease::holdings(path, all) == std::vector<pool_lease::holding>{{"heavy", 1}});
  inner->end();
  CHECK_FALSE(fs::exists(path));
}

TEST_CASE("where the database's directory cannot be written, the lease is in a private temporary one", "[pool-lease]") {
  auto const dir      = temporary{};
  auto const database = (dir.path() / "c.db").string();
  // A file in the directory's place, as a sandbox that denies the write.
  {
    std::ofstream{database + ".leases"} << "";
  }
  auto const  other    = temporary{};
  auto const* previous = std::getenv("TMPDIR");
  auto const  restore  = previous == nullptr ? std::optional<std::string>{} : std::optional<std::string>{previous};
  ::setenv("TMPDIR", other.path().c_str(), 1);
  auto const what = pool_lease::record{.database_ = database, .holdings_ = {{"heavy", 1}}};
  auto const own  = other.path() / std::format("centurion-pool-leases-{}", ::geteuid());
  {
    auto const held = pool_lease::lease::make(what);
    REQUIRE(held.has_value());
    CHECK(held->path().parent_path() == own);
    CHECK(pool_lease::read(held->path()).has_value());
    CHECK((fs::status(own).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
  }
  // One that others can write, or a link, is not used.
  fs::permissions(own, fs::perms::all);
  CHECK_FALSE(pool_lease::lease::make(what).has_value());
  fs::remove_all(own);
  fs::create_directory_symlink(dir.path(), own);
  CHECK_FALSE(pool_lease::lease::make(what).has_value());
  restore ? ::setenv("TMPDIR", restore->c_str(), 1) : ::unsetenv("TMPDIR");
}

TEST_CASE("a label shows a command line only when nothing in it looks secret", "[pool-lease][label]") {
  CHECK(label({"make", "test-all"}) == "make test-all");
  CHECK(label({"make", "-C", "$HOME/x", "line\nbreak"}) == "make -C $HOME/x line break");
  CHECK(label({"docker", "run", "-u", "1000", "image"}) == "docker run -u 1000 image");
  CHECK(label({"printf", "a\xff\xc3"
                         "b \xc3\xa9"}) == "printf a??b \xc3\xa9");
  CHECK(label({"/usr/bin/deploy", "--password", "my secret phrase"}) == "deploy …");
  CHECK(label({"curl", "-H", "Authorization: token 0123456789abcdef", "https://host/x"}) == "curl …");
  CHECK(label({"curl", "-H", "Authorization:Bearer zzz111"}) == "curl …");
  CHECK(label({"sh", "-c", "export TOKEN=\"aa bb\""}) == "sh -c …");
  CHECK(label({"login", "--pass", "hunter2"}) == "login …");
  CHECK(label({"curl", "-u", "bob:pw1"}) == "curl …");
  CHECK(label({"curl", "-ubob:pw1"}) == "curl …");
  CHECK(label({"env", "AUTH=abcd", "make"}) == "env …");
  CHECK(label({"env", "GITHUB_TOKEN=abc123", "make"}) == "env …");
  CHECK(label({"deploy", "--api-key", "abc"}) == "deploy …");
  CHECK(label({"git", "clone", "https://me:pw@host/x"}) == "git …");
  CHECK(label({"sh", "-c", "./build ghp_0123456789abcdef"}) == "sh -c …");
  CHECK(label({"/bin/sh", "-c", "curl -u bob:pw1 https://h/x"}) == "sh -c …");
  CHECK(label({"bash", "-lc", "make test-all"}) == "bash -lc …");
  CHECK(label({"python3", "-cprint('pw1')"}) == "python3 -c …");
  CHECK(label({"node", "--eval", "x()"}) == "node --eval …");
  CHECK(label({"env", "sh", "-c", "curl -u bob:pw1 h"}) == "env …");
  CHECK(label({"mysql", "-phunter2"}) == "mysql …");
  CHECK(label({"mysql", "-p1234", "db"}) == "mysql … db");
  CHECK(label({"ssh", "host", "mysql -phunter2"}) == "ssh host …");
  CHECK(label({"ctest", "-j8", "--preset", "asan"}) == "ctest -j8 --preset asan");
  CHECK(label({"make", "-j8", "-O2", "-rf", "test-all"}) == "make -j8 -O2 -rf test-all");
  CHECK(label({"python3", "-m", "unittest", "-v"}) == "python3 -m unittest -v");
  CHECK(label({"sh", "build.sh", "-c"}) == "sh build.sh -c");
  CHECK(label({"run", "Zm9vYmFyYmF6cXV4MTIzNDU2Nzg5MGFiY2RlZg=="}) == "run …");
  CHECK(label({"mysql-password-reset"}) == "mysql-password-reset");
  auto const long_one = label({std::string(400, 'a')});
  CHECK(long_one.size() <= pool_lease::max_label_bytes);
  CHECK(long_one.ends_with("…"));
}
