// Changing a `config.toml` in place.
#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>

import centurion.config;
import std;

namespace cfg = centurion::config;

namespace {

// A folder of this test's own, removed afterwards.
class scratch {
  std::filesystem::path _path;

public:
  scratch() {
    static auto count = 0;
    _path             = std::filesystem::temp_directory_path() / std::format("centurion-edit-{}-{}", ::getpid(), ++count);
    std::filesystem::remove_all(_path);
    std::filesystem::create_directories(_path);
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  ~scratch() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(_path, ignored);
  }
  [[nodiscard]] auto path() const -> std::filesystem::path const& {
    return _path;
  }
};

void put(std::filesystem::path const& file, std::string_view text) {
  auto out = std::ofstream{file, std::ios::binary | std::ios::trunc};
  out << text;
  REQUIRE(out.good());
}

auto bytes(std::filesystem::path const& file) -> std::string {
  auto in = std::ifstream{file, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

auto entries(std::filesystem::path const& folder) -> std::vector<std::string> {
  auto names = std::vector<std::string>{};
  for (auto const& each : std::filesystem::directory_iterator{folder}) {
    names.push_back(each.path().filename().string());
  }
  std::ranges::sort(names);
  return names;
}

auto set(std::string bare, std::string key, cfg::new_value value, std::optional<std::string> quoted = {}) -> cfg::change {
  return {.kind_  = cfg::change_kind::set,
          .table_ = {std::move(bare), std::move(quoted)},
          .key_   = std::move(key),
          .value_ = std::move(value)};
}

auto unset(std::string bare, std::string key) -> cfg::change {
  return {.kind_ = cfg::change_kind::unset, .table_ = {std::move(bare), std::nullopt}, .key_ = std::move(key)};
}

auto drop(std::string bare, std::optional<std::string> quoted = {}) -> cfg::change {
  return {.kind_ = cfg::change_kind::remove_table, .table_ = {std::move(bare), std::move(quoted)}};
}

void quiet(std::string_view) {
}

constexpr auto patient = std::chrono::seconds{20};

auto apply(std::filesystem::path const& file, std::vector<cfg::change> changes) -> std::expected<cfg::edit_result, std::string> {
  return cfg::edit(
      file, [&](cfg::document const&) -> std::expected<std::vector<cfg::change>, std::string> { return changes; }, quiet,
      patient);
}

void done(std::filesystem::path const& file, std::vector<cfg::change> changes) {
  auto const result  = apply(file, std::move(changes));
  auto const message = result ? std::string{} : result.error();
  INFO(message);
  REQUIRE(result.has_value());
}

// A second process that runs @p work and ends with 0 when it answers true. It ends itself if it hangs, and is killed if
// the test leaves before it was waited for.
class second_process {
  ::pid_t _pid{-1};

public:
  explicit second_process(std::function<bool()> const& work) : _pid{::fork()} {
    if (_pid == 0) {
      ::alarm(30);
      ::_exit(work() ? 0 : 1);
    }
    REQUIRE(_pid > 0);
  }
  second_process(second_process const&)                    = delete;
  auto operator=(second_process const&) -> second_process& = delete;
  ~second_process() {
    if (_pid > 0) {
      ::kill(_pid, SIGKILL);
      ::waitpid(_pid, nullptr, 0);
    }
  }
  [[nodiscard]] auto running() -> bool {
    auto status = 0;
    if (_pid > 0 && ::waitpid(_pid, &status, WNOHANG) == _pid) {
      _pid = -1;
    }
    return _pid > 0;
  }
  [[nodiscard]] auto succeeded() -> bool {
    auto status = 0;
    if (_pid <= 0 || ::waitpid(_pid, &status, 0) != _pid) {
      return false;
    }
    _pid = -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
  }
};

// Holds the lock of a folder as another program would.
class held_folder {
  int _descriptor;

public:
  explicit held_folder(std::filesystem::path const& folder) : _descriptor{::open(folder.c_str(), O_RDONLY | O_CLOEXEC)} {
    REQUIRE(_descriptor >= 0);
    REQUIRE(::flock(_descriptor, LOCK_EX | LOCK_NB) == 0);
  }
  held_folder(held_folder const&)                    = delete;
  auto operator=(held_folder const&) -> held_folder& = delete;
  ~held_folder() {
    release();
  }
  void release() {
    if (_descriptor >= 0) {
      ::flock(_descriptor, LOCK_UN);
      ::close(_descriptor);
      _descriptor = -1;
    }
  }
};

auto wait_for(std::filesystem::path const& file) -> bool {
  for (auto attempt = 0; attempt < 1000; ++attempt) {
    if (std::filesystem::exists(file)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }
  return false;
}

} // namespace

TEST_CASE("an edit keeps every other byte", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file,
      "# mine\r\n[explorer]\r\nport = 4317   # theirs\r\n\r\n[pools]  # slots\r\nheavy\t=  1  # one\r\ngpu = \"a # b\" # c\r\n"
      "\r\n# about the daemon\r\n[daemon]\r\nidle_exit = \"5m\"");
  done(file, {set("pools", "heavy", std::int64_t{2}), set("pools", "gpu", std::string{"x"})});
  CHECK(bytes(file) ==
        "# mine\r\n[explorer]\r\nport = 4317   # theirs\r\n\r\n[pools]  # slots\r\nheavy\t=  2  # one\r\ngpu = \"x\" # c\r\n"
        "\r\n# about the daemon\r\n[daemon]\r\nidle_exit = \"5m\"");
  done(file, {set("pools", "extra", std::int64_t{3}), set("daemon", "database", std::string{"d.db"})});
  CHECK(bytes(file) ==
        "# mine\r\n[explorer]\r\nport = 4317   # theirs\r\n\r\n[pools]  # slots\r\nheavy\t=  2  # one\r\ngpu = \"x\" # c\r\n"
        "extra = 3\r\n\r\n# about the daemon\r\n[daemon]\r\nidle_exit = \"5m\"\r\ndatabase = \"d.db\"");
}

TEST_CASE("a key is added to its table, before what follows the table", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file, "[empty]\n\n[pools]\nheavy = 1\n  # still about pools, or about what follows\n\n[daemon]\n");
  done(file, {set("empty", "a", true), set("pools", "gpu", std::int64_t{-2}), set("daemon", "idle_exit", std::string{"1m"})});
  CHECK(bytes(file) == "[empty]\na = true\n\n[pools]\nheavy = 1\ngpu = -2\n  # still about pools, or about what follows\n\n"
                       "[daemon]\nidle_exit = \"1m\"\n");
}

TEST_CASE("an added table can be removed, and unset removes one line", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  for (auto const* before : {"# top\n[pools]\nheavy = 1\n", "# top\n[pools]\nheavy = 1", ""}) {
    INFO(before);
    put(file, before);
    done(file, {set("grant_folder", "path", std::string{"/p"}, "tide \"pool\".1")});
    CHECK(bytes(file).ends_with(std::string_view{before}.empty() || std::string_view{before}.ends_with('\n')
                                    ? "[grant_folder.\"tide \\\"pool\\\".1\"]\npath = \"/p\"\n"
                                    : "[grant_folder.\"tide \\\"pool\\\".1\"]\npath = \"/p\""));
    done(file, {drop("grant_folder", "tide \"pool\".1")});
    CHECK(bytes(file) == before);
  }
  put(file, "[a]\nx = 1\n\n[b]\n# why\ny = 2 # this one\nz = 3\n\n# of c\n[c]\nw = 4\n");
  done(file, {unset("b", "y")});
  CHECK(bytes(file) == "[a]\nx = 1\n\n[b]\n# why\nz = 3\n\n# of c\n[c]\nw = 4\n");
  done(file, {drop("b")});
  CHECK(bytes(file) == "[a]\nx = 1\n\n# why\n\n# of c\n[c]\nw = 4\n");
  done(file, {drop("c"), drop("a")});
  CHECK(bytes(file) == "\n# why\n\n# of c\n");
}

TEST_CASE("what is written reads back as it was given", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  auto const odd    = std::string{"a\\b\"c\td\ne\x01\x7f \xc3\xa9 # ["};
  done(file, {set("t", "s", odd, "n\\ \"] ."), set("t", "i", std::numeric_limits<std::int64_t>::min()), set("t", "f", false)});
  auto const read = cfg::read(file);
  REQUIRE(read.has_value());
  CHECK(read->find_under("t", "n\\ \"] .", "s")->string_ == odd);
  CHECK(read->find("t", "i")->integer_ == std::numeric_limits<std::int64_t>::min());
  CHECK_FALSE(read->find("t", "f")->boolean_);
}

TEST_CASE("a change that cannot be written is refused and nothing changes", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file, "[a]\nx = 1\n");
  for (auto const& each : {set("a b", "x", true), set("", "x", true), set("a", "x y", true), set("a", "", true),
                           set("a", "x", std::string{"\xff"}), set("a", "x", true, "\xc0\xaf")}) {
    auto const result = apply(file, {set("a", "y", true), each});
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().starts_with(file.string() + ": "));
    CHECK(bytes(file) == "[a]\nx = 1\n");
  }
  auto const refused = cfg::edit(
      file,
      [](cfg::document const&) -> std::expected<std::vector<cfg::change>, std::string> { return std::unexpected("not so"); },
      quiet, patient);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error() == "not so");
  CHECK(bytes(file) == "[a]\nx = 1\n");
}

