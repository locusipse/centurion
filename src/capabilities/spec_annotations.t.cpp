// Exercises the spec file read of centurion.store-document@1: its contract, its bounds and its
// no-follow read, against real temporary repositories. No model is called. What the capability writes to Centurion's store is
// tested in spec_capability.t.cpp.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>
#include <sys/stat.h>

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.capabilities.spec_annotations;
import centurion.capabilities.workspace_changes;

namespace {

namespace spec = centurion::capabilities::spec_annotations;
namespace snap = centurion::capabilities::workspace_changes;
namespace json = centurion::engine::json;

auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

auto write(std::filesystem::path const& path, std::string_view text) -> void {
  std::filesystem::create_directories(path.parent_path());
  auto out = std::ofstream{path, std::ios::binary};
  out << text;
  REQUIRE(out.good());
}

auto read(std::filesystem::path const& path) -> std::string {
  auto in = std::ifstream{path, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in}, {}};
}

auto parse(std::string const& text) -> json::document {
  auto document = json::document::parse(text);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto field(json::document const& document, std::string_view key) -> std::string {
  auto const found = document.root().at_key(key).and_then([](json::value v) { return v.get<std::string_view>(); });
  return found ? std::string{*found} : std::string{};
}

auto number(json::document const& document, std::string_view key) -> std::int64_t {
  return document.root().at_key(key).and_then([](json::value v) { return v.get<std::int64_t>(); }).value_or(-1);
}

// The result of a version call as the capability returns it before it writes anything: the file as read and encoded, or the
// error's result.
auto version_of(snap::request const& where, spec::call const& input, bool created = true) -> std::string {
  auto const file = spec::read(where, input);
  return file ? spec::version_json("root-run", input.revision_, *file, created) : spec::error_json(file.error());
}

// The input of a version call for @p path.
auto version_input(std::string_view path, std::string_view extra = "") -> std::string {
  return std::format(R"({{"op":"version","path":{},"revision":1{}}})",
                     json::minify(parse(std::format("\"{}\"", path)).root()).value(), extra);
}

auto call_of(std::string_view path, std::string_view extra = "") -> spec::call {
  auto const checked = spec::validate_input(version_input(path, extra));
  REQUIRE(checked.has_value());
  return *checked;
}

// A repository with a spec and a worktree of it, as the agent activity makes one, and files that must not be readable.
class bench {
  std::filesystem::path _root;

public:
  std::filesystem::path repository_;
  std::filesystem::path worktree_;

  explicit bench(std::string_view format = "") {
    auto error = std::error_code{};
    _root      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 ("centurion-spec-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(std::filesystem::create_directory(_root));
    repository_ = _root / "repo";
    worktree_   = _root / "worktrees" / "tree";
    write(repository_ / "docs" / "spec.md", "# Spec\n\nThe colour of the sky is teal.\nSecond line.\n");
    REQUIRE(shell("git init -q -b main " + std::string{format} + " '" + repository_.string() + "'") == 0);
    REQUIRE(shell("git -C '" + repository_.string() + "' add -A && " + commit("init")) == 0);
    std::filesystem::create_directories(worktree_.parent_path());
    REQUIRE(shell("git -C '" + repository_.string() + "' worktree add -q --detach '" + worktree_.string() + "' HEAD") == 0);
  }
  ~bench() {
    auto error = std::error_code{};
    std::filesystem::remove_all(_root, error);
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;

  auto root() const -> std::filesystem::path const& {
    return _root;
  }

  auto commit(std::string const& message) const -> std::string {
    return "git -C '" + repository_.string() +
           "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m " + message;
  }

  auto request() const -> snap::request {
    return snap::request{.worktree_ = worktree_, .repository_ = repository_};
  }

  auto read_version(std::string_view path, std::string_view extra = "") const -> std::string {
    return version_of(request(), call_of(path, extra));
  }

  // `git hash-object` of a file in the worktree, as git itself prints it.
  auto git_blob(std::string_view path) const -> std::string {
    auto const out = _root / "blob-out";
    REQUIRE(shell("git -C '" + worktree_.string() + "' hash-object -- '" + std::string{path} + "' >'" + out.string() + "'") == 0);
    auto text = read(out);
    while (!text.empty() && text.back() == '\n') {
      text.pop_back();
    }
    return text;
  }
};

} // namespace

TEST_CASE("a version is the file, its line count and the blob id git gives its bytes", "[host][spec]") {
  auto const tree   = bench{};
  auto const result = parse(tree.read_version("docs/spec.md"));
  CHECK(field(result, "path") == "docs/spec.md");
  CHECK(field(result, "text") == "# Spec\n\nThe colour of the sky is teal.\nSecond line.\n");
  CHECK(number(result, "revision") == 1);
  CHECK(number(result, "lines") == 4);
  CHECK(number(result, "bytes") == 52);
  CHECK(field(result, "blob").size() == 40);
  CHECK(field(result, "blob") == tree.git_blob("docs/spec.md"));

  // An edit gives a new version, and reading changes nothing in the repository or the worktree.
  write(tree.worktree_ / "docs" / "spec.md", "# Spec\n\nThe colour of the sky is blue.\nSecond line.\n");
  auto const edited = parse(tree.read_version("docs/spec.md"));
  CHECK(field(edited, "blob") != field(result, "blob"));
  CHECK(field(edited, "blob") == tree.git_blob("docs/spec.md"));
  CHECK(shell("test -z \"$(git -C '" + tree.repository_.string() + "' status --porcelain)\"") == 0);
}

TEST_CASE("the blob id follows the repository's object format and ignores filters and end-of-line settings", "[host][spec]") {
  SECTION("sha-256") {
    auto const probe =
        std::filesystem::temp_directory_path() / ("centurion-spec-probe-" + centurion::engine::crypto::random_hex_token());
    if (shell("git init -q --object-format=sha256 '" + probe.string() + "' >/dev/null 2>&1") != 0) {
      SKIP("git cannot make a sha256 repository");
    }
    std::filesystem::remove_all(probe);
    auto const tree   = bench{"--object-format=sha256"};
    auto const result = parse(tree.read_version("docs/spec.md"));
    CHECK(field(result, "blob").size() == 64);
    CHECK(field(result, "blob") == tree.git_blob("docs/spec.md"));
  }
  SECTION("a filter and autocrlf do not change the id") {
    auto const tree = bench{};
    write(tree.repository_ / ".git" / "info" / "attributes", "*.md filter=upper\n");
    REQUIRE(shell("git -C '" + tree.repository_.string() + "' config filter.upper.clean 'tr a-z A-Z' && git -C '" +
                  tree.repository_.string() + "' config core.autocrlf true") == 0);
    write(tree.worktree_ / "docs" / "crlf.md", "one\r\ntwo\r\n");
    auto const result = parse(tree.read_version("docs/crlf.md"));
    // The id of the bytes as they are, which is what `git hash-object --no-filters` prints.
    auto const out = tree.root() / "raw";
    REQUIRE(shell("git -C '" + tree.worktree_.string() + "' hash-object --no-filters -- docs/crlf.md >'" + out.string() + "'") ==
            0);
    auto expected = read(out);
    while (!expected.empty() && expected.back() == '\n') {
      expected.pop_back();
    }
    CHECK(field(result, "blob") == expected);
    CHECK(field(result, "text") == "one\r\ntwo\r\n");
    CHECK(number(result, "lines") == 2);
  }
}

TEST_CASE("the result names the root run and whether the version was new, and does not echo the answers", "[host][spec]") {
  auto const tree  = bench{};
  auto const id    = std::string(64, 'a');
  auto const extra = std::format(
      R"(,"answered":{{"batch_id":"{}","answers":[{{"id":"c1","verdict":"applied","text":"Fixed \"it\"."}},{{"id":"c2","verdict":"declined","text":"No."}}]}})",
      id);
  auto const result = parse(tree.read_version("docs/spec.md", extra));
  CHECK(field(result, "run_id") == "root-run");
  CHECK(field(result, "blob") == tree.git_blob("docs/spec.md"));
  CHECK(result.root().at_key("created").and_then([](json::value v) { return v.get<bool>(); }) == true);
  CHECK_FALSE(result.root().at_key("answered").has_value());
  auto const again = parse(version_of(tree.request(), call_of("docs/spec.md", extra), false));
  CHECK(again.root().at_key("created").and_then([](json::value v) { return v.get<bool>(); }) == false);
}

