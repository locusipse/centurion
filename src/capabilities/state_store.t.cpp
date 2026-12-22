// Exercises Centurion's own store of worktree states against real git in a temporary repository: opening it, recording
// a worktree's state with its deletions and untracked files, setting a worktree to a state, and the guarantees the
// store exists for: the repository gains no ref and no object, the repository's configuration never runs, and the
// worktree's own index is untouched. No model is called.
#include <catch2/catch_test_macros.hpp>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

import std;
import centurion.engine.crypto;
import centurion.capabilities.git_sandbox;
import centurion.capabilities.state_store;

namespace {

namespace states = centurion::capabilities::state_store;

auto quoted(std::string const& text) -> std::string {
  auto out = std::string{"'"};
  for (auto const ch : text) {
    out += ch == '\'' ? std::string{"'\\''"} : std::string{ch};
  }
  return out + "'";
}

auto output(std::string const& command) -> std::string {
  auto text = std::string{};
  auto pipe = ::popen(command.c_str(), "r");
  REQUIRE(pipe != nullptr);
  char buffer[512];
  while (auto const count = std::fread(buffer, 1, sizeof buffer, pipe)) {
    text.append(buffer, count);
  }
  ::pclose(pipe);
  while (!text.empty() && text.back() == '\n') {
    text.pop_back();
  }
  return text;
}

/// Runs @p command, whose standard output it keeps with the trailing line ends cut, and reports its exit status.
auto run_command(std::string const& command) -> std::optional<states::git_result> {
  auto text = std::string{};
  auto pipe = ::popen((command + " 2>/dev/null").c_str(), "r");
  if (pipe == nullptr) {
    return std::nullopt;
  }
  char buffer[512];
  while (auto const count = std::fread(buffer, 1, sizeof buffer, pipe)) {
    text.append(buffer, count);
  }
  auto const status = ::pclose(pipe);
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.pop_back();
  }
  return states::git_result{.exit_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1, .out_ = std::move(text)};
}

/// The git the store is given: the real one, with exactly the environment the store names.
auto real_git(std::vector<std::string> const& arguments, states::environment const& env, std::chrono::milliseconds,
              states::confinement const&) -> std::optional<states::git_result> {
  auto command = std::string{"env -i"};
  for (auto const& [name, value] : env) {
    command += " " + quoted(name + "=" + value);
  }
  command += " /usr/bin/git";
  for (auto const& argument : arguments) {
    command += " " + quoted(argument);
  }
  return run_command(command);
}

auto write(std::filesystem::path const& path, std::string_view text) -> void {
  std::filesystem::create_directories(path.parent_path());
  auto out = std::ofstream{path};
  out << text;
}

auto slurp(std::filesystem::path const& path) -> std::string {
  auto file = std::ifstream{path, std::ios::binary};
  return {std::istreambuf_iterator<char>{file}, {}};
}

/// A repository with a worktree, and the directory the stores go in.
class fixture {
  std::filesystem::path _root;

public:
  std::filesystem::path repository_;
  std::filesystem::path worktree_;
  std::filesystem::path states_;
  std::string           head_;

  fixture() {
    auto error  = std::error_code{};
    _root       = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                  ("centurion-state-store-" + centurion::engine::crypto::random_hex_token());
    repository_ = _root / "repo";
    worktree_   = _root / "work";
    states_     = _root / "states";
    REQUIRE(std::filesystem::create_directories(repository_));
    write(repository_ / "keep.txt", "keep\n");
    write(repository_ / "edit.txt", "before\n");
    write(repository_ / "gone.txt", "gone\n");
    write(repository_ / ".gitignore", "ignored.log\n");
    auto const at = quoted(repository_.string());
    REQUIRE(std::system(("git init -q -b main " + at + " && git -C " + at + " add -A && git -C " + at +
                         " -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init")
                            .c_str()) == 0);
    REQUIRE(std::system(("git -C " + at + " worktree add -q --detach " + quoted(worktree_.string())).c_str()) == 0);
    head_ = output("git -C " + at + " rev-parse HEAD");
  }
  ~fixture() {
    auto error = std::error_code{};
    std::filesystem::remove_all(_root, error);
  }
  fixture(fixture const&)                    = delete;
  auto operator=(fixture const&) -> fixture& = delete;

  auto root() const -> std::filesystem::path const& {
    return _root;
  }

  auto open(std::string const& id = "root-1") const -> std::optional<states::store> {
    return states::open(real_git, {{"PATH", "/usr/bin:/bin"}, {"HOME", _root.string()}}, states_, id,
                        repository_ / ".git" / "objects");
  }

  /// Git in the repository: its refs and the count of its objects.
  auto repository_state() const -> std::string {
    auto const at = quoted(repository_.string());
    return output("git -C " + at + " for-each-ref") + "\n" + output("git -C " + at + " count-objects -v");
  }

  auto in_store(states::store const& store, std::string const& words) const -> std::string {
    return output("GIT_CONFIG_GLOBAL=/dev/null git --git-dir=" + quoted(store.path().string()) + " " + words);
  }