TEST_CASE("a file the reader does not accept is refused and left as it is", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file, "[a]\nx = [1]\n");
  auto       asked  = false;
  auto const result = cfg::edit(
      file,
      [&](cfg::document const&) -> std::expected<std::vector<cfg::change>, std::string> {
        asked = true;
        return std::vector<cfg::change>{set("a", "y", true)};
      },
      quiet, patient);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().starts_with(file.string() + ":2: "));
  CHECK_FALSE(asked);
  CHECK(bytes(file) == "[a]\nx = [1]\n");
  CHECK(entries(folder.path()) == std::vector<std::string>{"config.toml"});
}

TEST_CASE("the file keeps its mode and group, and a new one is its owner's alone", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "deeper" / "config.toml";
  done(file, {set("a", "x", true)});
  struct ::stat first{};
  REQUIRE(::stat(file.c_str(), &first) == 0);
  CHECK((first.st_mode & 07777U) == 0600U);

  auto       groups = std::array<::gid_t, 64>{};
  auto const count  = ::getgroups(static_cast<int>(groups.size()), groups.data());
  auto       group  = first.st_gid;
  for (auto index = 0; index < count; ++index) {
    if (groups[static_cast<std::size_t>(index)] != first.st_gid &&
        ::chown(file.c_str(), static_cast<::uid_t>(-1), groups[static_cast<std::size_t>(index)]) == 0) {
      group = groups[static_cast<std::size_t>(index)];
      break;
    }
  }
  REQUIRE(::chmod(file.c_str(), 0640) == 0);
  done(file, {set("a", "x", false)});
  struct ::stat after{};
  REQUIRE(::stat(file.c_str(), &after) == 0);
  CHECK((after.st_mode & 07777U) == 0640U);
  CHECK(after.st_uid == first.st_uid);
  CHECK(after.st_gid == group);
  CHECK(after.st_ino != first.st_ino);
  CHECK(entries(file.parent_path()) == std::vector<std::string>{"config.toml"});
}