TEST_CASE("a link, a missing path, a directory and a path outside the tree are not read", "[host][spec]") {
  auto const tree = bench{};
  write(tree.root() / "outside.md", "secret\n");
  std::filesystem::create_symlink(tree.root() / "outside.md", tree.worktree_ / "link.md");
  std::filesystem::create_directory_symlink(tree.root(), tree.worktree_ / "linkdir");
  std::filesystem::create_directories(tree.worktree_ / "docs" / "sub");
  std::filesystem::create_symlink("spec.md", tree.worktree_ / "docs" / "alias.md");
  auto const unreadable = std::string{R"({"error":"spec_unreadable"})"};
  CHECK(tree.read_version("link.md") == unreadable);
  CHECK(tree.read_version("linkdir/outside.md") == unreadable);
  CHECK(tree.read_version("docs/alias.md") == unreadable);
  CHECK(tree.read_version("missing.md") == unreadable);
  CHECK(tree.read_version("docs") == unreadable);
  CHECK(tree.read_version("docs/spec.md/x") == unreadable);
  auto fifo = tree.worktree_ / "docs" / "fifo";
  REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
  CHECK(tree.read_version("docs/fifo") == unreadable);
}

TEST_CASE("a path with a parent segment, an absolute path or a .git segment is refused before any read", "[host][spec]") {
  for (auto const* path : {"../outside.md", "docs/../../outside.md", "/etc/passwd", "docs//spec.md", "./docs/spec.md",
                           ".git/config", "docs/.GIT/config", "docs\\\\spec.md", "", "docs/"}) {
    CAPTURE(path);
    CHECK_FALSE(spec::validate_input(version_input(path)).has_value());
  }
  CHECK_FALSE(spec::validate_input(R"({"op":"version","path":"a\u0001b","revision":1})").has_value());
  CHECK_FALSE(spec::validate_input(R"({"op":"version","path":")" + std::string(257, 'a') + R"(","revision":1})").has_value());
  CHECK(spec::validate_input(version_input(std::string(256, 'a'))).has_value());
}

