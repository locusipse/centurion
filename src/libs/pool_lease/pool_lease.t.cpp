// What a lease lets its holder's commands do, and what a label hides.
#include <catch2/catch_test_macros.hpp>
#include <fcntl.h>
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

TEST_CASE("a label shows the command line without what looks secret", "[pool-lease][label]") {
  CHECK(label({"make", "test-all"}) == "make test-all");
  CHECK(label({"make", "-C", "$HOME/x", "line\nbreak"}) == "make -C $HOME/x line break");
  CHECK(label({"env", "GITHUB_TOKEN=abc123", "make"}) == "env GITHUB_TOKEN=… make");
  CHECK(label({"deploy", "--api-key", "abc", "--password=xyz"}) == "deploy --api-key … --password=…");
  CHECK(label({"curl", "-H", "Authorization: Bearer abc.def", "https://me:pw@host/x"}) ==
        "curl -H Authorization: … … https://…@host/x");
  CHECK(label({"sh", "-c", "API_SECRET=1 ./build ghp_0123456789abcdef"}) == "sh -c API_SECRET=… ./build …");
  CHECK(label({"ask-build", "task-runner"}) == "ask-build task-runner");
  auto const long_one = label({std::string(400, 'a')});
  CHECK(long_one.size() <= pool_lease::max_label_bytes);
  CHECK(long_one.ends_with("…"));
}