TEST_CASE("an edit that changes nothing writes nothing", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "absent" / "config.toml";
  auto const none   = apply(file, {unset("a", "x"), drop("a")});
  REQUIRE(none.has_value());
  CHECK(*none == cfg::edit_result::unchanged);
  CHECK_FALSE(std::filesystem::exists(file.parent_path()));

  auto const there = folder.path() / "config.toml";
  put(there, "[a]\nx = \"v\"\n");
  struct ::stat before{};
  REQUIRE(::stat(there.c_str(), &before) == 0);
  auto const same = apply(there, {set("a", "x", std::string{"v"}), unset("a", "y")});
  REQUIRE(same.has_value());
  CHECK(*same == cfg::edit_result::unchanged);
  struct ::stat after{};
  REQUIRE(::stat(there.c_str(), &after) == 0);
  CHECK(after.st_ino == before.st_ino);
}

TEST_CASE("a read-only file and what is no file are refused", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file, "[a]\nx = 1\n");
  REQUIRE(::chmod(file.c_str(), 0400) == 0);
  auto const locked = apply(file, {set("a", "x", std::int64_t{2})});
  REQUIRE_FALSE(locked.has_value());
  CHECK(locked.error().contains("read-only"));
  CHECK(bytes(file) == "[a]\nx = 1\n");

  REQUIRE(::chmod(file.c_str(), 0600) == 0);
  REQUIRE(::chmod(folder.path().c_str(), 0500) == 0);
  auto const sealed = apply(file, {set("a", "x", std::int64_t{2})});
  REQUIRE(::chmod(folder.path().c_str(), 0700) == 0);
  REQUIRE_FALSE(sealed.has_value());
  CHECK(sealed.error().contains("cannot write beside it"));
  CHECK(bytes(file) == "[a]\nx = 1\n");
  CHECK(entries(folder.path()) == std::vector<std::string>{"config.toml"});

  std::filesystem::create_directory(folder.path() / "d");
  CHECK_FALSE(apply(folder.path() / "d", {set("a", "x", true)}).has_value());
  REQUIRE(::mkfifo((folder.path() / "pipe").c_str(), 0600) == 0);
  CHECK_FALSE(apply(folder.path() / "pipe", {set("a", "x", true)}).has_value());
}

