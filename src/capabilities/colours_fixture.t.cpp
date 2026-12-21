// The live acceptance oracle checks project artifacts independently of session receipts.
#include <sys/stat.h>

#include <catch2/catch_test_macros.hpp>

import std;
import centurion.engine.crypto;
import centurion.capabilities.colours_fixture;

namespace {

namespace fixture = centurion::capabilities::colours_fixture;
namespace fs      = std::filesystem;
using enum fixture::notes;

class scratch {
  fs::path _path = fs::temp_directory_path() / ("centurion-colours-oracle-" + centurion::engine::crypto::random_hex_token());

public:
  scratch() {
    REQUIRE(fs::create_directory(_path));
  }
  ~scratch() {
    auto error = std::error_code{};
    fs::remove_all(_path, error);
  }
  auto path() const -> fs::path const& {
    return _path;
  }
};

auto write(fs::path const& path, std::string_view value) -> void {
  auto stream = std::ofstream(path, std::ios::binary);
  stream.write(value.data(), static_cast<std::streamsize>(value.size()));
  stream.close();
  REQUIRE(stream.good());
}

} // namespace

TEST_CASE("the Colours filesystem oracle checks each Notes transition and the independent count", "[host][colours][fixture]") {
  auto const  directory = scratch{};
  auto const& root      = directory.path();
  REQUIRE(fixture::verify(root, absent, fixture::count::absent));
  CHECK_FALSE(fixture::verify(root, empty, fixture::count::absent));
  CHECK_FALSE(fixture::verify(root, red, fixture::count::absent));

  write(root / "NOTES.md", "");
  REQUIRE(fixture::verify(root, empty, fixture::count::absent));
  CHECK_FALSE(fixture::verify(root, absent, fixture::count::absent));

  SECTION("the independent count finishes first") {
    write(root / "COLOURS.md", "2\n");
    REQUIRE(fixture::verify(root, empty, fixture::count::written));
    write(root / "NOTES.md", "red\n");
    REQUIRE(fixture::verify(root, red, fixture::count::written));
    CHECK_FALSE(fixture::verify(root, red_blue, fixture::count::written));
    write(root / "NOTES.md", "red\nblue\n");
  }
  SECTION("the independent count finishes last") {
    write(root / "NOTES.md", "red\n");
    REQUIRE(fixture::verify(root, red, fixture::count::absent));
    write(root / "NOTES.md", "red\nblue\n");
    REQUIRE(fixture::verify(root, red_blue, fixture::count::absent));
    CHECK_FALSE(fixture::verify(root, red, fixture::count::absent));
    write(root / "COLOURS.md", "2\n");
  }
  REQUIRE(fixture::verify(root, red_blue, fixture::count::written));
}

TEST_CASE("the Colours filesystem oracle refuses malformed output and extra project entries", "[host][colours][fixture]") {
  auto const  directory = scratch{};
  auto const  outside   = scratch{};
  auto const& root      = directory.path();
  auto const  notes     = root / "NOTES.md";
  auto const  count     = root / "COLOURS.md";

  SECTION("equal-length wrong Notes bytes") {
    write(notes, "blue\nred\n");
    write(count, "2\n");
  }
  SECTION("count has a trailing byte") {
    write(notes, "red\nblue\n");
    write(count, "2\n ");
  }
  SECTION("an oversized Notes file") {
    write(notes, std::string(1024 * 1024, 'r'));
    write(count, "2\n");
  }
  SECTION("an extra dotfile") {
    write(notes, "red\nblue\n");
    write(count, "2\n");
    write(root / ".extra", "");
  }
  SECTION("an extra subdirectory") {
    write(notes, "red\nblue\n");
    write(count, "2\n");
    REQUIRE(fs::create_directory(root / "extra"));
  }
  SECTION("Notes is a symlink to valid contents outside the project") {
    write(outside.path() / "notes-source", "red\nblue\n");
    fs::create_symlink(outside.path() / "notes-source", notes);
    write(count, "2\n");
  }
  SECTION("count is a hardlink to valid contents outside the project") {
    write(notes, "red\nblue\n");
    write(outside.path() / "count-source", "2\n");
    fs::create_hard_link(outside.path() / "count-source", count);
  }
  SECTION("Notes is a named pipe") {
    REQUIRE(::mkfifo(notes.c_str(), 0600) == 0);
    write(count, "2\n");
  }
  CHECK_FALSE(fixture::verify(root, red_blue, fixture::count::written));
}

TEST_CASE("the Colours filesystem oracle permits only explicitly allowed Git metadata", "[host][colours][fixture]") {
  auto const  directory = scratch{};
  auto const  outside   = scratch{};
  auto const& root      = directory.path();
  write(root / "NOTES.md", "");
  auto const git = root / ".git";

  SECTION("a directory is opaque when the caller permits it") {
    REQUIRE(fs::create_directory(git));
    write(git / "HEAD", "unchanged\n");
    CHECK_FALSE(fixture::verify(root, empty, fixture::count::absent));
    CHECK(fixture::verify(root, empty, fixture::count::absent, true));
  }
  SECTION("a symlink to a directory is refused even with allowance") {
    fs::create_directory_symlink(outside.path(), git);
    CHECK_FALSE(fixture::verify(root, empty, fixture::count::absent, true));
  }
  SECTION("a regular file is refused even with allowance") {
    write(git, "gitdir: elsewhere\n");
    CHECK_FALSE(fixture::verify(root, empty, fixture::count::absent, true));
  }
}

TEST_CASE("the Colours filesystem oracle requires a direct absolute fixture root", "[host][colours][fixture]") {
  auto const directory = scratch{};
  auto const outside   = scratch{};
  auto const link      = outside.path() / "link";
  fs::create_directory_symlink(directory.path(), link);
  CHECK(fixture::verify(directory.path() / "", absent, fixture::count::absent));
  CHECK_FALSE(fixture::verify("relative", absent, fixture::count::absent));
  CHECK_FALSE(fixture::verify(link, absent, fixture::count::absent));
  CHECK_FALSE(fixture::verify(link / "", absent, fixture::count::absent));
}
