// The private folder a copy of a database is read in: what removes it.
#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

import std;
import centurion.host.installed_bundles;

namespace {

namespace fs   = std::filesystem;
namespace held = centurion::host::installed_bundles;

// A temporary directory of its own, so that nothing of another process is looked at.
struct temporary {
  fs::path                   root_ = fs::temp_directory_path() / std::format("centurion-folders-{}", ::getpid());
  std::optional<std::string> before_;

  temporary() {
    fs::create_directories(root_);
    if (auto const* value = std::getenv("TMPDIR")) {
      before_ = value;
    }
    ::setenv("TMPDIR", root_.c_str(), 1);
  }
  temporary(temporary const&)                    = delete;
  auto operator=(temporary const&) -> temporary& = delete;
  ~temporary() {
    before_ ? ::setenv("TMPDIR", before_->c_str(), 1) : ::unsetenv("TMPDIR");
    auto ignored = std::error_code{};
    fs::remove_all(root_, ignored);
  }

  auto left(std::string_view name, bool owner) const -> fs::path {
    auto const folder = root_ / name;
    fs::create_directories(folder);
    std::ofstream{folder / "engine.db"} << "a copy";
    if (owner) {
      std::ofstream{folder / "owner"};
    }
    return folder;
  }
};

} // namespace

TEST_CASE("a signal that ends the process removes the copy", "[installed_bundles]") {
  auto const at = temporary{};
  for (auto const number : {SIGINT, SIGTERM}) {
    auto const child = ::fork();
    REQUIRE(child >= 0);
    if (child == 0) {
      ::signal(number, SIG_DFL);
      auto const folder = held::private_folder{};
      // What the copy and the engine's opening of it put there.
      for (auto const* name : {"engine.db", "engine.db-wal", "engine.db-shm", "engine.db.serve.lock"}) {
        std::ofstream{folder.path() / name} << "a copy";
      }
      ::raise(number);
      ::_exit(0);
    }
    auto status = 0;
    REQUIRE(::waitpid(child, &status, 0) == child);
    CHECK(WIFSIGNALED(status));
    CHECK(fs::is_empty(at.root_));
  }
}

TEST_CASE("only a folder that no process holds is removed as left over", "[installed_bundles]") {
  auto const at      = temporary{};
  auto const killed  = at.left("centurion-check.killed", true);
  auto const used    = at.left("centurion-check.in-use", true);
  auto const unknown = at.left("centurion-check.unowned", false);
  auto const other   = at.left("something-else", true);
  auto const lock    = ::open((used / "owner").c_str(), O_RDONLY);
  REQUIRE(::flock(lock, LOCK_EX) == 0);
  {
    auto const folder = held::private_folder{};
    CHECK_FALSE(folder.path().empty());
  }
  ::close(lock);
  CHECK_FALSE(fs::exists(killed));
  CHECK(fs::exists(used / "engine.db"));
  CHECK(fs::exists(unknown / "engine.db"));
  CHECK(fs::exists(other / "engine.db"));
}