TEST_CASE("an edit through a link writes its target, under the target folder's lock", "[config][edit]") {
  auto const folder = scratch{};
  auto const there  = folder.path() / "there";
  auto const here   = folder.path() / "here";
  std::filesystem::create_directories(there);
  std::filesystem::create_directories(here);
  put(there / "kept.toml", "[a]\nx = 1\n");
  std::filesystem::create_symlink(there / "kept.toml", here / "config.toml");
  auto held   = held_folder{there};
  auto editor = second_process{[&] { return apply(here / "config.toml", {set("a", "x", std::int64_t{2})}).has_value(); }};
  std::this_thread::sleep_for(std::chrono::milliseconds{400});
  CHECK(editor.running());
  CHECK(bytes(there / "kept.toml") == "[a]\nx = 1\n");
  held.release();
  CHECK(editor.succeeded());
  CHECK(std::filesystem::is_symlink(here / "config.toml"));
  CHECK(bytes(there / "kept.toml") == "[a]\nx = 2\n");

  std::filesystem::create_symlink(folder.path() / "nowhere", here / "dangling.toml");
  auto const dangling = apply(here / "dangling.toml", {set("a", "x", true)});
  REQUIRE_FALSE(dangling.has_value());
  CHECK(dangling.error().contains("leads nowhere"));
  CHECK(std::filesystem::is_symlink(here / "dangling.toml"));
  CHECK_FALSE(std::filesystem::exists(folder.path() / "nowhere"));
}

TEST_CASE("an edit waits for another program's lock, says so, and reads what it wrote", "[config][edit]") {
  auto const folder = scratch{};
  auto const signs  = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file, "[a]\nx = 1\n");
  auto       held   = held_folder{folder.path()};
  auto       editor = second_process{[&] {
    auto const result = cfg::edit(
        file,
        [](cfg::document const&) -> std::expected<std::vector<cfg::change>, std::string> {
          return std::vector<cfg::change>{set("a", "y", std::int64_t{2})};
        },
        [&](std::string_view message) {
          put(signs.path() / "partial", message);
          std::filesystem::rename(signs.path() / "partial", signs.path() / "said");
        },
        patient);
    return result.has_value();
  }};
  auto const began  = std::chrono::steady_clock::now();
  REQUIRE(wait_for(signs.path() / "said"));
  CHECK(std::chrono::steady_clock::now() - began >= std::chrono::milliseconds{900});
  CHECK(editor.running());
  CHECK(bytes(signs.path() / "said").contains(std::filesystem::canonical(folder.path()).string()));
  put(file, "[a]\nx = 1\nz = 3\n");
  held.release();
  CHECK(editor.succeeded());
  CHECK(bytes(file) == "[a]\nx = 1\nz = 3\ny = 2\n");
}

TEST_CASE("two processes editing at once lose nothing", "[config][edit]") {
  constexpr auto each   = 100;
  auto const     folder = scratch{};
  auto const     file   = folder.path() / "config.toml";
  put(file, "[a]\n");
  auto const writes = [&](std::string_view who) {
    for (auto index = 0; index < each; ++index) {
      if (!apply(file, {set("a", std::format("{}{}", who, index), true)})) {
        return false;
      }
    }
    return true;
  };
  auto other = second_process{[&] { return writes("other"); }};
  CHECK(writes("this"));
  CHECK(other.succeeded());
  auto const read = cfg::read(file);
  REQUIRE(read.has_value());
  CHECK(read->keys("a").size() == 2 * each);
}

namespace {

// An edit that adds `[a] y = 2`, with @p between run while it decides: what another program does meanwhile.
auto edit_around(std::filesystem::path const& file, std::function<void(int)> const& between, int& asked)
    -> std::expected<cfg::edit_result, std::string> {
  return cfg::edit(
      file,
      [&](cfg::document const&) -> std::expected<std::vector<cfg::change>, std::string> {
        between(++asked);
        return std::vector<cfg::change>{set("a", "y", std::int64_t{2})};
      },
      quiet, patient);
}

} // namespace

