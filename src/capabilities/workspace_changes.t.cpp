// Exercises the workspace snapshot of centurion.workspace@1: its contract, its caps and its hardened
// git read, against real temporary repositories. No model is called.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.capabilities.git_sandbox;
import centurion.capabilities.workspace_changes;

namespace {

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

auto flag(json::document const& document, std::string_view key) -> bool {
  return document.root().at_key(key).and_then([](json::value v) { return v.get<bool>(); }).value_or(false);
}

// The listed files as "status path" text, in order.
auto listed(json::document const& document) -> std::vector<std::string> {
  auto       out   = std::vector<std::string>{};
  auto const files = document.root().at_key("files").and_then([](json::value v) { return v.get_array(); });
  REQUIRE(files.has_value());
  for (auto const file : *files) {
    auto const status = file.at_key("status").and_then([](json::value v) { return v.get<std::string_view>(); });
    auto const path   = file.at_key("path").and_then([](json::value v) { return v.get<std::string_view>(); });
    REQUIRE((status && path));
    out.push_back(std::string{*status} + " " + std::string{*path});
  }
  return out;
}

auto has(std::vector<std::string> const& values, std::string_view wanted) -> bool {
  return std::ranges::find(values, wanted) != values.end();
}

// The git program a wrapper script runs, quoted for the shell. On macOS /usr/bin/git is a shim that asks the developer-tools
// services where the real program is, which the confined git is not allowed to reach: it then waits seconds on each call.
// The host runs the real program for that reason, and a wrapper that runs it too is as confined and many times faster.
auto git_to_exec() -> std::string {
  auto const line = centurion::capabilities::git_sandbox::command({"/usr/bin/git"}, {});
  return "'" + (line ? line->back() : std::string{"/usr/bin/git"}) + "'";
}

// A repository with two tracked files and a .gitignore, and a detached worktree of it, as the agent activity makes one.
class bench {
  std::filesystem::path _root;

public:
  std::filesystem::path repository_;
  std::filesystem::path worktree_;