  auto index() const -> std::filesystem::path {
    return root() / "private.index";
  }
};

} // namespace

TEST_CASE("a store is a private bare repository that borrows the repository's objects", "[host][state_store]") {
  auto const f     = fixture{};
  auto const store = f.open();
  REQUIRE(store);
  CHECK(store->path() == states::path_of(f.states_, "root-1"));
  CHECK(slurp(store->path() / "objects" / "info" / "alternates") == (f.repository_ / ".git" / "objects").string() + "\n");
  CHECK(f.in_store(*store, "rev-parse --is-bare-repository") == "true");
  CHECK_FALSE(std::filesystem::exists(store->path() / "hooks"));
  for (auto const& path : {f.states_, store->path()}) {
    CAPTURE(path);
    CHECK((std::filesystem::status(path).permissions() &
           (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) == std::filesystem::perms::none);
  }
  // The repository's commits are readable through the store.
  CHECK(f.in_store(*store, "cat-file -t " + f.head_) == "commit");
  // Opened again it is the same store; a store that borrows other objects is not this repository's.
  CHECK(f.open());
  CHECK_FALSE(states::open(real_git, {{"PATH", "/usr/bin:/bin"}}, f.states_, "root-1", f.root() / "other" / "objects"));
  CHECK_FALSE(states::open(real_git, {{"PATH", "/usr/bin:/bin"}}, f.states_, "root-2", "relative/objects"));
}

TEST_CASE("a recorded state holds tracked changes, deletions and untracked files, and nothing the worktree ignores",
          "[host][state_store]") {
  auto const f      = fixture{};
  auto const store  = f.open();
  auto const before = f.repository_state();
  REQUIRE(store);

  SECTION("a worktree as it was cut is its parent itself") {
    CHECK(store->record(f.worktree_, f.index(), f.head_, f.head_) == f.head_);
  }

  SECTION("a changed worktree is a commit on its parent, the same one every time") {
    write(f.worktree_ / "edit.txt", "after\n");
    write(f.worktree_ / "new" / "added.txt", "added\n");
    write(f.worktree_ / "ignored.log", "noise\n");
    std::filesystem::remove(f.worktree_ / "gone.txt");
    auto const state = store->record(f.worktree_, f.index(), f.head_, f.head_);
    REQUIRE(state);
    CHECK(*state != f.head_);
    CHECK(f.in_store(*store, "rev-parse " + *state + "^") == f.head_);
    CHECK(f.in_store(*store, "show " + *state + ":edit.txt") == "after");
    CHECK(f.in_store(*store, "show " + *state + ":new/added.txt") == "added");
    CHECK(f.in_store(*store, "show " + *state + ":keep.txt") == "keep");
    CHECK(f.in_store(*store, "ls-tree -r --name-only " + *state).contains("gone.txt") == false);
    CHECK(f.in_store(*store, "ls-tree -r --name-only " + *state).contains("ignored.log") == false);
    CHECK(f.in_store(*store, "log -1 --format=%an%x20%ae%x20%ad --date=iso-strict " + *state) ==
          "Centurion centurion@localhost 2000-01-01T00:00:00Z");
    CHECK(store->record(f.worktree_, f.index(), f.head_, f.head_) == state);
    // A state follows an earlier state when the call says so, and equal to it is that state.
    CHECK(store->record(f.worktree_, f.index(), f.head_, *state) == state);
    write(f.worktree_ / "edit.txt", "later\n");
    auto const next = store->record(f.worktree_, f.index(), f.head_, *state);
    REQUIRE(next);
    CHECK(f.in_store(*store, "rev-parse " + *next + "^") == *state);
    // The index file is gone again, and a ref names the state.
    CHECK_FALSE(std::filesystem::exists(f.index()));
    CHECK(store->point("refs/centurion/calls/a", *state));
    CHECK(f.in_store(*store, "rev-parse refs/centurion/calls/a") == *state);
    CHECK_FALSE(store->point("refs/centurion/calls/b", "not-a-commit"));
    CHECK_FALSE(store->point("heads/x", *state));
  }

  SECTION("a worktree's own index is untouched") {
    auto const own = output("git -C " + quoted(f.worktree_.string()) + " rev-parse --git-dir");
    auto const idx = std::filesystem::path{own} / "index";
    auto const was = slurp(idx);
    write(f.worktree_ / "edit.txt", "after\n");
    REQUIRE(store->record(f.worktree_, f.index(), f.head_, f.head_));
    CHECK(slurp(idx) == was);
  }

  SECTION("a ref that is not a commit id or a parent that is not one is refused") {
    CHECK_FALSE(store->record(f.worktree_, f.index(), "HEAD", f.head_));
    CHECK_FALSE(store->record(f.worktree_, f.index(), f.head_, "HEAD"));
  }
  // Whatever the section recorded, the repository gained nothing.
  CHECK(f.repository_state() == before);
}

TEST_CASE("the repository's configuration never runs when a state is recorded or restored", "[host][state_store]") {
  auto const f      = fixture{};
  auto const marker = f.root() / "ran";
  write(f.repository_ / ".gitattributes", "* filter=mark\n");
  auto const at = quoted(f.repository_.string());
  REQUIRE(std::system(("git -C " + at + " add -A && git -C " + at +
                       " -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m attributes")
                          .c_str()) == 0);
  auto const head = output("git -C " + at + " rev-parse HEAD");
  REQUIRE(std::system(("git -C " + at + " worktree add -q --detach " + quoted((f.root() / "second").string())).c_str()) == 0);
  REQUIRE(std::system(("git -C " + at + " config filter.mark.clean " + quoted("sh -c 'touch " + marker.string() + "; cat'") +
                       " && git -C " + at + " config filter.mark.smudge " + quoted("sh -c 'touch " + marker.string() + "; cat'") +
                       " && git -C " + at + " config core.hooksPath " + quoted((f.root() / "hooks").string()))
                          .c_str()) == 0);
  auto const store = f.open();
  REQUIRE(store);
  write(f.root() / "second" / "edit.txt", "after\n");
  write(f.root() / "second" / "added.txt", "added\n");
  auto const state = store->record(f.root() / "second", f.index(), head, head);
  REQUIRE(state);
  CHECK(*state != head);
  CHECK_FALSE(std::filesystem::exists(marker));
  // Restoring writes the files the state names into a worktree cut at the same commit.
  auto const third = f.root() / "third";
  REQUIRE(std::system(("git -C " + at + " worktree add -q --detach " + quoted(third.string()) + " " + head).c_str()) == 0);
  // The checkout above ran the smudge filter, as the owner's own git would; what follows must not.
  std::filesystem::remove(marker);
  CHECK(store->restore(third, f.index(), head, *state));
  CHECK(slurp(third / "edit.txt") == "after\n");
  CHECK(slurp(third / "added.txt") == "added\n");
  CHECK_FALSE(std::filesystem::exists(marker));
}

TEST_CASE("a worktree is set to a recorded state, changes, deletions and new files included", "[host][state_store]") {
  auto const f     = fixture{};
  auto const store = f.open();
  REQUIRE(store);
  write(f.worktree_ / "edit.txt", "after\n");
  write(f.worktree_ / "dir" / "new.txt", "new\n");
  std::filesystem::remove(f.worktree_ / "gone.txt");
  auto const state = store->record(f.worktree_, f.index(), f.head_, f.head_);
  REQUIRE(state);

  auto const other = f.root() / "other";
  REQUIRE(std::system(
              ("git -C " + quoted(f.repository_.string()) + " worktree add -q --detach " + quoted(other.string())).c_str()) == 0);
  auto const own = std::filesystem::path{output("git -C " + quoted(other.string()) + " rev-parse --git-dir")} / "index";
  auto const was = slurp(own);
  CHECK(store->restore(other, f.index(), f.head_, f.head_));
  CHECK(store->restore(other, f.index(), f.head_, *state));
  CHECK(slurp(other / "edit.txt") == "after\n");
  CHECK(slurp(other / "dir" / "new.txt") == "new\n");
  CHECK_FALSE(std::filesystem::exists(other / "gone.txt"));
  CHECK(slurp(other / "keep.txt") == "keep\n");
  CHECK_FALSE(std::filesystem::exists(f.index()));
  CHECK(slurp(own) == was);
  // It shows as the same change from the commit it was cut at, and recording it again finds the same state.
  CHECK(output("git -C " + quoted(other.string()) + " status --porcelain --untracked-files=all") ==
        output("git -C " + quoted(f.worktree_.string()) + " status --porcelain --untracked-files=all"));
  CHECK(store->record(other, f.index(), f.head_, f.head_) == state);
}

TEST_CASE("a state is copied from another store with its history, and the repository's commits are told from the store's",
          "[host][state_store]") {
  auto const f      = fixture{};
  auto const first  = f.open("root-1");
  auto const second = f.open("root-2");
  REQUIRE(first);
  REQUIRE(second);
  write(f.worktree_ / "edit.txt", "after\n");
  auto const state = first->record(f.worktree_, f.index(), f.head_, f.head_);
  REQUIRE(state);
  REQUIRE(first->point("refs/centurion/states/a", *state));
  CHECK(first->resolve("refs/centurion/states/a") == state);
  CHECK_FALSE(first->resolve("refs/centurion/states/missing"));
  CHECK_FALSE(first->resolve("HEAD"));

  auto const repository = f.repository_state();
  CHECK_FALSE(second->resolve("refs/centurion/states/b"));
  CHECK(second->fetch(first->path(), "refs/centurion/states/a", "refs/centurion/states/b"));
  CHECK(second->resolve("refs/centurion/states/b") == state);
  CHECK(f.in_store(*second, "cat-file -p " + *state + ":edit.txt") == "after");
  // The other store is only read, and the repository gains nothing.
  CHECK(f.in_store(*first, "for-each-ref") == f.in_store(*first, "for-each-ref refs/centurion/states/a"));
  CHECK(f.repository_state() == repository);
  // The copy outlives its source.
  std::filesystem::remove_all(first->path());
  CHECK(f.in_store(*second, "fsck 2>&1 | grep -c -i 'error\\\\|missing' || true") == "0");
  CHECK(f.in_store(*second, "cat-file -t " + *state) == "commit");

  CHECK_FALSE(second->fetch(f.root() / "no-such-store", "refs/centurion/states/a", "refs/centurion/states/c"));
  CHECK_FALSE(second->fetch(first->path(), "heads/a", "refs/centurion/states/c"));
  CHECK_FALSE(second->fetch("relative", "refs/centurion/states/a", "refs/centurion/states/c"));

  // The repository holds its own commits; a state only a store holds is not the repository's.
  CHECK(second->repository_has(f.head_));
  CHECK_FALSE(second->repository_has(*state));
  CHECK_FALSE(second->repository_has(std::string(40, 'a')));
  CHECK_FALSE(second->repository_has("HEAD"));
}

namespace {

/// The real git, as `real_git` runs it, but through the confinement the store names: what the host runs.
auto confined_git(std::vector<std::string> const& arguments, states::environment const& env, std::chrono::milliseconds,
                  states::confinement const& allowed) -> std::optional<states::git_result> {
  auto argv = std::vector<std::string>{"/usr/bin/git"};
  argv.insert(argv.end(), arguments.begin(), arguments.end());
  auto const wrapped = centurion::capabilities::git_sandbox::command(std::move(argv), allowed);
  if (!wrapped) {
    return std::nullopt;
  }
  auto command = std::string{"env -i"};
  for (auto const& [name, value] : env) {
    command += " " + quoted(name + "=" + value);
  }
  for (auto const& argument : *wrapped) {
    command += " " + quoted(argument);
  }
  return run_command(command);
}

/// A runner that remembers the confinement of every command and runs the real git unconfined.
struct watching_git {
  std::vector<std::pair<std::vector<std::string>, states::confinement>> seen_;

  auto runner() {
    return [this](std::vector<std::string> const& arguments, states::environment const& env, std::chrono::milliseconds timeout,
                  states::confinement const& allowed) {
      seen_.emplace_back(arguments, allowed);
      return real_git(arguments, env, timeout, allowed);
    };
  }
};

auto holds(std::vector<std::filesystem::path> const& paths, std::filesystem::path const& wanted) -> bool {
  return std::ranges::find(paths, wanted) != paths.end();
}

} // namespace

TEST_CASE("every git command of the store is given the confinement it needs and no more", "[host][state_store]") {
  auto const f       = fixture{};
  auto       watched = watching_git{};
  auto const store = states::open(watched.runner(), {{"PATH", "/usr/bin:/bin"}, {"HOME", f.root().string()}}, f.states_, "root-1",
                                  f.repository_ / ".git" / "objects");
  REQUIRE(store);
  write(f.worktree_ / "edit.txt", "after\n");
  auto const state = store->record(f.worktree_, f.index(), f.head_, f.head_);
  REQUIRE(state);
  REQUIRE(store->point("refs/centurion/calls/a", *state));
  auto const other = f.root() / "other";
  REQUIRE(std::system(
              ("git -C " + quoted(f.repository_.string()) + " worktree add -q --detach " + quoted(other.string())).c_str()) == 0);
  auto const before_restore = watched.seen_.size();
  REQUIRE(store->restore(other, f.index(), f.head_, *state));

  auto const objects = f.repository_ / ".git" / "objects";
  auto       adds    = 0;
  auto       merges  = 0;
  REQUIRE_FALSE(watched.seen_.empty());
  for (auto at = std::size_t{}; at < watched.seen_.size(); ++at) {
    auto const& [arguments, allowed] = watched.seen_[at];
    auto const restoring             = at >= before_restore;
    auto const text = std::ranges::fold_left(arguments, std::string{},
                                             [](std::string sum, std::string const& word) { return sum + " " + word; });
    CAPTURE(text);
    // The store is written by every command that writes anything; nothing else is, but the index and, for the merge that
    // rewrites the other worktree, that worktree.
    CHECK(allowed.write_.size() >= 1);
    CHECK(allowed.files_.size() <= 1);
    if (restoring) {
      // Setting a worktree to a state writes that worktree, the index and the store's temporary files, never the store's
      // configuration: a link swapped in while it writes could otherwise name a filter the host runs later.
      CHECK(allowed.write_ == std::vector{store->path() / "tmp", other});
    } else {
      CHECK(allowed.write_.front() == store->path());
    }
    CHECK(std::ranges::none_of(allowed.write_, [&](auto const& path) { return path == f.repository_ || path == f.states_; }));
    if (text.contains(" add -A")) {
      ++adds;
      // Recording reads the worktree it records and the objects the store borrows, and writes the store and the index.
      CHECK(holds(allowed.read_, f.worktree_));
      CHECK(holds(allowed.read_, objects));
      CHECK(allowed.write_ == std::vector{store->path()});
      CHECK(allowed.files_ == std::vector{f.index()});
    }
    if (text.contains(" read-tree -m -u")) {
      ++merges;
      CHECK(holds(allowed.write_, other));
    }
  }
  CHECK(adds == 1);
  CHECK(merges == 1);
}

TEST_CASE("every git command of the store allows no transport and fetches no object from a promisor remote",
          "[host][state_store]") {
  auto const f     = fixture{};
  auto       calls = std::vector<std::pair<std::vector<std::string>, states::environment>>{};
  auto const git   = [&](std::vector<std::string> const& arguments, states::environment const& env,
                         std::chrono::milliseconds timeout, states::confinement const& allowed) {
    calls.emplace_back(arguments, env);
    return real_git(arguments, env, timeout, allowed);
  };
  auto const first  = f.open("root-1");
  auto const second = states::open(git, {{"PATH", "/usr/bin:/bin"}, {"HOME", f.root().string()}}, f.states_, "root-2",
                                   f.repository_ / ".git" / "objects");
  REQUIRE(first);
  REQUIRE(second);
  write(f.worktree_ / "edit.txt", "after\n");
  auto const state = second->record(f.worktree_, f.index(), f.head_, f.head_);
  REQUIRE(state);
  REQUIRE(second->point("refs/centurion/states/a", *state));
  REQUIRE(second->resolve("refs/centurion/states/a") == state);
  REQUIRE(first->record(f.worktree_, f.index(), f.head_, f.head_) == state);
  REQUIRE(first->point("refs/centurion/states/b", *state));
  REQUIRE(second->fetch(first->path(), "refs/centurion/states/b", "refs/centurion/states/c"));
  REQUIRE(second->repository_has(f.head_));
  auto const other = f.root() / "other";
  REQUIRE(std::system(
              ("git -C " + quoted(f.repository_.string()) + " worktree add -q --detach " + quoted(other.string())).c_str()) == 0);
  REQUIRE(second->restore(other, f.index(), f.head_, *state));

  REQUIRE(calls.size() >= 6);
  for (auto const& [arguments, env] : calls) {
    auto const text = std::ranges::fold_left(arguments, std::string{},
                                             [](std::string sum, std::string const& word) { return sum + " " + word; });
    CAPTURE(text);
    auto const pair = std::ranges::adjacent_find(
        arguments, [](auto const& a, auto const& b) { return a == "-c" && b == "protocol.allow=never"; });
    CHECK(pair != arguments.end());
    CHECK(std::ranges::find(env, std::pair<std::string, std::string>{"GIT_NO_LAZY_FETCH", "1"}) != env.end());
  }
}

TEST_CASE("the store's lookups and copies are confined to the store, the objects it borrows and the store it copies from",
          "[host][state_store]") {
  auto const f       = fixture{};
  auto       watched = watching_git{};
  auto const first   = f.open("root-1");
  auto const second  = states::open(watched.runner(), {{"PATH", "/usr/bin:/bin"}, {"HOME", f.root().string()}}, f.states_,
                                    "root-2", f.repository_ / ".git" / "objects");
  REQUIRE(first);
  REQUIRE(second);
  write(f.worktree_ / "edit.txt", "after\n");
  auto const state = first->record(f.worktree_, f.index(), f.head_, f.head_);
  REQUIRE(state);
  REQUIRE(first->point("refs/centurion/states/a", *state));
  watched.seen_.clear();

  REQUIRE(second->fetch(first->path(), "refs/centurion/states/a", "refs/centurion/states/b"));
  REQUIRE(second->resolve("refs/centurion/states/b") == state);
  REQUIRE(second->repository_has(f.head_));

  auto const objects = f.repository_ / ".git" / "objects";
  auto       fetches = 0;
  REQUIRE(watched.seen_.size() >= 3);
  for (auto const& [arguments, allowed] : watched.seen_) {
    auto const text = std::ranges::fold_left(arguments, std::string{},
                                             [](std::string sum, std::string const& word) { return sum + " " + word; });
    CAPTURE(text);
    // Nothing but the second store is written, no worktree is read, and the repository's own objects are read, never written.
    CHECK(allowed.write_ == std::vector{second->path()});
    CHECK(allowed.files_.empty());
    CHECK(holds(allowed.read_, objects));
    CHECK_FALSE(holds(allowed.read_, f.worktree_));
    CHECK_FALSE(holds(allowed.write_, objects));
    if (text.contains(" fetch ")) {
      ++fetches;
      CHECK(holds(allowed.read_, first->path()));
    } else {
      CHECK_FALSE(holds(allowed.read_, first->path()));
    }
  }
  CHECK(fetches == 1);
}

#ifdef __APPLE__
TEST_CASE("a state is looked up, copied and checked against the repository under the confinement the host runs git in",
          "[host][state_store][confinement]") {
  auto const f      = fixture{};
  auto const first  = states::open(confined_git, {{"PATH", "/usr/bin:/bin"}, {"HOME", f.root().string()}}, f.states_, "root-1",
                                   f.repository_ / ".git" / "objects");
  auto const second = states::open(confined_git, {{"PATH", "/usr/bin:/bin"}, {"HOME", f.root().string()}}, f.states_, "root-2",
                                   f.repository_ / ".git" / "objects");
  REQUIRE(first);
  REQUIRE(second);
  write(f.worktree_ / "edit.txt", "after\n");
  auto const state = first->record(f.worktree_, f.index(), f.head_, f.head_);
  REQUIRE(state);
  REQUIRE(first->point("refs/centurion/states/a", *state));
  CHECK(first->resolve("refs/centurion/states/a") == state);
  CHECK_FALSE(first->resolve("refs/centurion/states/missing"));

  CHECK(second->fetch(first->path(), "refs/centurion/states/a", "refs/centurion/states/b"));
  CHECK(second->resolve("refs/centurion/states/b") == state);
  CHECK(f.in_store(*second, "cat-file -p " + *state + ":edit.txt") == "after");
  CHECK_FALSE(second->fetch(f.root() / "no-such-store", "refs/centurion/states/a", "refs/centurion/states/c"));
  CHECK(second->repository_has(f.head_));
  CHECK_FALSE(second->repository_has(*state));
}
#endif

#ifdef __APPLE__
TEST_CASE("a worktree that is being swapped between a file and a link to a secret never gives its secret to the store",
          "[host][state_store][confinement]") {
  auto const f      = fixture{};
  auto const secret = f.root() / "outside" / "secret.txt";
  auto const spare  = f.root() / "spare";
  auto const stop   = f.root() / "stop";
  write(secret, std::string(80, 's') + "\nTHE-SECRET-OF-ANOTHER-RUN\n");
  std::filesystem::create_directories(spare);
  auto const store = states::open(confined_git, {{"PATH", "/usr/bin:/bin"}, {"HOME", f.root().string()}}, f.states_, "root-1",
                                  f.repository_ / ".git" / "objects");
  REQUIRE(store);

  // Two writers swap their files as fast as they can while the host records the worktree again and again.
  auto pids = std::vector<pid_t>{};
  for (auto writer = 0; writer < 2; ++writer) {
    auto const command = std::string{"python3 "} + CENTURION_LINK_SWAPPER + " " + quoted(f.worktree_.string()) + " " +
                         quoted(secret.string()) + " 200 " + quoted(stop.string()) + " 120 " + quoted(spare.string()) +
                         " >/dev/null 2>&1 & echo $!";
    pids.push_back(static_cast<pid_t>(std::stol(output(command))));
  }
  auto const blob  = output("git hash-object " + quoted(secret.string()));
  auto       kept  = 0;
  auto       lost  = 0;
  auto const until = std::chrono::steady_clock::now() + std::chrono::seconds{15};
  for (auto round = 0; round < 60 && std::chrono::steady_clock::now() < until; ++round) {
    auto const state = store->record(f.worktree_, f.index(), f.head_, f.head_);
    if (!state) {
      // A read of the secret is refused, so the record fails rather than keeps the file.
      ++lost;
      continue;
    }
    ++kept;
    CHECK(f.in_store(*store, "ls-tree -r " + *state).contains(blob) == false);
  }
  write(stop, "");
  for (auto const pid : pids) {
    for (auto wait = 0; wait < 100 && ::kill(pid, 0) == 0; ++wait) {
      std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    ::kill(pid, SIGKILL);
  }
  INFO("recorded " << kept << " states, " << lost << " refused");
  // No object of the store holds the secret's bytes.
  CHECK(output("git --git-dir=" + quoted(store->path().string()) + " cat-file --batch-all-objects --batch | grep -a -c " +
               "THE-SECRET-OF-ANOTHER-RUN; true") == "0");
  CHECK(kept + lost > 0);
}
#endif

namespace {

/// Two worktrees of the fixture's repository, each with a state recorded in @p store: `ours` as the first edits `edit.txt`,
/// `theirs` as the second edits it and adds a file. Both states follow the repository's HEAD, which is their merge base.
struct divergence {
  std::string ours_;
  std::string theirs_;
};

auto diverge(fixture const& f, states::store const& store, std::string_view ours_edit, std::string_view theirs_edit,
             std::string_view theirs_extra = "added\n") -> divergence {
  auto const other = f.root() / "other";
  REQUIRE(std::system(
              ("git -C " + quoted(f.repository_.string()) + " worktree add -q --detach " + quoted(other.string())).c_str()) == 0);
  write(f.worktree_ / "edit.txt", ours_edit);
  write(other / "edit.txt", theirs_edit);
  write(other / "added.txt", theirs_extra);
  auto const ours   = store.record(f.worktree_, f.index(), f.head_, f.head_);
  auto const theirs = store.record(other, f.index(), f.head_, f.head_);
  REQUIRE(ours);
  REQUIRE(theirs);
  return {*ours, *theirs};
}

} // namespace

TEST_CASE("a clean merge of two states writes its tree to the store and nothing to the repository",
          "[host][state_store][merge]") {
  auto const f     = fixture{};
  auto const store = f.open();
  REQUIRE(store);
  // Ours edits `edit.txt`, theirs only adds a file: disjoint, so the merge is clean.
  auto const other = f.root() / "other";
  REQUIRE(std::system(
              ("git -C " + quoted(f.repository_.string()) + " worktree add -q --detach " + quoted(other.string())).c_str()) == 0);
  write(f.worktree_ / "edit.txt", "after\n");
  write(other / "added.txt", "added\n");
  auto const ours   = store->record(f.worktree_, f.index(), f.head_, f.head_);
  auto const theirs = store->record(other, f.index(), f.head_, f.head_);
  REQUIRE(ours);
  REQUIRE(theirs);
  auto const before = f.repository_state();

  auto const merged = store->merge(f.head_, *ours, *theirs);
  REQUIRE(merged);
  CHECK(merged->clean_);
  CHECK(merged->conflicts_.empty());
  CHECK(merged->tree_.size() == 40);
  CHECK(f.in_store(*store, "show " + merged->tree_ + ":edit.txt") == "after");
  CHECK(f.in_store(*store, "show " + merged->tree_ + ":added.txt") == "added");
  // The objects are in the store, and the repository's refs and object count are as they were.
  CHECK(f.repository_state() == before);
  CHECK(output("git -C " + quoted(f.repository_.string()) + " cat-file -e " + merged->tree_ + " 2>&1; echo $?").ends_with("1"));
  CHECK(f.in_store(*store, "for-each-ref") == "");

  // The commit of the merge has both states as parents, and is the same commit every time.
  auto const commit = store->commit(merged->tree_, {*ours, *theirs});
  REQUIRE(commit);
  CHECK(f.in_store(*store, "rev-parse " + *commit + "^1") == *ours);
  CHECK(f.in_store(*store, "rev-parse " + *commit + "^2") == *theirs);
  CHECK(f.in_store(*store, "log -1 --format=%an%x20%ae%x20%ad --date=iso-strict " + *commit) ==
        "Centurion centurion@localhost 2000-01-01T00:00:00Z");
  CHECK(store->commit(merged->tree_, {*ours, *theirs}) == commit);
  CHECK(store->commit(merged->tree_, {}) != commit);
  CHECK_FALSE(store->commit("HEAD", {*ours}));
  CHECK_FALSE(store->commit(merged->tree_, {"HEAD"}));
  CHECK(f.repository_state() == before);

  // What the merge needs to answer: the trees and parents of a state, and how many paths two states differ in.
  CHECK(store->tree_of(*commit) == merged->tree_);
  CHECK(store->parents_of(*commit) == std::optional{std::vector<std::string>{*ours, *theirs}});
  CHECK(store->parents_of(*ours) == std::optional{std::vector<std::string>{f.head_}});
  CHECK(store->changed(*ours, *commit) == std::optional<std::size_t>{1});
  CHECK(store->changed(*commit, *commit) == std::optional<std::size_t>{0});
  CHECK_FALSE(store->tree_of("HEAD"));
}

TEST_CASE("a conflicting merge reports the paths and writes no ref", "[host][state_store][merge]") {
  auto const f      = fixture{};
  auto const store  = f.open();
  auto const before = f.repository_state();
  REQUIRE(store);
  auto const two = diverge(f, *store, "ours\n", "theirs\n");

  auto const merged = store->merge(f.head_, two.ours_, two.theirs_);
  REQUIRE(merged);
  CHECK_FALSE(merged->clean_);
  CHECK(merged->conflicts_ == std::vector<std::string>{"edit.txt"});
  CHECK(f.in_store(*store, "for-each-ref") == "");
  CHECK(f.repository_state() == before);

  // Two conflicting paths are both named, and a path with a space is named as it is.
  write(f.worktree_ / "a b.txt", "ours\n");
  write(f.root() / "other" / "a b.txt", "theirs\n");
  auto const ours   = store->record(f.worktree_, f.index(), f.head_, f.head_);
  auto const theirs = store->record(f.root() / "other", f.index(), f.head_, f.head_);
  REQUIRE(ours);
  REQUIRE(theirs);
  auto const again = store->merge(f.head_, *ours, *theirs);
  REQUIRE(again);
  CHECK_FALSE(again->clean_);
  CHECK(again->conflicts_ == std::vector<std::string>{"a b.txt", "edit.txt"});
}

TEST_CASE("a merge driver named by the kept tree's attributes does not hide a conflict", "[host][state_store][merge]") {
  auto const f     = fixture{};
  auto const store = f.open();
  REQUIRE(store);
  // Theirs carries `.gitattributes` that asks for the union driver on `edit.txt`: with it the two edits would merge cleanly.
  auto const other = f.root() / "other";
  REQUIRE(std::system(
              ("git -C " + quoted(f.repository_.string()) + " worktree add -q --detach " + quoted(other.string())).c_str()) == 0);
  write(f.worktree_ / "edit.txt", "ours\n");
  write(other / "edit.txt", "theirs\n");
  write(other / ".gitattributes", "* merge=union\n");
  auto const ours   = store->record(f.worktree_, f.index(), f.head_, f.head_);
  auto const theirs = store->record(other, f.index(), f.head_, f.head_);
  REQUIRE(ours);
  REQUIRE(theirs);

  auto const merged = store->merge(f.head_, *ours, *theirs);
  REQUIRE(merged);
  CHECK_FALSE(merged->clean_);
  CHECK(merged->conflicts_ == std::vector<std::string>{"edit.txt"});

  // The same attributes in ours do not either.
  write(f.worktree_ / ".gitattributes", "* merge=union\n");
  auto const with_ours = store->record(f.worktree_, f.index(), f.head_, f.head_);
  REQUIRE(with_ours);
  auto const again = store->merge(f.head_, *with_ours, *theirs);
  REQUIRE(again);
  CHECK_FALSE(again->clean_);
}

TEST_CASE("a merge and a commit run confined to the store and the objects it borrows, reading no worktree",
          "[host][state_store][merge]") {
  auto const f       = fixture{};
  auto       watched = watching_git{};
  auto const store = states::open(watched.runner(), {{"PATH", "/usr/bin:/bin"}, {"HOME", f.root().string()}}, f.states_, "root-1",
                                  f.repository_ / ".git" / "objects");
  REQUIRE(store);
  auto const two = diverge(f, *store, "ours\n", "ours\n");
  watched.seen_.clear();

  auto const merged = store->merge(f.head_, two.ours_, two.theirs_);
  REQUIRE(merged);
  REQUIRE(merged->clean_);
  REQUIRE(store->commit(merged->tree_, {two.ours_, two.theirs_}));
  REQUIRE(store->tree_of(two.ours_));
  REQUIRE(store->parents_of(two.ours_));
  REQUIRE(store->changed(two.ours_, two.theirs_));

  auto const objects = f.repository_ / ".git" / "objects";
  auto       merges  = 0;
  auto       commits = 0;
  REQUIRE(watched.seen_.size() >= 5);
  for (auto const& [arguments, allowed] : watched.seen_) {
    auto const text = std::ranges::fold_left(arguments, std::string{},
                                             [](std::string sum, std::string const& word) { return sum + " " + word; });
    CAPTURE(text);
    // Nothing but the store is written, no index or file is named, no worktree is read, and the repository's objects are
    // read and never written.
    CHECK(allowed.write_ == std::vector{store->path()});
    CHECK(allowed.files_.empty());
    CHECK(holds(allowed.read_, objects));
    CHECK_FALSE(holds(allowed.read_, f.worktree_));
    CHECK_FALSE(holds(allowed.read_, f.root() / "other"));
    CHECK_FALSE(holds(allowed.write_, objects));
    if (text.contains(" merge-tree ")) {
      ++merges;
      // No attributes from the host or the repository: the empty tree's, and no file of the owner's.
      CHECK(text.contains("attr.tree=4b825dc642cb6eb9a060e54bf8d69288fbd48f0"));
      CHECK(text.contains("core.attributesFile=/dev/null"));
      CHECK(text.contains("protocol.allow=never"));
    }
    if (text.contains(" commit-tree ")) {
      ++commits;
    }
  }
  CHECK(merges == 1);
  CHECK(commits == 1);
}

TEST_CASE("a conflict is told from a git that failed by its exit status", "[host][state_store][merge]") {
  auto const f     = fixture{};
  auto const store = f.open();
  REQUIRE(store);
  auto const conflicting = diverge(f, *store, "ours\n", "theirs\n");
  // Exit 1 is a conflict, which is a result.
  CHECK(store->merge(f.head_, conflicting.ours_, conflicting.theirs_).has_value());
  // A commit the store does not have makes git exit 128, which is no result.
  CHECK_FALSE(store->merge(f.head_, conflicting.ours_, std::string(40, 'a')));
  CHECK_FALSE(store->merge(std::string(40, 'a'), conflicting.ours_, conflicting.theirs_));
  CHECK_FALSE(store->merge("HEAD", conflicting.ours_, conflicting.theirs_));

  // The runner's own report is what decides: a fake that exits 1 with no names is a conflict that names none, and one that
  // exits anything else is a failure.
  auto       exit_code = 1;
  auto const fake = [&](std::vector<std::string> const& arguments, states::environment const& env, std::chrono::milliseconds time,
                        states::confinement const& allowed) -> std::optional<states::git_result> {
    auto const text = std::ranges::fold_left(arguments, std::string{},
                                             [](std::string sum, std::string const& word) { return sum + " " + word; });
    if (text.contains(" merge-tree ")) {
      return states::git_result{.exit_ = exit_code, .out_ = std::string(40, 'b') + '\0'};
    }
    return real_git(arguments, env, time, allowed);
  };
  auto const faked = states::open(fake, {{"PATH", "/usr/bin:/bin"}, {"HOME", f.root().string()}}, f.states_, "root-2",
                                  f.repository_ / ".git" / "objects");
  REQUIRE(faked);
  auto const conflict = faked->merge(f.head_, f.head_, f.head_);
  REQUIRE(conflict);
  CHECK_FALSE(conflict->clean_);
  CHECK(conflict->conflicts_.empty());
  exit_code        = 0;
  auto const clean = faked->merge(f.head_, f.head_, f.head_);
  REQUIRE(clean);
  CHECK(clean->clean_);
  for (auto const other : {2, 128, 255, -1}) {
    exit_code = other;
    CHECK_FALSE(faked->merge(f.head_, f.head_, f.head_));
  }
}