TEST_CASE("a save by a program that takes no lock is read again, not lost", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file, "[a]\nx = 1\n");
  auto       asked  = 0;
  auto const result = edit_around(
      file,
      [&](int time) {
        if (time == 1) {
          // Same size and written in place, so that only the content tells.
          put(file, "[a]\nx = 7\n");
        }
      },
      asked);
  REQUIRE(result.has_value());
  CHECK(asked == 2);
  CHECK(bytes(file) == "[a]\nx = 7\ny = 2\n");
  CHECK(entries(folder.path()) == std::vector<std::string>{"config.toml"});
}

TEST_CASE("a file made while there was none is not overwritten", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  auto       asked  = 0;
  auto const result = edit_around(
      file,
      [&](int time) {
        if (time == 1) {
          put(file, "[store]\nfile = \"s\"\n");
        }
      },
      asked);
  REQUIRE(result.has_value());
  CHECK(bytes(file) == "[store]\nfile = \"s\"\n\n[a]\ny = 2\n");
}

TEST_CASE("a file that keeps changing is refused and keeps the other program's text", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file, "[a]\n");
  auto       asked  = 0;
  auto const result = edit_around(file, [&](int time) { put(file, std::format("[a]\nx = {}\n", time)); }, asked);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().contains("kept changing"));
  CHECK(result.error().contains("nothing was changed"));
  CHECK(asked > 1);
  CHECK(bytes(file) == std::format("[a]\nx = {}\n", asked));
  CHECK(entries(folder.path()) == std::vector<std::string>{"config.toml"});
}

TEST_CASE("a link moved while an edit is under way is followed", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  std::filesystem::create_directories(folder.path() / "one");
  std::filesystem::create_directories(folder.path() / "two");
  put(folder.path() / "one" / "kept.toml", "[a]\nx = 1\n");
  put(folder.path() / "two" / "kept.toml", "[a]\nx = 1\n");
  std::filesystem::create_symlink(folder.path() / "one" / "kept.toml", file);
  auto       asked  = 0;
  auto const result = edit_around(
      file,
      [&](int time) {
        if (time == 1) {
          std::filesystem::remove(file);
          std::filesystem::create_symlink(folder.path() / "two" / "kept.toml", file);
        }
      },
      asked);
  REQUIRE(result.has_value());
  CHECK(bytes(folder.path() / "one" / "kept.toml") == "[a]\nx = 1\n");
  CHECK(bytes(folder.path() / "two" / "kept.toml") == "[a]\nx = 1\ny = 2\n");
}

TEST_CASE("a folder replaced during the wait is locked again", "[config][edit]") {
  auto const folder = scratch{};
  auto const home   = folder.path() / "home";
  auto const file   = home / "config.toml";
  std::filesystem::create_directories(home);
  put(file, "[a]\nx = 1\n");
  auto held   = held_folder{home};
  auto editor = second_process{[&] { return apply(file, {set("a", "y", std::int64_t{2})}).has_value(); }};
  std::this_thread::sleep_for(std::chrono::milliseconds{400});
  std::filesystem::rename(home, folder.path() / "old");
  std::filesystem::create_directories(home);
  put(file, "[a]\nx = 5\n");
  auto other = held_folder{home};
  held.release();
  std::this_thread::sleep_for(std::chrono::milliseconds{400});
  CHECK(editor.running());
  CHECK(bytes(file) == "[a]\nx = 5\n");
  other.release();
  CHECK(editor.succeeded());
  CHECK(bytes(file) == "[a]\nx = 5\ny = 2\n");
  CHECK(bytes(folder.path() / "old" / "config.toml") == "[a]\nx = 1\n");
}

TEST_CASE("an empty name is refused, and is not the outer table", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file, "[grant_folder]\nx = 1\n");
  for (auto const& each : {set("grant_folder", "path", std::string{"/"}, std::string{}), drop("grant_folder", std::string{})}) {
    auto const result = apply(file, {each});
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().contains("empty"));
    CHECK(bytes(file) == "[grant_folder]\nx = 1\n");
  }
}

