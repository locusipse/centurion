// The live workspace reads of `centuriond`, `centurion.workspace.tree` and `centurion.workspace.file`, over a real
// git worktree and a store on disk: the file set, confinement and its refusals, the size cap, the run's root, and a file at
// a spec version from the store's text, from git, as a diff only, not recorded, or with no snapshot. And the watch,
// `centurion.workspace.watch`, polled by hand: its tree, its changes, a touch that sends nothing, the worktree appearing
// and going, the shared poller and its interval, and its refusals.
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

/// A repository with a few files, a worktree of it for @p root under a worktrees root of its own (as the agent activity makes
/// one), a store, and the reach the operations see: `local` owns the root and its child, and no other run, and the root's
/// granted repository is the one the worktree is cut from.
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
    fs::create_directories(repository());
    write_file(repository() / "keep.txt", "kept\n");
    write_file(repository() / "src/a.txt", "first\n");
    write_file(repository() / "notes.txt", "notes\n");
    write_file(repository() / "docs/spec.md", "Spec on disk.\n");
    write_file(repository() / ".gitignore", ".env\n");
    in(repository(), "init -q -b main");
    in(repository(), "add -A");
    in(repository(), "commit -q -m base");
    fs::create_directories(worktrees());
    in(repository(), std::format("worktree add -q --detach '{}' HEAD", worktree().string()));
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
  [[nodiscard]] auto repository() const -> fs::path {
    return _dir / "repo";
  }
  [[nodiscard]] auto worktrees() const -> fs::path {
    return _dir / "worktrees";
  }
  [[nodiscard]] auto worktree() const -> fs::path {
    return worktrees() / root;
  }

  static auto in(fs::path const& where, std::string const& words) -> std::string {
    return shell(std::format("cd '{}' && git -c core.hooksPath=/dev/null -c commit.gpgsign=false -c user.name=t "
                             "-c user.email=t@example.com {}",
                             where.string(), words));
  }

  auto git(std::string const& words) const -> std::string {
    return in(worktree(), words);
  }

  [[nodiscard]] auto reach() const -> daemon::workspace_reach {
    auto reached            = daemon::workspace_reach{};
    reached.worktrees_root_ = worktrees();
    reached.repository_of_  = [repository = repository()](std::string_view run) -> std::optional<fs::path> {
      return run == root ? std::optional{repository} : std::nullopt;
    };
    reached.root_of_ = [](std::string_view run) -> std::expected<std::string, wire::failure> {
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

// A process of a call can rewrite the worktree's `.git` to name a directory it made, whose configuration makes git fetch a
// missing object by running a program it names. The reads find the worktree's repository from the root's granted
// repository, never through that file, so they list the worktree as it is and run nothing.
TEST_CASE("a worktree whose .git names a directory of its own is read from the granted repository", "[daemon][workspace]") {
  bench const here;
  auto const  marker = here.dir() / "lazy-fetch-ran";
  auto const  script = here.dir() / "uploadpack";
  write_file(script, "#!/bin/sh\ntouch '" + marker.string() + "'\nexit 1\n");
  fs::permissions(script, fs::perms::owner_all);
  auto const evil = here.worktree() / "evil";
  write_file(evil / "HEAD", "ref: refs/heads/main\n");
  fs::create_directories(evil / "objects");
  fs::create_directories(evil / "refs");
  write_file(evil / "config",
             "[core]\n\trepositoryformatversion = 1\n[extensions]\n\tpartialClone = origin\n[remote \"origin\"]\n"
             "\turl = file://" +
                 (here.repository() / ".git").string() + "\n\tpromisor = true\n\tuploadpack = " + script.string() + "\n");
  write_file(here.worktree() / ".git", "gitdir: " + evil.string() + "\n");

  auto const tree = parse(here.call(daemon::workspace_tree_operation, std::format(R"({{"run_id":"{}"}})", root)));
  CHECK(text_at(tree, "/state") == "live");
  CHECK(paths(tree).contains("keep.txt"));
  CHECK(text_at(parse(here.file("keep.txt")), "/text") == "kept\n");
  CHECK_FALSE(fs::exists(marker));
}

TEST_CASE("a root with no granted repository, or one that does not record its worktree, has no readable worktree",
          "[daemon][workspace]") {
  bench const here;
  auto        reach = here.reach();
  auto const  tree  = std::format(R"({{"run_id":"{}"}})", root);
  SECTION("no way to ask for the repository") {
    reach.repository_of_ = {};
    CHECK(text_at(parse(daemon::workspace_operation(reach, daemon::workspace_tree_operation, tree)), "/state") == "no_worktree");
  }
  SECTION("a root with no grant") {
    reach.repository_of_ = [](std::string_view) -> std::optional<fs::path> { return std::nullopt; };
    CHECK(text_at(parse(daemon::workspace_operation(reach, daemon::workspace_tree_operation, tree)), "/state") == "no_worktree");
    CHECK(code(daemon::workspace_operation(reach, daemon::workspace_file_operation,
                                           std::format(R"({{"run_id":"{}","path":"keep.txt"}})", root))) ==
          wire::status::not_found);
  }
  SECTION("a repository that has no record of the worktree") {
    auto const other = here.dir() / "other";
    fs::create_directories(other);
    bench::in(other, "init -q -b main");
    reach.repository_of_ = [other](std::string_view) -> std::optional<fs::path> { return other; };
    CHECK(text_at(parse(daemon::workspace_operation(reach, daemon::workspace_tree_operation, tree)), "/state") == "no_worktree");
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
  fs::create_symlink(".git", here.worktree() / "config.txt");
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

// ---------------------------------------------------------------------------
// the watch

namespace {

using namespace std::chrono_literals;

/// One watch of the bench's root, polled by hand; @p interval 0 lists the worktree at every poll.
class watching {
  daemon::workspace_watch_poll _poll;

public:
  explicit watching(bench const& here, std::chrono::milliseconds interval = 0ms, std::string_view run = root) {
    auto opened = daemon::open_workspace_watch(here.reach(), std::format(R"({{"run_id":"{}"}})", run), interval);
    INFO((opened ? std::string{} : opened.error().message_));
    REQUIRE(opened.has_value());
    _poll = std::move(*opened);
  }

  /// The events one poll sends, parsed.
  auto poll() -> std::vector<json::document> {
    auto events = _poll();
    REQUIRE(events.has_value());
    auto out = std::vector<json::document>{};
    for (auto const& event : *events) {
      auto parsed = json::document::parse(event);
      REQUIRE(parsed.has_value());
      out.push_back(std::move(*parsed));
    }
    return out;
  }

  auto release() -> void {
    _poll = {};
  }
};

/// `type path` for each event, in order.
auto changes_of(std::vector<json::document> const& events) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  for (auto const& event : events) {
    auto const type = text_at(event, "/type");
    out.push_back(type == "tree" ? type : std::format("{} {}", type, text_at(event, "/path")));
  }
  return out;
}

/// Moves a file's modification time by @p by, so a rewrite within one clock tick still moves it.
auto shift_mtime(fs::path const& path, std::chrono::seconds by) -> void {
  fs::last_write_time(path, fs::last_write_time(path) + by);
}

auto open_refusal(bench const& here, std::string const& args) -> std::expected<std::string, wire::failure> {
  auto opened = daemon::open_workspace_watch(here.reach(), args, 0ms);
  if (opened) {
    return std::string{"opened"};
  }
  return std::unexpected(std::move(opened.error()));
}

} // namespace

TEST_CASE("a watch sends the tree, then each file added, changed and removed, and nothing for a touch", "[daemon][watch]") {
  bench const here;
  watching    watch{here};

  auto const first = watch.poll();
  REQUIRE(first.size() == 1);
  CHECK(text_at(first[0], "/type") == "tree");
  CHECK(text_at(first[0], "/state") == "live");
  CHECK(paths(first[0]) == std::set<std::string>{".gitignore", "docs/spec.md", "keep.txt", "notes.txt", "src/a.txt"});
  CHECK_FALSE(*first[0].at_key("truncated")->get<bool>());
  CHECK(watch.poll().empty());

  SECTION("an added file, with its size and hash; an ignored one is never sent") {
    write_file(here.worktree() / "new.txt", "new\n");
    write_file(here.worktree() / ".env", "SECRET=1\n");
    auto const added = watch.poll();
    REQUIRE(changes_of(added) == std::vector<std::string>{"added new.txt"});
    CHECK(*added[0].at_key("size")->get<std::uint64_t>() == 4);
    CHECK(text_at(added[0], "/kind") == "file");
    CHECK_FALSE(*added[0].at_key("tracked")->get<bool>());
    // The SHA-256 of "new\n".
    CHECK(text_at(added[0], "/sha256") == "7aa7a5359173d05b63cfd682e3c38487f3cb4f7f1d60659fe59fab1505977d4c");
    CHECK(watch.poll().empty());
  }
  SECTION("a change of bytes is sent; the same bytes written again are not") {
    write_file(here.worktree() / "keep.txt", "KEPT\n");
    shift_mtime(here.worktree() / "keep.txt", 2s);
    CHECK(changes_of(watch.poll()) == std::vector<std::string>{"changed keep.txt"});
    write_file(here.worktree() / "keep.txt", "KEPT\n");
    shift_mtime(here.worktree() / "keep.txt", 4s);
    CHECK(watch.poll().empty());
  }
  SECTION("a removed untracked file is removed; a deleted tracked file changes to missing") {
    write_file(here.worktree() / "new.txt", "new\n");
    CHECK(changes_of(watch.poll()) == std::vector<std::string>{"added new.txt"});
    fs::remove(here.worktree() / "new.txt");
    fs::remove(here.worktree() / "notes.txt");
    auto const gone = watch.poll();
    REQUIRE(changes_of(gone) == std::vector<std::string>{"removed new.txt", "changed notes.txt"});
    CHECK(text_at(gone[1], "/kind") == "missing");
    CHECK(*gone[1].at_key("tracked")->get<bool>());
  }
  SECTION("more changes than one poll sends come as the tree again") {
    for (auto file = std::size_t{0}; file <= daemon::workspace_watch_batch; ++file) {
      write_file(here.worktree() / std::format("many/{:04}.txt", file), "x\n");
    }
    auto const again = watch.poll();
    REQUIRE(changes_of(again) == std::vector<std::string>{"tree"});
    CHECK(paths(again[0]).size() == 5 + daemon::workspace_watch_batch + 1);
    CHECK(watch.poll().empty());
  }
}

TEST_CASE("a watch of a root with no worktree says so, and sends the tree when one appears or goes", "[daemon][watch]") {
  bench const here;
  auto const  moved = here.dir() / "moved";
  fs::rename(here.worktree(), moved);
  watching watch{here};

  auto const none = watch.poll();
  REQUIRE(changes_of(none) == std::vector<std::string>{"tree"});
  CHECK(text_at(none[0], "/state") == "no_worktree");
  CHECK(paths(none[0]).empty());
  CHECK(watch.poll().empty());

  fs::rename(moved, here.worktree());
  auto const appeared = watch.poll();
  REQUIRE(changes_of(appeared) == std::vector<std::string>{"tree"});
  CHECK(text_at(appeared[0], "/state") == "live");
  CHECK(paths(appeared[0]).contains("keep.txt"));

  fs::rename(here.worktree(), moved);
  auto const went = watch.poll();
  REQUIRE(changes_of(went) == std::vector<std::string>{"tree"});
  CHECK(text_at(went[0], "/state") == "no_worktree");
  fs::rename(moved, here.worktree());
}

TEST_CASE("the watches of one root share one poller, which lists at most once an interval and goes with the last watch",
          "[daemon][watch]") {
  bench const here;
  auto const  before = daemon::workspace_pollers();
  {
    watching one{here, 1s};
    watching two{here, 1s, child};
    CHECK(daemon::workspace_pollers() == before + 1);
    CHECK(changes_of(one.poll()) == std::vector<std::string>{"tree"});
    CHECK(changes_of(two.poll()) == std::vector<std::string>{"tree"});

    // Within the interval nothing is listed again, so a new file is not seen yet.
    write_file(here.worktree() / "new.txt", "new\n");
    CHECK(one.poll().empty());
    std::this_thread::sleep_for(1100ms);
    CHECK(changes_of(one.poll()) == std::vector<std::string>{"added new.txt"});
    // The other watch is sent the same change from the shared listing.
    CHECK(changes_of(two.poll()) == std::vector<std::string>{"added new.txt"});

    one.release();
    CHECK(daemon::workspace_pollers() == before + 1);
    two.release();
  }
  CHECK(daemon::workspace_pollers() == before);
}

TEST_CASE("a watch is refused for a run the caller cannot see, and for args other than run_id", "[daemon][watch]") {
  bench const here;
  CHECK(code(open_refusal(here, std::format(R"({{"run_id":"{}"}})", stranger))) == wire::status::not_found);
  CHECK(code(open_refusal(here, std::format(R"({{"run_id":"{}","at":{{"revision":1}}}})", root))) == wire::status::invalid);
  CHECK(code(open_refusal(here, std::format(R"({{"run_id":"{}","path":"keep.txt"}})", root))) == wire::status::invalid);
  CHECK(code(open_refusal(here, "{}")) == wire::status::invalid);
  CHECK(open_refusal(here, std::format(R"({{"run_id":"{}"}})", child)).value_or("") == "opened");
}