TEST_CASE("a file over 64 KiB, raw or once escaped, is spec_too_large", "[host][spec]") {
  auto const tree = bench{};
  SECTION("raw") {
    write(tree.worktree_ / "big.md", std::string(65'537, 'a'));
    CHECK(tree.read_version("big.md") == R"({"error":"spec_too_large"})");
  }
  SECTION("the largest raw file whose result still fits") {
    write(tree.worktree_ / "fits.md", std::string(60'000, 'a'));
    auto const result = parse(tree.read_version("fits.md"));
    CHECK(number(result, "bytes") == 60'000);
    CHECK(tree.read_version("fits.md").size() <= spec::max_result_bytes);
  }
  SECTION("under the limit raw, over it escaped") {
    // 40,000 quotation marks are 80,000 bytes once escaped.
    write(tree.worktree_ / "quotes.md", std::string(40'000, '"'));
    CHECK(tree.read_version("quotes.md") == R"({"error":"spec_too_large"})");
    // Control characters grow six times: 11,000 of them pass the bound.
    write(tree.worktree_ / "controls.md", std::string(11'000, '\x01'));
    CHECK(tree.read_version("controls.md") == R"({"error":"spec_too_large"})");
  }
}

TEST_CASE("a spec that is not UTF-8 text is spec_unreadable", "[host][spec]") {
  auto const tree = bench{};
  write(tree.worktree_ / "latin1.md", "caf\xE9\n");
  write(tree.worktree_ / "overlong.md", "\xC0\xAF\n");
  write(tree.worktree_ / "surrogate.md", "\xED\xA0\x80\n");
  write(tree.worktree_ / "nul.md", std::string{"one\0two\n", 8});
  for (auto const* path : {"latin1.md", "overlong.md", "surrogate.md", "nul.md"}) {
    CAPTURE(path);
    CHECK(tree.read_version(path) == R"({"error":"spec_unreadable"})");
  }
  write(tree.worktree_ / "unicode.md", "caf\xC3\xA9 \xF0\x9F\x99\x82\n");
  CHECK(field(parse(tree.read_version("unicode.md")), "text") == "caf\xC3\xA9 \xF0\x9F\x99\x82\n");
}

TEST_CASE("an empty file is zero lines and a file without a final line feed counts its last line", "[host][spec]") {
  auto const tree = bench{};
  write(tree.worktree_ / "empty.md", "");
  write(tree.worktree_ / "bare.md", "one\ntwo");
  write(tree.worktree_ / "blank.md", "\n\n");
  CHECK(number(parse(tree.read_version("empty.md")), "lines") == 0);
  CHECK(number(parse(tree.read_version("bare.md")), "lines") == 2);
  CHECK(number(parse(tree.read_version("blank.md")), "lines") == 2);
  CHECK(spec::count_lines("") == 0);
  CHECK(spec::count_lines("a") == 1);
  CHECK(spec::count_lines("a\n") == 1);
  CHECK(spec::count_lines("a\n\n") == 2);
}

TEST_CASE("a missing worktree is no_worktree, and a foreign worktree, a failing git and a cancel are git_failed",
          "[host][spec]") {
  auto const tree = bench{};
  SECTION("no worktree") {
    auto request      = tree.request();
    request.worktree_ = tree.root() / "worktrees" / "absent";
    CHECK(version_of(request, call_of("docs/spec.md")) == R"({"error":"no_worktree"})");
  }
  SECTION("a worktree of another repository") {
    auto const other = tree.root() / "other";
    write(other / "docs" / "spec.md", "x\n");
    REQUIRE(shell("git init -q -b main '" + other.string() + "' && git -C '" + other.string() + "' add -A && git -C '" +
                  other.string() +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
    auto request        = tree.request();
    request.repository_ = other;
    CHECK(version_of(request, call_of("docs/spec.md")) == R"({"error":"git_failed"})");
  }
  SECTION("a git that fails or does not exist") {
    auto request = tree.request();
    request.git_ = "/usr/bin/false";
    CHECK(version_of(request, call_of("docs/spec.md")) == R"({"error":"git_failed"})");
    request.git_ = "/no/such/git";
    CHECK(version_of(request, call_of("docs/spec.md")) == R"({"error":"git_failed"})");
  }
  SECTION("a symlink to the worktree") {
    auto const link = tree.root() / "link";
    std::filesystem::create_directory_symlink(tree.worktree_, link);
    auto request      = tree.request();
    request.worktree_ = link;
    CHECK(version_of(request, call_of("docs/spec.md")) == R"({"error":"git_failed"})");
  }
  SECTION("a cancelled read") {
    auto source = std::stop_source{};
    source.request_stop();
    auto request  = tree.request();
    request.stop_ = source.get_token();
    CHECK(version_of(request, call_of("docs/spec.md")) == R"({"error":"git_failed"})");
  }
}

TEST_CASE("the input is exactly a version call or a batch call", "[host][spec]") {
  auto const id = std::string(64, 'b');
  CHECK(spec::validate_input(R"({"op":"version","path":"docs/spec.md","revision":1})").has_value());
  CHECK(spec::validate_input(std::format(R"({{"op":"batch","batch_id":"{}"}})", id)).has_value());
  for (
      auto const* bad : {
          R"({})",
          R"({"op":"read","path":"a","revision":1})",
          R"({"op":"version","path":"a"})",
          R"({"op":"version","revision":1})",
          R"({"op":"version","path":"a","revision":0})",
          R"({"op":"version","path":"a","revision":1001})",
          R"({"op":"version","path":"a","revision":1.5})",
          R"({"op":"version","path":"a","revision":"1"})",
          R"({"op":"version","path":"a","revision":1,"text":"x"})",
          R"({"op":"digest","text":"abc"})",
          R"({"op":"batch"})",
          R"({"op":"batch","batch_id":"short"})",
          R"({"op":"batch","batch_id":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"})",
          R"({"op":"batch","batch_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","path":"a"})",
          R"({"op":"version","path":"a","revision":1,"batch_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"})",
          R"({"op":"version","path":"a","revision":1,"revision":2})",
          R"([])",
      }) {
    CAPTURE(bad);
    CHECK_FALSE(spec::validate_input(bad).has_value());
  }
  auto const answered = [&](std::string_view body) {
    return spec::validate_input(std::format(R"({{"op":"version","path":"a","revision":2,"answered":{}}})", body));
  };
  CHECK(answered(std::format(R"({{"batch_id":"{}","answers":[{{"id":"c1","verdict":"answered","text":"Yes."}}]}})", id))
            .has_value());
  CHECK_FALSE(answered(std::format(R"({{"batch_id":"{}","answers":[]}})", id)).has_value());
  CHECK_FALSE(answered(R"({"batch_id":"short","answers":[{"id":"c1","verdict":"applied","text":"x"}]})").has_value());
  CHECK_FALSE(
      answered(std::format(R"({{"batch_id":"{}","answers":[{{"id":"c1","verdict":"maybe","text":"x"}}]}})", id)).has_value());
  CHECK_FALSE(
      answered(std::format(R"({{"batch_id":"{}","answers":[{{"id":"C1","verdict":"applied","text":"x"}}]}})", id)).has_value());
  CHECK_FALSE(
      answered(std::format(R"({{"batch_id":"{}","answers":[{{"id":"c1","verdict":"applied","text":""}}]}})", id)).has_value());
  CHECK_FALSE(
      answered(
          std::format(
              R"({{"batch_id":"{}","answers":[{{"id":"c1","verdict":"applied","text":"x"}},{{"id":"c1","verdict":"applied","text":"y"}}]}})",
              id))
          .has_value());
  CHECK_FALSE(
      answered(std::format(R"({{"batch_id":"{}","answers":[{{"id":"c1","verdict":"applied","text":"x","extra":1}}]}})", id))
          .has_value());
  CHECK_FALSE(answered(std::format(R"({{"batch_id":"{}","answers":[{{"id":"c1","verdict":"applied","text":"{}"}}]}})", id,
                                   std::string(1'025, 'a')))
                  .has_value());
  CHECK_FALSE(answered(std::format(R"({{"batch_id":"{}","answers":[{{"id":"c1","verdict":"applied","text":"a\u0007b"}}]}})", id))
                  .has_value());
  // 64 answers are allowed, 65 are not.
  auto many = [&](int count) {
    auto list = std::string{};
    for (auto index = 0; index < count; ++index) {
      list += std::format(R"({}{{"id":"c{}","verdict":"applied","text":"x"}})", index == 0 ? "" : ",", index);
    }
    return answered(std::format(R"({{"batch_id":"{}","answers":[{}]}})", id, list));
  };
  CHECK(many(64).has_value());
  CHECK_FALSE(many(65).has_value());
}

TEST_CASE("the contract's schemas are canonical JSON with stable digests", "[host][spec]") {
  for (auto const schema : {spec::input_schema_json(), spec::result_schema_json(), spec::limits_schema_json()}) {
    auto const parsed = json::document::parse(schema);
    REQUIRE(parsed.has_value());
    CHECK(json::minify(parsed->root()).value() == schema);
  }
  CHECK(spec::input_schema_sha256().size() == 64);
  CHECK(spec::input_schema_sha256() != snap::input_schema_sha256());
  CHECK(spec::result_schema_sha256() != snap::result_schema_sha256());
  CHECK(spec::input_schema_sha256() != spec::result_schema_sha256());
}

TEST_CASE("grant limits are exactly a normalized absolute repository", "[host][spec]") {
  CHECK(spec::validate_limits(R"({"repository":"/work/repo"})")->repository_ == "/work/repo");
  CHECK_FALSE(spec::validate_limits(R"({})"));
  CHECK_FALSE(spec::validate_limits(R"({"repository":"/work/repo","models":["haiku"]})"));
  CHECK_FALSE(spec::validate_limits(R"({"repository":"relative/repo"})"));
  CHECK_FALSE(spec::validate_limits(R"({"repository":"/work/../repo"})"));
}

TEST_CASE("blob_id names bytes in the repository's format and refuses a foreign worktree", "[host][spec]") {
  auto const tree = bench{};
  auto const id   = snap::blob_id(tree.request(), "hello\n");
  REQUIRE(id.has_value());
  // `printf 'hello\n' | git hash-object --stdin`
  CHECK(*id == "ce013625030ba8dba906f756967f9e9ca394464a");
  CHECK_FALSE(snap::blob_id(snap::request{.worktree_ = tree.root() / "nowhere", .repository_ = tree.repository_}, "x"));
  auto other        = tree.request();
  other.repository_ = tree.root();
  CHECK_FALSE(snap::blob_id(other, "x"));
  // Hashing wrote no object.
  CHECK(shell("git -C '" + tree.repository_.string() + "' cat-file -e ce013625030ba8dba906f756967f9e9ca394464a 2>/dev/null") !=
        0);
}