TEST_CASE("the wait for the lock ends at the caller's limit", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file, "[a]\nx = 1\n");
  auto       held   = held_folder{folder.path()};
  auto       asked  = false;
  auto       said   = std::string{};
  auto const began  = std::chrono::steady_clock::now();
  auto const result = cfg::edit(
      file,
      [&](cfg::document const&) -> std::expected<std::vector<cfg::change>, std::string> {
        asked = true;
        return std::vector<cfg::change>{set("a", "y", true)};
      },
      [&](std::string_view message) { said = message; }, std::chrono::milliseconds{1500});
  auto const took = std::chrono::steady_clock::now() - began;
  REQUIRE_FALSE(result.has_value());
  CHECK(took >= std::chrono::milliseconds{1400});
  CHECK(took < std::chrono::seconds{10});
  CHECK(said.contains("waiting"));
  CHECK(result.error().contains(std::filesystem::canonical(folder.path()).string()));
  CHECK(result.error().contains("nothing was changed"));
  CHECK(result.error().contains("after 1500ms"));
  CHECK_FALSE(asked);
  CHECK(bytes(file) == "[a]\nx = 1\n");
}

TEST_CASE("an old file a killed writer left is removed by the next one", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file, "[a]\n");
  auto const old   = folder.path() / ".config.toml.centurion-edit-aB3dE9fGh1";
  auto const young = folder.path() / ".config.toml.centurion-edit-zz99999999";
  auto const other = folder.path() / ".config.toml.swpfil";
  // Names a person might give a copy of their own.
  auto const copy  = folder.path() / ".config.toml.centurion-backup";
  auto const dated = folder.path() / ".config.toml.centurion-edit-2026.12.29";
  auto const kept  = folder.path() / ".config.toml.centurion-edit-old";
  for (auto const& each : {old, young, other, copy, dated, kept}) {
    put(each, "[a]\n");
  }
  auto const before = std::filesystem::file_time_type::clock::now() - std::chrono::hours{2};
  std::filesystem::last_write_time(old, before);
  for (auto const& each : {other, copy, dated, kept}) {
    std::filesystem::last_write_time(each, before);
  }
  done(file, {set("a", "x", true)});
  CHECK_FALSE(std::filesystem::exists(old));
  CHECK(std::filesystem::exists(young));
  CHECK(std::filesystem::exists(other));
  CHECK(std::filesystem::exists(copy));
  CHECK(std::filesystem::exists(dated));
  CHECK(std::filesystem::exists(kept));
}

TEST_CASE("a mode set while an edit is under way is kept", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file, "[a]\n");
  REQUIRE(::chmod(file.c_str(), 0644) == 0);
  auto       asked  = 0;
  auto const result = edit_around(
      file,
      [&](int time) {
        if (time == 1) {
          REQUIRE(::chmod(file.c_str(), 0600) == 0);
        }
      },
      asked);
  REQUIRE(result.has_value());
  struct ::stat status{};
  REQUIRE(::stat(file.c_str(), &status) == 0);
  CHECK((status.st_mode & 07777) == 0600);
  CHECK(asked == 2);
}

TEST_CASE("a file removed while an edit is under way is read again, not called read-only", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  put(file, "[a]\nx = 1\n");
  auto       asked  = 0;
  auto const result = edit_around(
      file,
      [&](int time) {
        if (time == 1) {
          std::filesystem::remove(file);
        }
      },
      asked);
  INFO((result.has_value() ? std::string{} : result.error()));
  REQUIRE(result.has_value());
  CHECK(asked == 2);
  CHECK(bytes(file) == "[a]\ny = 2\n");
}

#ifdef __APPLE__
TEST_CASE("an access list is kept, and one that denies writing is honoured", "[config][edit]") {
  auto const folder = scratch{};
  auto const file   = folder.path() / "config.toml";
  auto const run    = [&](std::string_view command) {
    return std::system(std::format("{} '{}'", command, file.string()).c_str()) == 0;
  };
  put(file, "[a]\n");
  REQUIRE(run("/bin/chmod +a 'everyone deny write'"));
  auto const refused = apply(file, {set("a", "x", true)});
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().contains("read-only"));
  CHECK(bytes(file) == "[a]\n");
  REQUIRE(run("/bin/chmod -N"));
  REQUIRE(run("/bin/chmod +a 'everyone deny execute'"));
  done(file, {set("a", "x", true)});
  auto const listed = std::format("/bin/ls -le '{}' | /usr/bin/grep -q 'everyone deny execute'", file.string());
  CHECK(std::system(listed.c_str()) == 0);
}
#endif
