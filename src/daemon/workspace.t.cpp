// The live workspace reads of `centuriond` (ADR-0103), `centurion.workspace.tree` and `centurion.workspace.file`, over a real
// git worktree and a store on disk: the file set, confinement and its refusals, the size cap, the run's root, and a file at
// a spec version from the store's text, from git, as a diff only, not recorded, or with no snapshot.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.daemon;
import centurion.engine.json;
import centurion.engine.wire;
import centurion.store;

namespace {

namespace daemon = centurion::daemon;
namespace json   = centurion::engine::json;
namespace store  = centurion::store;
namespace wire   = centurion::engine::wire;
namespace fs     = std::filesystem;

constexpr auto identity = std::string_view{"/engine/c.db"};
constexpr auto root     = std::string_view{"0b6c1c62-4f8e-4f43-9d8e-2d1a8b3f0a11"};
constexpr auto child    = std::string_view{"run-child"};
constexpr auto stranger = std::string_view{"9a1d2c33-0000-4000-8000-000000000000"};

auto shell(std::string const& command) -> std::string {
  auto const full = command + " 2>/dev/null";
  auto*      pipe = ::popen(full.c_str(), "r");
  REQUIRE(pipe != nullptr);
  auto out    = std::string{};
  auto buffer = std::array<char, 4096>{};
  while (auto const count = std::fread(buffer.data(), 1, buffer.size(), pipe)) {
    out.append(buffer.data(), count);
  }
  REQUIRE(::pclose(pipe) == 0);
  return out;
}

auto trimmed(std::string text) -> std::string {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.pop_back();
  }
  return text;
}

auto write_file(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto out = std::ofstream{path, std::ios::binary};
  out << text;
}

/// A worktree for @p root under a worktrees root of its own, a git repository with three commits' worth of files, a store,
/// and the reach the operations see: `local` owns the root and its child, and no other run.
class bench {
  fs::path _dir;

public:
  std::optional<store::database> store_;