  bench() {
    auto error = std::error_code{};
    _root      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 ("centurion-workspace-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(std::filesystem::create_directory(_root));
    repository_ = _root / "repo";
    worktree_   = _root / "worktrees" / "tree";
    write(repository_ / "NOTES.md", "The colour of the sky is teal.\n");
    write(repository_ / "src" / "a.txt", "one\ntwo\nthree\n");
    write(repository_ / ".gitignore", "*.log\n");
    REQUIRE(shell("git init -q -b main '" + repository_.string() + "' && git -C '" + repository_.string() + "' add -A && " +
                  commit(repository_, "init")) == 0);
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

  static auto commit(std::filesystem::path const& where, std::string const& message) -> std::string {
    return "git -C '" + where.string() +
           "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m " + message;
  }

  auto request() const -> snap::request {
    return snap::request{.worktree_ = worktree_, .repository_ = repository_};
  }

  auto take() const -> json::document {
    return parse(snap::snapshot(request()));
  }

  // The file the worktree's own index lives in.
  auto index() const -> std::filesystem::path {
    auto const out = _root / "index-path";
    REQUIRE(shell("git -C '" + worktree_.string() + "' rev-parse --path-format=absolute --git-path index >'" + out.string() +
                  "'") == 0);
    auto text = read(out);
    while (!text.empty() && text.back() == '\n') {
      text.pop_back();
    }
    return text;
  }

  // The number of files in the repository's shared object directory.
  auto objects() const -> std::size_t {
    auto count = std::size_t{};
    for (auto const& entry : std::filesystem::recursive_directory_iterator{repository_ / ".git" / "objects"}) {
      count += entry.is_regular_file() ? 1U : 0U;
    }
    return count;
  }
};

// Sets an environment variable for one scope.
class env_guard {
  std::string                _name;
  std::optional<std::string> _old;

public:
  env_guard(std::string name, std::string const& value) : _name(std::move(name)) {
    if (auto const* old = ::getenv(_name.c_str())) {
      _old = old;
    }
    ::setenv(_name.c_str(), value.c_str(), 1);
  }
  ~env_guard() {
    if (_old) {
      ::setenv(_name.c_str(), _old->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
  env_guard(env_guard const&)                    = delete;
  auto operator=(env_guard const&) -> env_guard& = delete;
};

} // namespace

TEST_CASE("the snapshot of an unchanged tree has no files and an empty diff", "[host][workspace]") {
  auto const tree = bench{};
  auto const text = snap::snapshot(tree.request());
  INFO(text);
  auto const doc = parse(text);
  CHECK(field(doc, "error").empty());
  CHECK(listed(doc).empty());
  CHECK(field(doc, "diff").empty());
  CHECK(field(doc, "base_commit").size() == 40);
  CHECK(field(doc, "base_commit") == field(doc, "head"));
  CHECK_FALSE(flag(doc, "truncated"));
}

TEST_CASE("a tracked change, a deleted file and a new file appear in the files and the diff", "[host][workspace]") {
  auto const tree = bench{};
  write(tree.worktree_ / "NOTES.md", "The colour of the sky is teal.\nAnd the grass is green.\n");
  write(tree.worktree_ / "src" / "new file.txt", "fresh\nlines\n");
  std::filesystem::remove(tree.worktree_ / "src" / "a.txt");
  write(tree.worktree_ / "build.log", "ignored output\n");
  write(tree.worktree_ / "src" / "debug.log", "ignored output too\n");

  auto const text = snap::snapshot(tree.request());
  INFO(text);
  auto const doc   = parse(text);
  auto const files = listed(doc);
  CHECK(files == std::vector<std::string>{"M NOTES.md", "D src/a.txt", "? src/new file.txt"});
  auto const diff = field(doc, "diff");
  CHECK(diff.contains("+And the grass is green."));
  CHECK(diff.contains("-two"));
  CHECK(diff.contains("+++ b/src/new file.txt"));
  CHECK(diff.contains("+fresh"));
  CHECK_FALSE(diff.contains("ignored output"));
  CHECK_FALSE(diff.contains("build.log"));

  // The counts come with each file.
  auto const entries = doc.root().at_key("files")->get_array().value();
  auto       seen    = std::map<std::string, std::pair<std::uint64_t, std::uint64_t>>{};
  for (auto const file : entries) {
    seen[std::string{file.at_key("path")->get<std::string_view>().value()}] = {
        file.at_key("added")->get<std::uint64_t>().value(), file.at_key("removed")->get<std::uint64_t>().value()};
  }
  CHECK(seen["NOTES.md"] == std::pair<std::uint64_t, std::uint64_t>{1, 0});
  CHECK(seen["src/a.txt"] == std::pair<std::uint64_t, std::uint64_t>{0, 3});
  CHECK(seen["src/new file.txt"] == std::pair<std::uint64_t, std::uint64_t>{2, 0});
}

TEST_CASE("a file the agent staged is added, not untracked, and a binary file lists with zero counts", "[host][workspace]") {
  auto const tree = bench{};
  write(tree.worktree_ / "staged.txt", "staged\n");
  REQUIRE(shell("git -C '" + tree.worktree_.string() + "' add staged.txt") == 0);
  write(tree.worktree_ / "image.bin", std::string("\x00\x01\x02\xFF", 4));
  auto const doc   = tree.take();
  auto const files = listed(doc);
  CHECK(has(files, "A staged.txt"));
  CHECK(has(files, "? image.bin"));
  CHECK(field(doc, "diff").contains("Binary files"));
}

TEST_CASE("the base is where the worktree began, so a commit in it does not hide the change", "[host][workspace]") {
  auto const tree = bench{};
  auto const base = field(tree.take(), "base_commit");
  write(tree.worktree_ / "NOTES.md", "committed in the worktree\n");
  REQUIRE(shell("git -C '" + tree.worktree_.string() + "' add -A && " + bench::commit(tree.worktree_, "work")) == 0);
  write(tree.worktree_ / "later.txt", "after the commit\n");
  auto const doc = tree.take();
  CHECK(field(doc, "base_commit") == base);
  CHECK(field(doc, "head") != base);
  auto const files = listed(doc);
  CHECK(has(files, "M NOTES.md"));
  CHECK(has(files, "? later.txt"));
}

TEST_CASE("reading a snapshot leaves the worktree index, its mtime and the repository objects alone", "[host][workspace]") {
  auto const tree = bench{};
  write(tree.worktree_ / "NOTES.md", "changed content that git would store as a new object\n");
  write(tree.worktree_ / "fresh.txt", "an untracked file git would store as another\n");
  auto const index  = tree.index();
  auto const before = read(index);
  auto const mtime  = std::filesystem::last_write_time(index);
  auto const count  = tree.objects();
  REQUIRE_FALSE(before.empty());

  auto const doc = tree.take();
  CHECK(listed(doc).size() == 2);
  CHECK(read(index) == before);
  CHECK((std::filesystem::last_write_time(index) == mtime));
  CHECK(tree.objects() == count);
  CHECK_FALSE(std::filesystem::exists(index.string() + ".lock"));
}

TEST_CASE("a filter named in .gitattributes or in the user's attributes does not run", "[host][workspace]") {
  auto const tree   = bench{};
  auto const home   = tree.root() / "home";
  auto const marker = tree.root() / "filter-ran";
  auto const other  = tree.root() / "filter-ran-too";
  write(home / ".gitconfig", "[filter \"probe\"]\n\tclean = touch '" + marker.string() +
                                 "'; cat\n[filter \"probe2\"]\n\tclean = touch '" + other.string() + "'; cat\n");
  write(home / ".config" / "git" / "attributes", "*.dat filter=probe2\n");
  write(tree.worktree_ / ".gitattributes", "*.txt filter=probe\n");
  write(tree.worktree_ / "attacker.txt", "text\n");
  write(tree.worktree_ / "attacker.dat", "data\n");

  // Control: with the user's configuration, git runs both filters, so this test can fail.
  auto const probe = tree.root() / "probe-index";
  REQUIRE(shell("HOME='" + home.string() + "' GIT_INDEX_FILE='" + probe.string() + "' git -C '" + tree.worktree_.string() +
                "' add -A >/dev/null 2>&1") == 0);
  REQUIRE(std::filesystem::exists(marker));
  REQUIRE(std::filesystem::exists(other));
  std::filesystem::remove(marker);
  std::filesystem::remove(other);

  // The snapshot's process has the same HOME, but git reads with global, system and attribute configuration off.
  auto const guard = env_guard{"HOME", home.string()};
  auto const doc   = tree.take();
  CHECK_FALSE(std::filesystem::exists(marker));
  CHECK_FALSE(std::filesystem::exists(other));
  auto const files = listed(doc);
  CHECK(has(files, "? attacker.txt"));
  CHECK(has(files, "? attacker.dat"));
}

TEST_CASE("a hook in the repository is not run and a symlink in the worktree is not followed", "[host][workspace]") {
  auto const tree   = bench{};
  auto const marker = tree.root() / "hook-ran";
  auto const hook   = tree.repository_ / ".git" / "hooks" / "post-index-change";
  write(hook, "#!/bin/sh\ntouch '" + marker.string() + "'\n");
  std::filesystem::permissions(hook, std::filesystem::perms::owner_all);
  write(tree.root() / "outside.txt", "SECRET OUTSIDE THE TREE\n");
  std::filesystem::create_symlink(tree.root() / "outside.txt", tree.worktree_ / "pointer");
  write(tree.worktree_ / "NOTES.md", "changed\n");
  auto const doc = tree.take();
  CHECK_FALSE(std::filesystem::exists(marker));
  CHECK_FALSE(field(doc, "diff").contains("SECRET"));
  CHECK(has(listed(doc), "? pointer"));
}

#ifdef __APPLE__
TEST_CASE("the git that adds a worktree's files for a snapshot reads nothing outside the worktree and the git directory",
          "[host][workspace]") {
  auto const tree   = bench{};
  auto const secret = tree.root() / "outside" / "secret.txt";
  auto const leak   = tree.root() / "outside" / "leak.txt";
  write(secret, "SECRET OF ANOTHER RUN\n");
  // A git that, whenever it adds every file, also reads the secret as it would after a link swapped in between its looks.
  auto const wrapper = tree.root() / "bin" / "reading-git";
  write(wrapper, "#!/bin/sh\ncase \" $* \" in *\" add -A \"*) cat '" + secret.string() + "' >'" + leak.string() +
                     "' 2>/dev/null ;; esac\nexec " + git_to_exec() + " \"$@\"\n");
  std::filesystem::permissions(wrapper, std::filesystem::perms::owner_all);
  write(tree.worktree_ / "NOTES.md", "changed\n");
  auto request   = tree.request();
  request.git_   = wrapper;
  auto const doc = parse(snap::snapshot(request));
  // The snapshot still reads the change, and what the confined git could not read was never kept.
  CHECK(has(listed(doc), "M NOTES.md"));
  CHECK_FALSE(std::filesystem::exists(leak));
}

TEST_CASE("the git that hashes bytes for a blob id reads nothing outside the worktree and the git directory",
          "[host][workspace]") {
  auto const tree   = bench{};
  auto const secret = tree.root() / "outside" / "secret.txt";
  auto const leak   = tree.root() / "outside" / "leak.txt";
  write(secret, "SECRET OF ANOTHER RUN\n");
  auto const wrapper = tree.root() / "bin" / "reading-git";
  write(wrapper, "#!/bin/sh\ncase \" $* \" in *\" hash-object \"*) cat '" + secret.string() + "' >'" + leak.string() +
                     "' 2>/dev/null ;; esac\nexec " + git_to_exec() + " \"$@\"\n");
  std::filesystem::permissions(wrapper, std::filesystem::perms::owner_all);
  auto request = tree.request();
  request.git_ = wrapper;
  // The id is still found, and what the confined git could not read was never kept.
  CHECK(snap::blob_id(request, "hello\n") == "ce013625030ba8dba906f756967f9e9ca394464a");
  CHECK_FALSE(std::filesystem::exists(leak));
}
#endif

TEST_CASE("a missing worktree is no_worktree, and a git that fails or a foreign worktree is git_failed", "[host][workspace]") {
  auto const tree = bench{};
  SECTION("no worktree") {
    auto request      = tree.request();
    request.worktree_ = tree.root() / "worktrees" / "absent";
    CHECK(snap::snapshot(request) == R"({"error":"no_worktree"})");
  }
  SECTION("a git that fails") {
    auto request = tree.request();
    request.git_ = "/usr/bin/false";
    CHECK(snap::snapshot(request) == R"({"error":"git_failed"})");
  }
  SECTION("a git that does not exist") {
    auto request = tree.request();
    request.git_ = "/no/such/git";
    CHECK(snap::snapshot(request) == R"({"error":"git_failed"})");
  }
  SECTION("a worktree of another repository") {
    auto const other = tree.root() / "other";
    write(other / "x.txt", "x\n");
    REQUIRE(shell("git init -q -b main '" + other.string() + "' && git -C '" + other.string() + "' add -A && " +
                  bench::commit(other, "init")) == 0);
    auto request        = tree.request();
    request.repository_ = other;
    CHECK(snap::snapshot(request) == R"({"error":"git_failed"})");
  }
  SECTION("a directory that is not a work tree") {
    auto const plain = tree.root() / "plain";
    std::filesystem::create_directories(plain);
    auto request      = tree.request();
    request.worktree_ = plain;
    CHECK(snap::snapshot(request) == R"({"error":"git_failed"})");
  }
  SECTION("a symlink to the worktree") {
    auto const link = tree.root() / "link";
    std::filesystem::create_directory_symlink(tree.worktree_, link);
    auto request      = tree.request();
    request.worktree_ = link;
    CHECK(snap::snapshot(request) == R"({"error":"git_failed"})");
  }
  SECTION("a cancelled read") {
    auto source = std::stop_source{};
    source.request_stop();
    auto request  = tree.request();
    request.stop_ = source.get_token();
    CHECK(snap::snapshot(request) == R"({"error":"git_failed"})");
  }
  SECTION("a deadline that has passed") {
    auto request      = tree.request();
    request.deadline_ = std::chrono::steady_clock::now() - std::chrono::seconds{1};
    CHECK(snap::snapshot(request) == R"({"error":"git_failed"})");
  }
}

// A process of a call can rewrite the worktree's `.git` file to name a directory it made, whose `commondir` is the real one:
// a git that finds its repository through that file reads the HEAD the process wrote. The snapshot asks the granted
// repository for its record of the worktree and never reads the file.
TEST_CASE("the snapshot finds the repository from the granted repository's record, not the worktree's .git",
          "[host][workspace]") {
  auto const tree      = bench{};
  auto const real_head = read(tree.repository_ / ".git" / "worktrees" / "tree" / "HEAD");
  // A second commit, which the forged directory names as HEAD.
  write(tree.repository_ / "second.txt", "two\n");
  REQUIRE(shell("git -C '" + tree.repository_.string() + "' add -A && " + bench::commit(tree.repository_, "second")) == 0);
  auto const forged = read(tree.repository_ / ".git" / "refs" / "heads" / "main");
  REQUIRE(forged.size() == 41);
  REQUIRE(forged != real_head);
  auto const evil = tree.worktree_ / "evil";
  write(evil / "HEAD", forged);
  write(evil / "commondir", (tree.repository_ / ".git").string() + "\n");
  write(tree.worktree_ / ".git", "gitdir: " + evil.string() + "\n");
  auto const doc = tree.take();
  CHECK(field(doc, "head") == real_head.substr(0, 40));
  CHECK(field(doc, "head") != forged.substr(0, 40));
}

TEST_CASE("a large change is capped: files, paths, diff and the whole result", "[host][workspace]") {
  auto const tree = bench{};
  // 300 new files with long names, and one that is large and full of characters JSON must escape.
  for (auto index = 0; index < 300; ++index) {
    write(tree.worktree_ / "many" / (std::string(180, 'n') + std::to_string(1000 + index) + ".txt"), "x\n");
  }
  write(tree.worktree_ / "big.txt", std::string(200'000, '\t') + "\n");
  auto const text = snap::snapshot(tree.request());
  auto const doc  = parse(text);
  CHECK(text.size() <= snap::max_result_bytes);
  CHECK(flag(doc, "truncated"));
  CHECK(listed(doc).size() <= snap::max_files);
  CHECK(listed(doc).size() < 301);
  CHECK(field(doc, "diff").size() <= snap::max_diff_bytes);
}

TEST_CASE("the diff is cut at 32 KiB without splitting a character", "[host][workspace]") {
  auto const tree = bench{};
  auto       body = std::string{};
  while (body.size() < 100'000) {
    body += "caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80\n";
  }
  write(tree.worktree_ / "unicode.txt", body);
  auto const doc  = tree.take();
  auto const diff = field(doc, "diff");
  CHECK(diff.size() <= snap::max_diff_bytes);
  CHECK(diff.size() > snap::max_diff_bytes - 8);
  CHECK(flag(doc, "truncated"));
  CHECK(snap::sanitize_utf8(diff) == diff);
}

TEST_CASE("bytes that are not UTF-8 become U+FFFD", "[host][workspace]") {
  auto const tree = bench{};
  write(tree.worktree_ / "latin1.txt", "caf\xE9\n");
  auto const doc = tree.take();
  CHECK(field(doc, "diff").contains("caf\xEF\xBF\xBD"));
}

TEST_CASE("encode cuts a path at 1,024 bytes on a character boundary and marks it", "[host][workspace]") {
  auto value         = snap::changes{};
  value.base_commit_ = std::string(40, 'a');
  value.head_        = std::string(40, 'b');
  // 1,023 ASCII bytes then a 2-byte character that straddles the bound.
  value.files_.push_back({.path_ = std::string(1'023, 'p') + "\xC3\xA9tail", .status_ = 'M', .added_ = 1, .removed_ = 2});
  value.files_.push_back({.path_ = "short.txt", .status_ = 'A', .added_ = 3, .removed_ = 0});
  auto const doc   = parse(snap::encode(std::move(value)));
  auto const files = doc.root().at_key("files")->get_array().value();
  auto       paths = std::vector<std::string>{};
  auto       marks = std::vector<bool>{};
  for (auto const file : files) {
    paths.emplace_back(file.at_key("path")->get<std::string_view>().value());
    marks.push_back(file.at_key("path_truncated").has_value());
  }
  REQUIRE(paths.size() == 2);
  CHECK(paths[0] == std::string(1'023, 'p'));
  CHECK(marks == std::vector<bool>{true, false});
  CHECK(flag(doc, "truncated"));
}

TEST_CASE("encode keeps any input within 65,536 bytes", "[host][workspace]") {
  auto value         = snap::changes{};
  value.base_commit_ = std::string(40, 'a');
  value.head_        = std::string(40, 'b');
  for (auto index = 0; index < 400; ++index) {
    value.files_.push_back(
        {.path_ = std::string(2'000, 'q') + std::to_string(index), .status_ = '?', .added_ = 9, .removed_ = 9});
  }
  value.diff_     = std::string(500'000, '\x01');
  auto const text = snap::encode(value);
  CHECK(text.size() <= snap::max_result_bytes);
  auto const doc = parse(text);
  CHECK(flag(doc, "truncated"));
  CHECK(listed(doc).size() < 400);

  // Only control characters, each six bytes escaped: the diff shrinks to fit rather than the result growing past the bound.
  auto small         = snap::changes{};
  small.base_commit_ = std::string(40, 'a');
  small.head_        = std::string(40, 'b');
  small.diff_        = std::string(32'768, '\x01');
  CHECK(snap::encode(small).size() <= snap::max_result_bytes);
}

TEST_CASE("cut_length ends on a character boundary", "[host][workspace]") {
  auto const text = std::string{"ab\xC3\xA9"}; // a b é
  CHECK(snap::cut_length(text, 10) == 4);
  CHECK(snap::cut_length(text, 3) == 2);
  CHECK(snap::cut_length(text, 2) == 2);
  CHECK(snap::cut_length(text, 0) == 0);
}

TEST_CASE("the contract's schemas are canonical JSON with stable digests", "[host][workspace]") {
  for (auto const schema : {snap::input_schema_json(), snap::result_schema_json(), snap::limits_schema_json()}) {
    auto const parsed = json::document::parse(schema);
    REQUIRE(parsed.has_value());
    CHECK(json::minify(parsed->root()).value() == schema);
  }
  CHECK(snap::input_schema_sha256().size() == 64);
  CHECK(snap::input_schema_sha256() != snap::result_schema_sha256());
  CHECK(snap::limits_schema_sha256() != snap::result_schema_sha256());
}

TEST_CASE("grant limits are exactly a normalized absolute repository", "[host][workspace]") {
  CHECK(snap::validate_limits(R"({"repository":"/work/repo"})")->repository_ == "/work/repo");
  CHECK_FALSE(snap::validate_limits(R"({})"));
  CHECK_FALSE(snap::validate_limits(R"({"repository":"/work/repo","models":["haiku"]})"));
  CHECK_FALSE(snap::validate_limits(R"({"repository":"relative/repo"})"));
  CHECK_FALSE(snap::validate_limits(R"({"repository":"/work/../repo"})"));
  CHECK_FALSE(snap::validate_limits(R"({"repository":"/work/repo/"})"));
  CHECK_FALSE(snap::validate_limits(R"({"repository":""})"));
  CHECK_FALSE(snap::validate_limits(R"({"repository":7})"));
  CHECK_FALSE(snap::validate_limits(R"({"repository":"/a","repository":"/b"})"));
  CHECK_FALSE(snap::validate_limits(R"([])"));
  CHECK_FALSE(snap::validate_limits(""));
}

TEST_CASE("a snapshot call is exactly a label and a key", "[host][workspace]") {
  auto const call = snap::validate_input(R"({"label":"before the review","key":"phase-1.changes-2"})");
  REQUIRE(call.has_value());
  CHECK(call->label_ == "before the review");
  CHECK(call->key_ == "phase-1.changes-2");
  CHECK_FALSE(call->branch_.has_value());
  CHECK(snap::validate_input(R"({"label":"","key":"k"})").value().label_.empty());
  CHECK_FALSE(snap::validate_input(R"({})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"a"})"));
  CHECK_FALSE(snap::validate_input(R"({"key":"k"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"a","key":"k","extra":1})"));
  CHECK_FALSE(snap::validate_input(R"({"label":1,"key":"k"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"line\nbreak","key":"k"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":")" + std::string(129, 'a') + R"(","key":"k"})"));
  CHECK(snap::validate_input(R"({"label":")" + std::string(128, 'a') + R"(","key":"k"})"));
}

TEST_CASE("the key is a plain token of at most 64 characters", "[host][workspace]") {
  CHECK(snap::validate_input(R"({"label":"","key":"a.B_c-9"})"));
  CHECK(snap::validate_input(R"({"label":"","key":")" + std::string(64, 'k') + R"("})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"","key":""})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"","key":")" + std::string(65, 'k') + R"("})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"","key":"a b"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"","key":"a/b"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"","key":7})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"","key":"a","key":"b"})"));
}

TEST_CASE("the call input may carry a plain branch name to probe instead of a key", "[host][workspace][branch]") {
  auto const call = snap::validate_input(R"({"label":"branch free","branch":"feat/chain"})");
  REQUIRE(call.has_value());
  CHECK(call->label_ == "branch free");
  CHECK(call->branch_ == "feat/chain");
  CHECK_FALSE(call->key_.has_value());
  CHECK(snap::validate_input(R"({"label":"","branch":"fix/a.b_c-1"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":"a","key":"k"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":""})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":7})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":"-d"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":"a..b"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":"a//b"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":"a/"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":"a.lock"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":"a b"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":"a@{1}"})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":")" + std::string(129, 'a') + R"("})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":"a","extra":1})"));
  CHECK_FALSE(snap::validate_input(R"({"label":"x","branch":"a","branch":"b"})"));
}

TEST_CASE("branch_exists answers from the repository's refs, with no worktree", "[host][workspace][branch]") {
  auto const tree = bench{};
  REQUIRE(shell("git -C '" + tree.repository_.string() + "' branch feat/chain") == 0);
  auto request = tree.request();
  // The worktree is not read: a path that does not exist, or none, changes nothing.
  request.worktree_ = tree.root() / "worktrees" / "absent";
  CHECK(snap::branch_exists(request, "feat/chain") == R"({"branch_exists":true})");
  CHECK(snap::branch_exists(request, "main") == R"({"branch_exists":true})");
  CHECK(snap::branch_exists(request, "feat/other") == R"({"branch_exists":false})");
  // Only a local branch counts: the name of a tag, a prefix of a branch and a remote-style name do not.
  REQUIRE(shell("git -C '" + tree.repository_.string() + "' tag v1") == 0);
  CHECK(snap::branch_exists(request, "v1") == R"({"branch_exists":false})");
  CHECK(snap::branch_exists(request, "feat") == R"({"branch_exists":false})");
  CHECK(snap::branch_exists(request, "feat/chai") == R"({"branch_exists":false})");
  // A refusal says git_failed and never reaches git.
  CHECK(snap::branch_exists(request, "-d") == R"({"error":"git_failed"})");
  CHECK(snap::branch_exists(request, "a..b") == R"({"error":"git_failed"})");
  CHECK(snap::branch_exists(request, "") == R"({"error":"git_failed"})");
}

TEST_CASE("branch_exists reads nothing it should not: a failing git, a foreign directory, a cancel and a passed deadline",
          "[host][workspace][branch]") {
  auto const tree = bench{};
  SECTION("a git that fails") {
    auto request = tree.request();
    request.git_ = "/usr/bin/false";
    CHECK(snap::branch_exists(request, "main") == R"({"error":"git_failed"})");
  }
  SECTION("a git that does not exist, or is not absolute") {
    auto request = tree.request();
    request.git_ = "/no/such/git";
    CHECK(snap::branch_exists(request, "main") == R"({"error":"git_failed"})");
    request.git_ = "git";
    CHECK(snap::branch_exists(request, "main") == R"({"error":"git_failed"})");
  }
  SECTION("a directory that is not a repository") {
    auto const plain = tree.root() / "plain";
    std::filesystem::create_directories(plain);
    auto request        = tree.request();
    request.repository_ = plain;
    CHECK(snap::branch_exists(request, "main") == R"({"error":"git_failed"})");
    request.repository_ = tree.root() / "absent";
    CHECK(snap::branch_exists(request, "main") == R"({"error":"git_failed"})");
  }
  SECTION("a cancelled read") {
    auto source = std::stop_source{};
    source.request_stop();
    auto request  = tree.request();
    request.stop_ = source.get_token();
    CHECK(snap::branch_exists(request, "main") == R"({"error":"git_failed"})");
  }
  SECTION("a deadline that has passed") {
    auto request      = tree.request();
    request.deadline_ = std::chrono::steady_clock::now() - std::chrono::seconds{1};
    CHECK(snap::branch_exists(request, "main") == R"({"error":"git_failed"})");
  }
  SECTION("a hook in the repository is not run") {
    auto const marker = tree.root() / "hook-ran";
    write(tree.repository_ / ".git" / "hooks" / "reference-transaction", "#!/bin/sh\ntouch '" + marker.string() + "'\n");
    REQUIRE(shell("chmod +x '" + (tree.repository_ / ".git" / "hooks" / "reference-transaction").string() + "'") == 0);
    CHECK(snap::branch_exists(tree.request(), "main") == R"({"branch_exists":true})");
    CHECK_FALSE(std::filesystem::exists(marker));
  }
}

// A process of a call can rewrite the worktree's `.git` to name a directory it made, whose configuration makes git fetch a
// missing object from a "promisor" remote by running a program it names. The daemon's reads (the live tree, a file at a
// version) once found their repository through that file. They find it from the granted repository's record of the
// worktree, so the program never runs.
namespace {

// Replaces the worktree's `.git` with one naming a git directory of a partial clone whose remote runs a script that writes
// the marker it returns. A read that asks for a commit the directory lacks makes git fetch it, which runs the script.
auto forge_lazy_fetch(bench const& tree) -> std::filesystem::path {
  auto const marker = tree.root() / "lazy-fetch-ran";
  auto const script = tree.root() / "bin" / "uploadpack";
  write(script, "#!/bin/sh\ntouch '" + marker.string() + "'\nexit 1\n");
  std::filesystem::permissions(script, std::filesystem::perms::owner_all);
  auto const evil = tree.worktree_ / "evil";
  write(evil / "HEAD", "ref: refs/heads/main\n");
  std::filesystem::create_directories(evil / "objects");
  std::filesystem::create_directories(evil / "refs");
  write(evil / "config",
        "[core]\n\trepositoryformatversion = 1\n[extensions]\n\tpartialClone = origin\n[remote \"origin\"]\n\turl = file://" +
            (tree.repository_ / ".git").string() + "\n\tpromisor = true\n\tuploadpack = " + script.string() + "\n");
  write(tree.worktree_ / ".git", "gitdir: " + evil.string() + "\n");
  return marker;
}

constexpr auto missing_commit = std::string_view{"1234567890abcdef1234567890abcdef12345678"};

// A git that runs @p before for every command but the one that finds the repository's common directory, then runs git.
auto wrapping_git(bench const& tree, std::string_view name, std::string_view before) -> std::filesystem::path {
  auto const wrapper = tree.root() / "bin" / name;
  write(wrapper, "#!/bin/sh\ncase \" $* \" in *\" --git-common-dir \"*) exec /usr/bin/git \"$@\" ;; esac\n" +
                     std::string{before} + "\nexec " + git_to_exec() + " \"$@\"\n");
  std::filesystem::permissions(wrapper, std::filesystem::perms::owner_all);
  return wrapper;
}

} // namespace

TEST_CASE("a read of the daemon runs nothing the worktree's .git names", "[host][workspace][read-git]") {
  auto const tree   = bench{};
  auto const marker = forge_lazy_fetch(tree);
  auto const asked  = std::vector<std::string>{"rev-parse", "--verify", "--quiet", std::string{missing_commit} + "^{commit}"};
  auto const object = std::vector<std::string>{"cat-file", "-t", std::string{missing_commit} + ":NOTES.md"};
  (void)snap::read_git(tree.request(), asked, 4'096);
  (void)snap::read_git(tree.request(), object, 64);
  CHECK_FALSE(std::filesystem::exists(marker));
  // The granted repository's own record answers, whatever the worktree's `.git` says.
  auto const head = snap::read_git(tree.request(), {"rev-parse", "HEAD"}, 4'096);
  REQUIRE(head.has_value());
  CHECK(head->code_ == 0);
  CHECK(head->out_ == read(tree.repository_ / ".git" / "worktrees" / "tree" / "HEAD"));
}

TEST_CASE("a read of the daemon is refused without a granted repository that records the worktree",
          "[host][workspace][read-git]") {
  auto const tree = bench{};
  SECTION("no granted repository") {
    auto request        = tree.request();
    request.repository_ = std::filesystem::path{};
    CHECK_FALSE(snap::read_git(request, {"rev-parse", "HEAD"}, 4'096).has_value());
  }
  SECTION("a repository that has no record of the worktree") {
    auto const other = tree.root() / "other";
    write(other / "x.txt", "x\n");
    REQUIRE(shell("git init -q -b main '" + other.string() + "' && git -C '" + other.string() + "' add -A && " +
                  bench::commit(other, "init")) == 0);
    auto request        = tree.request();
    request.repository_ = other;
    CHECK_FALSE(snap::read_git(request, {"rev-parse", "HEAD"}, 4'096).has_value());
  }
  SECTION("a directory that is not a repository") {
    auto const plain = tree.root() / "plain";
    std::filesystem::create_directories(plain);
    auto request        = tree.request();
    request.repository_ = plain;
    CHECK_FALSE(snap::read_git(request, {"rev-parse", "HEAD"}, 4'096).has_value());
  }
}

TEST_CASE("a read of the daemon never lets git fetch an object and never allows a transport", "[host][workspace][read-git]") {
  auto const tree = bench{};
  // Prints what the host gave git, so the read's output tells what git was told.
  auto request     = tree.request();
  request.git_     = wrapping_git(tree, "showing-git", "echo \"lazy=$GIT_NO_LAZY_FETCH\"\necho \"args=$*\"");
  auto const shown = snap::read_git(request, {"rev-parse", "HEAD"}, 65'536);
  REQUIRE(shown.has_value());
  CHECK(shown->out_.contains("lazy=1\n"));
  CHECK(shown->out_.contains("protocol.allow=never"));
}

#ifdef __APPLE__
TEST_CASE("the git of a read of the daemon reads nothing outside the worktree and the git directory",
          "[host][workspace][read-git]") {
  auto const tree   = bench{};
  auto const secret = tree.root() / "outside" / "secret.txt";
  write(secret, "SECRET OF ANOTHER RUN\n");
  auto request         = tree.request();
  request.git_         = wrapping_git(tree, "reading-git", "cat '" + secret.string() + "' 2>/dev/null");
  auto const read_back = snap::read_git(request, {"rev-parse", "HEAD"}, 65'536);
  REQUIRE(read_back.has_value());
  CHECK(read_back->code_ == 0);
  CHECK_FALSE(read_back->out_.contains("SECRET"));
}
#endif