  bench() {
    auto pattern = (fs::temp_directory_path() / "cws-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _dir       = fs::canonical(pattern);
    auto wrote = store::open_writer(store_file(), identity, store::migration_mode::apply);
    REQUIRE(wrote.has_value());
    store_.emplace(std::move(*wrote));
    fs::create_directories(worktree());
    git("init -q");
    write_file(worktree() / "keep.txt", "kept\n");
    write_file(worktree() / "src/a.txt", "first\n");
    write_file(worktree() / "notes.txt", "notes\n");
    write_file(worktree() / "docs/spec.md", "Spec on disk.\n");
    write_file(worktree() / ".gitignore", ".env\n");
    git("add -A");
    git("commit -q -m base");
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    store_.reset();
    auto error = std::error_code{};
    fs::remove_all(_dir, error);
  }

  [[nodiscard]] auto dir() const -> fs::path const& {
    return _dir;
  }
  [[nodiscard]] auto store_file() const -> fs::path {
    return _dir / "store.db";
  }
  [[nodiscard]] auto worktrees() const -> fs::path {
    return _dir / "worktrees";
  }
  [[nodiscard]] auto worktree() const -> fs::path {
    return worktrees() / root;
  }

  auto git(std::string const& words) const -> std::string {
    return shell(std::format("cd '{}' && git -c core.hooksPath=/dev/null -c commit.gpgsign=false -c user.name=t "
                             "-c user.email=t@example.com {}",
                             worktree().string(), words));
  }

  [[nodiscard]] auto reach() const -> daemon::workspace_reach {
    auto reached            = daemon::workspace_reach{};
    reached.worktrees_root_ = worktrees();
    reached.root_of_        = [](std::string_view run) -> std::expected<std::string, wire::failure> {
      if (run == root || run == child) {
        return std::string{root};
      }
      return std::unexpected(wire::failure{.code_ = wire::status::not_found, .message_ = "no such run", .details_json_ = "{}"});
    };
    reached.open_store_ = [file = store_file()]() -> std::expected<std::optional<store::database>, wire::failure> {
      auto opened = store::open_reader(file, identity);
      REQUIRE(opened.has_value());
      if (!*opened) {
        return std::optional<store::database>{};
      }
      return std::optional{std::move((*opened)->connection_)};
    };
    return reached;
  }

  auto call(std::string_view operation, std::string const& args) const -> std::expected<std::string, wire::failure> {
    return daemon::workspace_operation(reach(), operation, args);
  }

  auto file(std::string_view path, std::string_view at = {}) const -> std::expected<std::string, wire::failure> {
    auto out = json::writer{};
    out.begin_object().key("run_id").value(root).key("path").value(path).end_object();
    auto args = *out.finish();
    if (!at.empty()) {
      args.pop_back();
      args += std::format(R"(,"at":{}}})", at);
    }
    return call(daemon::workspace_file_operation, args);
  }

  /// Records a snapshot of the worktree as `centurion.workspace@1` makes one: what differs from @p base, with its diff.
  auto snapshot(std::string const& base, std::string_view key, bool truncated = false) const -> void {
    git("add -A");
    auto value         = store::workspace_snapshot{};
    value.base_commit_ = base;
    value.head_        = trimmed(git("rev-parse HEAD"));
    value.truncated_   = truncated;
    auto const listed  = git(std::format("diff --cached --no-renames --name-status {} --", base));
    auto       lines   = std::istringstream{listed};
    for (auto line = std::string{}; std::getline(lines, line);) {
      auto const tab = line.find('\t');
      value.files_.push_back(store::snapshot_file{.path_ = line.substr(tab + 1), .status_ = line.front()});
    }
    value.diff_ = git(std::format("diff --cached --no-ext-diff --no-textconv --no-renames --no-color --src-prefix=a/ "
                                  "--dst-prefix=b/ {} --",
                                  base));
    git("reset -q");
    auto put = store::put_workspace_snapshot(*const_cast<bench*>(this)->store_, root, root, key, value);
    REQUIRE(put.has_value());
  }

  auto version(std::int64_t revision, std::string_view text, std::string_view conductor = root) -> void {
    auto put = store::put_spec_version(*store_, root, conductor, revision,
                                       store::spec_version_record{.path_       = "docs/spec.md",
                                                                  .blob_       = std::string(40, 'a'),
                                                                  .bytes_      = static_cast<std::int64_t>(text.size()),
                                                                  .line_count_ = store::count_lines(text),
                                                                  .text_       = std::string{text}},
                                       std::nullopt);
    REQUIRE(put.has_value());
  }
};

auto parse(std::expected<std::string, wire::failure> const& answer) -> json::document {
  INFO((answer ? *answer : answer.error().message_));
  REQUIRE(answer.has_value());
  auto document = json::document::parse(*answer);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto text_at(json::document const& document, std::string_view pointer) -> std::string {
  auto found = document.at_pointer(pointer);
  REQUIRE(found.has_value());
  auto text = found->get<std::string>();
  REQUIRE(text.has_value());
  return *text;
}

auto reason(std::expected<std::string, wire::failure> const& answer) -> std::string {
  REQUIRE_FALSE(answer.has_value());
  auto details = json::document::parse(answer.error().details_json_);
  REQUIRE(details.has_value());
  auto found = details->at_key("reason");
  return found ? found->get<std::string>().value_or("") : std::string{};
}

auto code(std::expected<std::string, wire::failure> const& answer) -> wire::status {
  REQUIRE_FALSE(answer.has_value());
  return answer.error().code_;
}

/// The paths a tree lists.
auto paths(json::document const& document) -> std::set<std::string> {
  auto out   = std::set<std::string>{};
  auto files = document.at_key("files");
  REQUIRE(files.has_value());
  for (auto const entry : *files->get_array()) {
    out.insert(*entry.at_key("path")->get<std::string>());
  }
  return out;
}

} // namespace

TEST_CASE("the live tree lists tracked and untracked files, never ignored ones or .git", "[daemon][workspace]") {
  bench const here;
  write_file(here.worktree() / ".env", "SECRET=1\n");
  write_file(here.worktree() / "new.txt", "new\n");
  fs::remove(here.worktree() / "notes.txt");
  fs::create_symlink("keep.txt", here.worktree() / "link.txt");

  auto const tree = parse(here.call(daemon::workspace_tree_operation, std::format(R"({{"run_id":"{}"}})", root)));
  CHECK(text_at(tree, "/state") == "live");
  CHECK(text_at(tree, "/root_run_id") == root);
  CHECK(paths(tree) ==
        std::set<std::string>{".gitignore", "docs/spec.md", "keep.txt", "link.txt", "new.txt", "notes.txt", "src/a.txt"});
  for (auto const entry : *tree.at_key("files")->get_array()) {
    auto const path    = *entry.at_key("path")->get<std::string>();
    auto const kind    = *entry.at_key("kind")->get<std::string>();
    auto const tracked = *entry.at_key("tracked")->get<bool>();
    INFO(path);
    if (path == "new.txt" || path == "link.txt") {
      CHECK_FALSE(tracked);
    } else {
      CHECK(tracked);
    }
    CHECK(kind == (path == "notes.txt" ? "missing" : path == "link.txt" ? "symlink" : "file"));
    if (path == "keep.txt") {
      CHECK(*entry.at_key("size")->get<std::uint64_t>() == 5);
    }
  }
  CHECK_FALSE(*tree.at_key("truncated")->get<bool>());

  SECTION("a child run resolves to its root") {
    auto const by_child = parse(here.call(daemon::workspace_tree_operation, std::format(R"({{"run_id":"{}"}})", child)));
    CHECK(text_at(by_child, "/root_run_id") == root);
    CHECK(paths(by_child) == paths(tree));
  }
  SECTION("a run the caller does not own is not found") {
    CHECK(code(here.call(daemon::workspace_tree_operation, std::format(R"({{"run_id":"{}"}})", stranger))) ==
          wire::status::not_found);
    CHECK(code(here.call(daemon::workspace_file_operation, std::format(R"({{"run_id":"{}","path":"keep.txt"}})", stranger))) ==
          wire::status::not_found);
  }
  SECTION("args are closed") {
    CHECK(code(here.call(daemon::workspace_tree_operation, std::format(R"({{"run_id":"{}","x":1}})", root))) ==
          wire::status::invalid);
    CHECK(code(here.call(daemon::workspace_tree_operation, "{}")) == wire::status::invalid);
  }
}

TEST_CASE("a root with no worktree answers no_worktree, and its files are not found", "[daemon][workspace]") {
  bench const here;
  fs::remove_all(here.worktree());
  auto const tree = parse(here.call(daemon::workspace_tree_operation, std::format(R"({{"run_id":"{}"}})", root)));
  CHECK(text_at(tree, "/state") == "no_worktree");
  CHECK(paths(tree).empty());
  CHECK(code(here.file("keep.txt")) == wire::status::not_found);
}

TEST_CASE("a live file is read only inside the worktree and the file set", "[daemon][workspace]") {
  bench const here;
  write_file(here.worktree() / ".env", "SECRET=1\n");
  write_file(here.dir() / "outside.txt", "outside\n");
  fs::create_symlink("keep.txt", here.worktree() / "inside.txt");
  fs::create_symlink(here.dir() / "outside.txt", here.worktree() / "out.txt");
  fs::create_symlink(".env", here.worktree() / "env.txt");
  fs::create_symlink(".git/config", here.worktree() / "config.txt");
  write_file(here.worktree() / "big.bin", std::string(daemon::workspace_max_file_bytes + 1, 'x'));
  write_file(here.worktree() / "blob.bin", std::string{"\xff\xfe\x00\x01", 4});

  SECTION("a tracked file answers its text and digest") {
    auto const read = parse(here.file("keep.txt"));
    CHECK(text_at(read, "/state") == "live");
    CHECK(text_at(read, "/text") == "kept\n");
    CHECK(text_at(read, "/encoding") == "utf-8");
    CHECK(*read.at_key("bytes")->get<std::uint64_t>() == 5);
    CHECK(text_at(read, "/sha256").size() == 64);
  }
  SECTION("a symlink inside the worktree to a file of the set is followed") {
    CHECK(text_at(parse(here.file("inside.txt")), "/text") == "kept\n");
  }
  SECTION("binary bytes answer no text") {
    auto const read = parse(here.file("blob.bin"));
    CHECK(text_at(read, "/encoding") == "binary");
    CHECK_FALSE(read.at_key("text").has_value());
  }
  SECTION("refused paths") {
    for (auto const* path : {"", "/etc/hosts", "../outside.txt", "src/../keep.txt", "./keep.txt", "src/./a.txt"}) {
      INFO(path);
      CHECK(code(here.file(path)) == wire::status::invalid);
      CHECK(reason(here.file(path)) == "path_refused");
    }
    CHECK(reason(here.file(std::string(daemon::workspace_max_path_bytes + 1, 'a'))) == "path_refused");
    CHECK(reason(here.call(daemon::workspace_file_operation,
                           std::format(R"({{"run_id":"{}","path":"keep.txt\u0000x"}})", root))) == "path_refused");
  }
  SECTION("an ignored file and .git are not in the file set") {
    CHECK(code(here.file(".env")) == wire::status::not_found);
    CHECK(code(here.file(".git/config")) == wire::status::not_found);
    CHECK(code(here.file("absent.txt")) == wire::status::not_found);
  }
  SECTION("a symlink out of the worktree is refused") {
    CHECK(reason(here.file("out.txt")) == "outside_worktree");
  }
  SECTION("a symlink to an ignored file or into .git is refused") {
    CHECK(reason(here.file("env.txt")) == "target_refused");
    CHECK(reason(here.file("config.txt")) == "target_refused");
  }
  SECTION("a file over 1 MiB is refused with its size") {
    auto const refused = here.file("big.bin");
    CHECK(reason(refused) == "too_large");
    CHECK(refused.error().details_json_.contains(std::format(R"("size":{})", daemon::workspace_max_file_bytes + 1)));
  }
}

TEST_CASE("at a spec version, each file answers from the store, from git, as a diff, or not at all", "[daemon][workspace]") {
  bench      here;
  auto const base = trimmed(here.git("rev-parse HEAD"));
  // A change committed at head, and one left uncommitted, then the snapshot and the version after it.
  write_file(here.worktree() / "src/a.txt", "second\n");
  here.git("commit -q -am change");
  write_file(here.worktree() / "notes.txt", "notes changed\n");
  write_file(here.worktree() / "added.txt", "added\n");
  here.snapshot(base, "s1");
  std::this_thread::sleep_for(std::chrono::milliseconds{5});
  here.version(1, "Spec as read.\n");
  // The worktree moves on; the version's answers do not.
  write_file(here.worktree() / "keep.txt", "moved on\n");
  write_file(here.worktree() / "src/a.txt", "third\n");

  auto const at = std::string{R"({"revision":1})"};
  SECTION("the spec file is the stored text") {
    auto const read = parse(here.file("docs/spec.md", at));
    CHECK(text_at(read, "/state") == "exact");
    CHECK(text_at(read, "/source") == "spec_version");
    CHECK(text_at(read, "/text") == "Spec as read.\n");
  }
  SECTION("a file the snapshot does not list is the base commit's") {
    auto const read = parse(here.file("keep.txt", at));
    CHECK(text_at(read, "/state") == "exact");
    CHECK(text_at(read, "/source") == "git");
    CHECK(text_at(read, "/text") == "kept\n");
  }
  SECTION("a change committed at head is head's") {
    auto const read = parse(here.file("src/a.txt", at));
    CHECK(text_at(read, "/state") == "exact");
    CHECK(text_at(read, "/text") == "second\n");
  }
  SECTION("an uncommitted change is its hunk only") {
    auto const read = parse(here.file("notes.txt", at));
    CHECK(text_at(read, "/state") == "diff_only");
    CHECK(text_at(read, "/diff").contains("+notes changed"));
    CHECK_FALSE(read.at_key("text").has_value());
    CHECK(text_at(parse(here.file("added.txt", at)), "/state") == "diff_only");
  }
  SECTION("a file not in the tree at the version is not found") {
    CHECK(code(here.file("absent.txt", at)) == wire::status::not_found);
  }
  SECTION("the tree at the version is the base tree with the snapshot's files") {
    auto const tree = parse(here.call(daemon::workspace_tree_operation, std::format(R"({{"run_id":"{}","at":{}}})", root, at)));
    CHECK(text_at(tree, "/state") == "at_version");
    CHECK(text_at(tree, "/base_tree") == "git");
    CHECK(text_at(tree, "/snapshot/key") == "s1");
    CHECK(text_at(tree, "/at/spec_path") == "docs/spec.md");
    CHECK(paths(tree) == std::set<std::string>{".gitignore", "added.txt", "docs/spec.md", "keep.txt", "notes.txt", "src/a.txt"});
  }
  SECTION("an unrecorded revision is not found") {
    CHECK(code(here.file("keep.txt", R"({"revision":9})")) == wire::status::not_found);
    CHECK(code(here.file("keep.txt", R"({"revision":0})")) == wire::status::invalid);
  }
  SECTION("several conductors need one named") {
    here.version(1, "Another conductor's.\n", "run-other");
    CHECK(reason(here.file("keep.txt", at)) == "conductor_required");
    auto const named = parse(here.file("docs/spec.md", std::format(R"({{"revision":1,"conductor_run_id":"{}"}})", root)));
    CHECK(text_at(named, "/text") == "Spec as read.\n");
  }
  SECTION("a worktree that is gone leaves only the spec file") {
    fs::remove_all(here.worktree());
    CHECK(text_at(parse(here.file("keep.txt", at)), "/state") == "not_recorded");
    CHECK(text_at(parse(here.file("docs/spec.md", at)), "/state") == "exact");
  }
}

TEST_CASE("a truncated snapshot records no file but the spec, and a version before any snapshot has none",
          "[daemon][workspace]") {
  bench      here;
  auto const base = trimmed(here.git("rev-parse HEAD"));
  here.version(1, "First.\n");
  std::this_thread::sleep_for(std::chrono::milliseconds{5});
  write_file(here.worktree() / "notes.txt", "notes changed\n");
  here.snapshot(base, "s1", true);
  std::this_thread::sleep_for(std::chrono::milliseconds{5});
  here.version(2, "Second.\n");

  SECTION("before any snapshot") {
    CHECK(text_at(parse(here.file("keep.txt", R"({"revision":1})")), "/state") == "no_snapshot");
    auto const tree =
        parse(here.call(daemon::workspace_tree_operation, std::format(R"({{"run_id":"{}","at":{{"revision":1}}}})", root)));
    CHECK(paths(tree) == std::set<std::string>{"docs/spec.md"});
    CHECK(tree.at_key("snapshot")->type() == json::value_type::null);
  }
  SECTION("after a truncated snapshot, with fewer than 256 files") {
    CHECK(text_at(parse(here.file("keep.txt", R"({"revision":2})")), "/state") == "not_recorded");
    CHECK(text_at(parse(here.file("notes.txt", R"({"revision":2})")), "/state") == "not_recorded");
    CHECK(text_at(parse(here.file("docs/spec.md", R"({"revision":2})")), "/text") == "Second.\n");
  }
}
