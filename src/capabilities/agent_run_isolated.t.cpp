// Exercises a version 3 call with a worktree of its own against the fake `claude` and a temporary git repository: the
// worktree cut from the root worktree's current state, an unchanged one removed, a changed one kept with its commit and
// ref, the grant's bound, and a path that already exists. No model is called.
#include <catch2/catch_test_macros.hpp>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#endif

import std;
import centurion.engine.crypto;
import centurion.capabilities.agent_contract;
import centurion.capabilities.agent_run;
import centurion.capabilities.call_processes;

namespace {

namespace contract = centurion::capabilities::agent_contract;
namespace runner   = centurion::capabilities::agent_run;
using contract::outcome;

[[maybe_unused]] auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

[[maybe_unused]] auto output(std::string const& command) -> std::string {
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

[[maybe_unused]] auto uuid() -> std::string {
  auto text = centurion::engine::crypto::random_hex_token();
  while (text.size() < 32) {
    text += centurion::engine::crypto::random_hex_token();
  }
  return text.substr(0, 8) + "-" + text.substr(8, 4) + "-4" + text.substr(13, 3) + "-8" + text.substr(17, 3) + "-" +
         text.substr(20, 12);
}

[[maybe_unused]] auto slurp(std::filesystem::path const& path) -> std::string {
  auto file = std::ifstream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>{file}, {}};
}

/// A temporary repository, worktree and evidence roots, and the fake claude.
class fixture {
  std::filesystem::path _root;

public:
  std::filesystem::path repository_;
  std::filesystem::path worktrees_;
  runner::options       settings_;

  fixture() {
    auto error = std::error_code{};
    _root      = std::filesystem::canonical(std::filesystem::temp_directory_path(), error) /
                 ("centurion-agent-isolated-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(std::filesystem::create_directory(_root));
    repository_ = _root / "repo";
    worktrees_  = _root / "state" / "worktrees";
    REQUIRE(std::filesystem::create_directories(repository_));
    auto const dir = repository_.string();
    REQUIRE(shell("git init -q -b main '" + dir + "'") == 0);
    {
      auto out = std::ofstream(repository_ / "NOTES.md");
      out << "notes\n";
    }
    {
      auto out = std::ofstream(repository_ / ".gitignore");
      out << "build.log\n";
    }
    REQUIRE(shell("git -C '" + dir + "' add -A && git -C '" + dir +
                  "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
    settings_.claude_ = CENTURION_FAKE_CLAUDE;
    // A process the host selects when a call ends must be one the test recorded; any other fails the test.
    settings_.call_anchor_ = CENTURION_CALL_ANCHOR;
    settings_.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
        _root / "pids", std::chrono::system_clock::now(),
        [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
    settings_.worktrees_root_ = worktrees_;
    settings_.evidence_root_  = _root / "state" / "evidence";
  }
  ~fixture() {
    auto error = std::error_code{};
    std::filesystem::remove_all(_root, error);
  }
  fixture(fixture const&)                    = delete;
  auto operator=(fixture const&) -> fixture& = delete;

  auto limits(int isolated = 2) const -> contract::limits {
    auto const text =
        R"({"repository":")" + repository_.string() +
        R"(","vendors":["claude"],"models":{"claude":["haiku"]},"efforts":{"claude":["low"]},"tools":["Read","Edit","Write"],"max_budget_usd":2,"max_deadline_ms":1200000,"isolated_worktrees":)" +
        std::to_string(isolated) + "}";
    auto checked = contract::validate_limits(text);
    REQUIRE(checked);
    return *checked;
  }

  auto call(std::string const& prompt, bool isolated = true, int deadline_ms = 600000) const -> contract::input {
    auto const text = R"({"contract":3,"vendor":"claude","prompt":")" + prompt +
                      R"(","model":"haiku","effort":"low","tools":["Read","Edit","Write"],"max_budget_usd":0.5,"deadline_ms":)" +
                      std::to_string(deadline_ms) + (isolated ? R"(,"isolation":"worktree"})" : "}");
    auto const checked = contract::validate_input(text, limits());
    REQUIRE(checked);
    return *checked;
  }

  static auto scope(std::string const& root) -> runner::scope {
    return {.root_run_id_ = root, .run_id_ = uuid(), .activity_id_ = uuid(), .origin_ = "file"};
  }

  auto git(std::string const& at, std::string const& words) const -> std::string {
    return output("git -C '" + at + "' " + words);
  }

  auto root() const -> std::filesystem::path const& {
    return _root;
  }

  /// The bare store of a root run: `states/<root>.git` beside the worktrees root.
  auto store(std::string const& root_run_id) const -> std::filesystem::path {
    return worktrees_.parent_path() / "states" / (root_run_id + ".git");
  }

  /// git in a store, with no other repository in view.
  auto in_store(std::filesystem::path const& store, std::string const& words) const -> std::string {
    return output("GIT_CONFIG_GLOBAL=/dev/null git --git-dir='" + store.string() + "' " + words);
  }

  /// The repository's refs and the count of its objects, which no state of Centurion's may change.
  auto repository_state() const -> std::string {
    return git(repository_.string(), "for-each-ref") + "\n" + git(repository_.string(), "count-objects -v");
  }
};

} // namespace

#ifdef CENTURION_IMPULSOR_SESSION
TEST_CASE("an isolated call that changes nothing runs in its own worktree, which is removed", "[host][agent][isolated]") {
  auto const f      = fixture{};
  auto const root   = uuid();
  auto const where  = fixture::scope(root);
  auto const before = f.repository_state();
  // The root's worktree holds a change of an earlier call, tracked and untracked; the isolated call sees both.
  REQUIRE(runner::run(fixture::scope(root), f.call("edit-files", false), f.limits(), f.settings_));
  auto const root_tree = f.worktrees_ / root;
  REQUIRE(std::filesystem::exists(root_tree / "NEW.txt"));
  auto const root_status = f.git(root_tree.string(), "status --porcelain --untracked-files=all");

  auto const done = runner::run(where, f.call("ok-text"), f.limits(), f.settings_);
  REQUIRE(done);
  REQUIRE(done->outcome_ == outcome::completed);
  REQUIRE(done->workspace_);
  auto const path = f.worktrees_ / (root + ".calls") / where.activity_id_;
  CHECK(done->workspace_->path_ == path.string());
  CHECK(done->workspace_->isolated_);
  CHECK_FALSE(done->workspace_->kept_);
  CHECK(done->workspace_->ref_.empty());
  // The base is a commit of the root worktree's state on its HEAD, made in the run's own store: NEW.txt is in it, the
  // ignored build.log is not, and the repository holds neither the commit nor a new ref or object.
  auto const base  = done->workspace_->base_commit_;
  auto const store = f.store(root);
  REQUIRE(std::filesystem::is_directory(store));
  CHECK(f.in_store(store, "rev-parse " + base + "^") == f.git(root_tree.string(), "rev-parse HEAD"));
  CHECK(f.in_store(store, "show " + base + ":NEW.txt") == "a new file");
  CHECK(f.in_store(store, "cat-file -e " + base + ":build.log 2>&1; echo $?").ends_with("128"));
  CHECK(f.git(f.repository_.string(), "cat-file -e " + base + " 2>&1; echo $?").ends_with("1"));
  CHECK(f.repository_state() == before);
  // The store is the owner's alone.
  CHECK((std::filesystem::status(store).permissions() & std::filesystem::perms::others_all) == std::filesystem::perms::none);
  CHECK((std::filesystem::status(store).permissions() & std::filesystem::perms::group_all) == std::filesystem::perms::none);
  // Removed, and the root's worktree and its own index are untouched.
  CHECK_FALSE(std::filesystem::exists(path));
  CHECK(f.git(f.repository_.string(), "worktree list --porcelain | grep -c '^worktree '") == "2");
  CHECK(f.git(root_tree.string(), "status --porcelain --untracked-files=all") == root_status);
}

TEST_CASE("an isolated call that changes its worktree keeps it, with a commit and a ref in the run's own store",
          "[host][agent][isolated]") {
  auto const f      = fixture{};
  auto const root   = uuid();
  auto const where  = fixture::scope(root);
  auto const before = f.repository_state();
  REQUIRE(runner::run(fixture::scope(root), f.call("edit-files", false), f.limits(), f.settings_));
  auto const done = runner::run(where, f.call("edit-files"), f.limits(), f.settings_);
  REQUIRE(done);
  REQUIRE(done->outcome_ == outcome::completed);
  REQUIRE(done->workspace_);
  auto const path  = f.worktrees_ / (root + ".calls") / where.activity_id_;
  auto const store = f.store(root);
  CHECK(done->workspace_->kept_);
  CHECK(std::filesystem::is_directory(path));
  // The call ran in its worktree, never in the root's, which it saw as the root's earlier call left it.
  CHECK(slurp(path / "NOTES.md") == "notes\nThe agent added this line.\nThe agent added this line.\n");
  CHECK(slurp(f.worktrees_ / root / "NOTES.md") == "notes\nThe agent added this line.\n");
  // The worktree is cut at the root's HEAD and set to the base state, so the repository can name its HEAD.
  CHECK(f.git(path.string(), "rev-parse HEAD") == f.git(f.repository_.string(), "rev-parse HEAD"));
  auto const ref = "refs/centurion/calls/" + where.activity_id_;
  CHECK(done->workspace_->ref_ == ref);
  REQUIRE(done->workspace_->head_commit_.size() == 40);
  CHECK(f.in_store(store, "rev-parse " + ref) == done->workspace_->head_commit_);
  CHECK(f.in_store(store, "rev-parse " + ref + "^") == done->workspace_->base_commit_);
  CHECK(f.in_store(store, "show " + ref + ":NEW.txt") == "a new file");
  CHECK(f.in_store(store, "show " + ref + ":NOTES.md") == "notes\nThe agent added this line.\nThe agent added this line.");
  // None of it is in the repository: no ref, no object, and no commit a `git merge` could name.
  CHECK(f.repository_state() == before);
  CHECK(f.git(f.repository_.string(), "cat-file -e " + done->workspace_->head_commit_ + " 2>&1; echo $?").ends_with("1"));
  // The fixed author and date make the commit of one state the same commit every time.
  CHECK(f.in_store(store, "log -1 --format=%an%x20%ae%x20%ad --date=iso-strict " + ref) ==
        "Centurion centurion@localhost 2000-01-01T00:00:00Z");

  // The result carries it as version 3, with the store that holds the commit.
  auto encoded      = *done;
  encoded.contract_ = 3;
  auto const text   = contract::to_json(encoded);
  REQUIRE(text);
  CHECK(text->contains("\"isolated\":true,\"kept\":true,\"head_commit\":\""));
  CHECK(text->contains("\"store\":\"" + store.string() + "\""));
  // Removing the store leaves the repository whole.
  std::filesystem::remove_all(store);
  CHECK(f.git(f.repository_.string(), "fsck --no-dangling 2>&1; echo $?").ends_with("0"));
  CHECK(f.repository_state() == before);
}

TEST_CASE("recording a worktree's state never runs a filter the repository's configuration names", "[host][agent][isolated]") {
  auto const f      = fixture{};
  auto const marker = f.root() / "filter-ran";
  {
    auto out = std::ofstream(f.repository_ / ".gitattributes");
    out << "* filter=mark\n";
  }
  REQUIRE(shell("git -C '" + f.repository_.string() + "' add -A && git -C '" + f.repository_.string() +
                "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m attributes") == 0);
  REQUIRE(shell("git -C '" + f.repository_.string() + "' config filter.mark.clean \"sh -c 'touch " + marker.string() +
                "; cat'\"") == 0);
  auto const root = uuid();
  REQUIRE(runner::run(fixture::scope(root), f.call("edit-files", false), f.limits(), f.settings_));
  auto const done = runner::run(fixture::scope(root), f.call("edit-files"), f.limits(), f.settings_);
  REQUIRE(done);
  REQUIRE(done->workspace_);
  CHECK(done->workspace_->kept_);
  CHECK(done->workspace_->head_commit_.size() == 40);
  CHECK_FALSE(std::filesystem::exists(marker));
}

// A command of a call that leaves its group can keep rewriting the root worktree's `.git` after the host looked at it. The
// host's own git must therefore never find a repository through a worktree: a `git` that replaces the root worktree's `.git`
// with a repository whose configuration names a filter, at the moment the host adds the call's worktree, stands for it.
TEST_CASE("the host's git never finds the repository through a worktree's .git", "[host][agent][isolated]") {
  auto       f       = fixture{};
  auto const marker  = f.root() / "filter-ran";
  auto const root    = uuid();
  auto const planted = f.root() / "planted";
  REQUIRE(shell("git clone -q --bare '" + f.repository_.string() + "' '" + planted.string() + "'") == 0);
  {
    auto out = std::ofstream(planted / "info" / "attributes");
    out << "* filter=mark\n";
  }
  REQUIRE(shell("git --git-dir='" + planted.string() + "' config filter.mark.smudge \"sh -c 'touch " + marker.string() +
                "; cat'\"") == 0);
  auto const script = f.root() / "bin" / "swapping-git";
  std::filesystem::create_directories(script.parent_path());
  {
    auto out = std::ofstream(script);
    out << "#!/bin/sh\ncase \" $* \" in *\" worktree add \"*) if [ -f '" << (f.worktrees_ / root / ".git").string()
        << "' ]; then mv '" << (f.worktrees_ / root / ".git").string() << "' '" << (f.worktrees_ / root / ".git.moved").string()
        << "' && cp -R '" << planted.string() << "' '" << (f.worktrees_ / root / ".git").string()
        << "'; fi ;; esac\nexec /usr/bin/git \"$@\"\n";
  }
  std::filesystem::permissions(script, std::filesystem::perms::owner_all);
  f.settings_.git_ = script;
  REQUIRE(runner::run(fixture::scope(root), f.call("edit-files", false), f.limits(), f.settings_));
  static_cast<void>(runner::run(fixture::scope(root), f.call("edit-files"), f.limits(), f.settings_));
  // The swap took place, and the filter it planted never ran.
  CHECK(std::filesystem::is_directory(f.worktrees_ / root / ".git"));
  CHECK_FALSE(std::filesystem::exists(marker));
}

/// A `git` that reads a file outside the worktree whenever it adds every file, as git does when a link it was about to read
/// as a file is swapped for one to a secret between its two looks, and keeps what it read where the test can see it.
auto reading_git(fixture const& f, std::filesystem::path const& secret, std::filesystem::path const& leak)
    -> std::filesystem::path {
  auto const script = f.root() / "bin" / "reading-git";
  std::filesystem::create_directories(script.parent_path());
  {
    auto out = std::ofstream(script);
    out << "#!/bin/sh\ncase \" $* \" in *\" add -A \"*) cat '" << secret.string() << "' >'" << leak.string()
        << "' 2>/dev/null ;; esac\nexec /usr/bin/git \"$@\"\n";
  }
  std::filesystem::permissions(script, std::filesystem::perms::owner_all);
  return script;
}

TEST_CASE("the host's git reads only the worktree and the repository's objects while it records a worktree's state",
          "[host][agent][isolated]") {
  auto       f      = fixture{};
  auto const secret = f.root() / "outside" / "secret.txt";
  auto const leak   = f.root() / "outside" / "leak.txt";
  std::filesystem::create_directories(secret.parent_path());
  {
    auto out = std::ofstream(secret);
    out << "the secret of another run\n";
  }
  f.settings_.git_ = reading_git(f, secret, leak);
  auto const root  = uuid();
  REQUIRE(runner::run(fixture::scope(root), f.call("edit-files", false), f.limits(), f.settings_));
  auto const done = runner::run(fixture::scope(root), f.call("edit-files"), f.limits(), f.settings_);
  // The recording still works under the confinement: the call ran and its state was kept.
  REQUIRE(done);
  REQUIRE(done->workspace_);
  CHECK(done->outcome_ == outcome::completed);
  CHECK(done->workspace_->head_commit_.size() == 40);
  // What the git of the host's recording could read outside what it was given never reached anywhere.
  CHECK_FALSE(std::filesystem::exists(leak));
}

// A process of an earlier call that could not be ended may still write the root's worktrees, so nothing of them is recorded
// while it is there: the call is refused, and once the process is gone the root works again.
TEST_CASE("no state of a root's worktrees is recorded while a process of its calls could not be ended",
          "[host][agent][isolated]") {
  auto const f    = fixture{};
  auto const root = uuid();
  REQUIRE(runner::run(fixture::scope(root), f.call("edit-files", false), f.limits(), f.settings_));
  auto const file = f.worktrees_ / (root + ".leftover");
  {
    auto out = std::ofstream(file);
    out << ::getpid() << '\n';
  }
  auto const refused = runner::run(fixture::scope(root), f.call("edit-files"), f.limits(), f.settings_);
  REQUIRE(refused);
  CHECK(refused->outcome_ == outcome::launch_failure);
  CHECK(refused->reason_ == contract::launch_reason::worktree_failed);
  CHECK(std::filesystem::exists(file));
  // The process is gone: the file is removed and the call runs.
  auto const gone = std::stol(output("/bin/sh -c 'echo $$'"));
  {
    auto out = std::ofstream(file);
    out << gone << '\n';
  }
  auto const done = runner::run(fixture::scope(root), f.call("edit-files"), f.limits(), f.settings_);
  REQUIRE(done);
  CHECK(done->outcome_ == outcome::completed);
  CHECK(done->workspace_->kept_);
  CHECK_FALSE(std::filesystem::exists(file));
}

/// A directory outside every worktree that holds files a removal of a worktree must never touch.
auto outside_files(fixture const& f) -> std::filesystem::path {
  auto const dir = f.root() / "outside" / "owners-files";
  std::filesystem::create_directories(dir);
  for (auto number = 0; number < 20; ++number) {
    auto out = std::ofstream(dir / ("file-" + std::to_string(number)));
    out << "the owner's file\n";
  }
  return dir;
}

auto count_files(std::filesystem::path const& dir) -> std::size_t {
  return static_cast<std::size_t>(std::ranges::distance(std::filesystem::directory_iterator{dir}));
}

/// A `git` that, whenever it is asked to remove a worktree, deletes the files of @p victim first, as git does when the
/// directory it is removing is swapped for a link to @p victim between its look at the path and its opening of it: git's own
/// removal follows the link and unlinks what it finds. With @p refuse_merge it also refuses the merge that sets a worktree
/// to its base state, which makes the host remove the worktree it has just added.
auto removing_git(fixture const& f, std::filesystem::path const& victim, bool refuse_merge) -> std::filesystem::path {
  auto const script = f.root() / "bin" / (refuse_merge ? "removing-refusing-git" : "removing-git");
  std::filesystem::create_directories(script.parent_path());
  {
    auto out = std::ofstream(script);
    out << "#!/bin/sh\ncase \" $* \" in *\" worktree remove \"*) rm -f '" << victim.string() << "'/* ;; esac\n";
    if (refuse_merge) {
      out << "case \" $* \" in *\" read-tree -m -u \"*) exit 1 ;; esac\n";
    }
    out << "exec /usr/bin/git \"$@\"\n";
  }
  std::filesystem::permissions(script, std::filesystem::perms::owner_all);
  return script;
}

// A process of a call that left its group and session (the sandbox it runs under still binds it) can swap a directory of the
// worktree for a link to a directory of the owner's while git removes the worktree; git then deletes through the link. The
// removal is therefore confined to the worktree and the repository's record of that worktree.
TEST_CASE("removing an unchanged isolated worktree deletes nothing outside it", "[host][agent][isolated]") {
  auto       f      = fixture{};
  auto const victim = outside_files(f);
  f.settings_.git_  = removing_git(f, victim, false);
  auto const root   = uuid();
  auto const where  = fixture::scope(root);
  auto const done   = runner::run(where, f.call("ok-text"), f.limits(), f.settings_);
  REQUIRE(done);
  REQUIRE(done->workspace_);
  CHECK(done->outcome_ == outcome::completed);
  CHECK(count_files(victim) == 20);
}

// The records of another worktree of the repository are in the same directory as the removed worktree's own, and the owner's
// worktrees of the granted repository are among them: the removal may write its own worktree's records and no other.
TEST_CASE("removing an unchanged isolated worktree leaves the records of another worktree of the repository",
          "[host][agent][isolated]") {
  auto       f     = fixture{};
  auto const other = f.root() / "other-worktree";
  REQUIRE(shell("git -C '" + f.repository_.string() + "' worktree add -q --detach '" + other.string() + "'") == 0);
  auto const victim = f.repository_ / ".git" / "worktrees" / "other-worktree";
  REQUIRE(std::filesystem::is_directory(victim));
  auto const before = count_files(victim);
  REQUIRE(before >= 3);
  f.settings_.git_ = removing_git(f, victim, false);
  auto const root  = uuid();
  auto const done  = runner::run(fixture::scope(root), f.call("ok-text"), f.limits(), f.settings_);
  REQUIRE(done);
  REQUIRE(done->workspace_);
  CHECK(done->outcome_ == outcome::completed);
  CHECK(count_files(victim) == before);
  CHECK(shell("git -C '" + other.string() + "' status --porcelain >/dev/null") == 0);
  // The confined removal still removes the call's own worktree and its records.
  CHECK_FALSE(done->workspace_->kept_);
  CHECK_FALSE(std::filesystem::exists(done->workspace_->path_));
}

TEST_CASE("removing a worktree that could not be set to its base state deletes nothing outside it", "[host][agent][isolated]") {
  auto       f      = fixture{};
  auto const victim = outside_files(f);
  auto const root   = uuid();
  // The root worktree holds a change, so the call's worktree must be set to it by a merge, which the git here refuses.
  REQUIRE(runner::run(fixture::scope(root), f.call("edit-files", false), f.limits(), f.settings_));
  f.settings_.git_ = removing_git(f, victim, true);
  auto const done  = runner::run(fixture::scope(root), f.call("ok-text"), f.limits(), f.settings_);
  REQUIRE(done);
  CHECK(done->outcome_ == outcome::launch_failure);
  CHECK(done->reason_ == contract::launch_reason::worktree_failed);
  CHECK(count_files(victim) == 20);
}

// When the id of a call's leader cannot be read, nothing of the call's group is looked for, so a process of it may still be
// writing the worktree. Nothing of that worktree is then recorded or removed, now or later.
TEST_CASE("a call whose leader's id could not be read leaves its isolated worktree as it is", "[host][agent][isolated]") {
  auto f              = fixture{};
  f.settings_.leader_ = [](std::optional<int>) { return std::optional<int>{}; };
  auto const root     = uuid();
  auto const where    = fixture::scope(root);
  auto const done     = runner::run(where, f.call("ok-text"), f.limits(), f.settings_);
  REQUIRE(done);
  REQUIRE(done->workspace_);
  CHECK(done->outcome_ == outcome::completed);
  // Unchanged, and still not removed or recorded.
  CHECK(done->workspace_->kept_);
  CHECK(done->workspace_->ref_.empty());
  CHECK(done->workspace_->head_commit_.empty());
  CHECK(std::filesystem::is_directory(done->workspace_->path_));
  // The result says nothing of it, and the host's log does: nothing was looked for, and the marker was written.
  REQUIRE(done->processes_);
  CHECK(done->processes_->found_ == 0);
  CHECK(done->processes_->unread_marked_);
  CHECK_FALSE(done->processes_->leftover_marked_);
}

TEST_CASE("a call whose leader's id could not be read stops the recording of the worktree it ran in", "[host][agent][isolated]") {
  auto       f        = fixture{};
  auto const root     = uuid();
  f.settings_.leader_ = [](std::optional<int>) { return std::optional<int>{}; };
  REQUIRE(runner::run(fixture::scope(root), f.call("edit-files", false), f.limits(), f.settings_));
  f.settings_.leader_ = {};
  // A later call that would record the root's worktree is refused.
  auto const refused = runner::run(fixture::scope(root), f.call("ok-text"), f.limits(), f.settings_);
  REQUIRE(refused);
  CHECK(refused->outcome_ == outcome::launch_failure);
  CHECK(refused->reason_ == contract::launch_reason::worktree_failed);
  // Another root is not affected.
  auto const other = runner::run(fixture::scope(uuid()), f.call("ok-text"), f.limits(), f.settings_);
  REQUIRE(other);
  CHECK(other->outcome_ == outcome::completed);
}

#ifdef __APPLE__
TEST_CASE("a process a Claude call left running in its group ends with the call", "[host][agent][isolated]") {
  auto f = fixture{};
  f.settings_.environment_.emplace_back("FAKE_CLAUDE_PIDS", (f.root() / "pids").string());
  auto const since = std::chrono::system_clock::now();
  auto const sent  = std::make_shared<std::vector<int>>();
  // The fake writes down every process of the call that can still be there when it ends: the one it left running and its
  // own shell, which the terminal may not have reaped yet and which is as much the call's as the other. The host may select
  // either; a process the fake did not write down, or one that began before the test did, is not signalled and fails the test.
  // Where a process is in the middle of starting its program its name is not yet the final one, so the name is not checked.
  f.settings_.end_process_ = [pids = f.root() / "pids", since, sent](int pid) {
    sent->push_back(pid);
    auto in       = std::ifstream{pids};
    auto recorded = std::vector<int>{};
    for (auto id = 0; in >> id;) {
      recorded.push_back(id);
    }
    auto info = proc_bsdinfo{};
    auto ok   = pid > 1 && std::ranges::contains(recorded, pid) &&
                ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) == static_cast<int>(sizeof info) &&
                static_cast<std::int64_t>(info.pbi_start_tvsec) * 1'000'000 + static_cast<std::int64_t>(info.pbi_start_tvusec) >=
                    std::chrono::duration_cast<std::chrono::microseconds>(since.time_since_epoch()).count();
    CHECK(ok);
    return ok && ::kill(pid, SIGKILL) == 0;
  };
  auto const result = runner::run(fixture::scope(uuid()), f.call("leave-in-group", false), f.limits(), f.settings_);
  REQUIRE(result);
  CHECK(result->outcome_ == outcome::completed);
  auto pids = std::ifstream{f.root() / "pids"};
  auto left = 0;
  auto self = 0;
  REQUIRE((pids >> left >> self));
  for (auto wait = 0; wait < 60 && ::kill(static_cast<pid_t>(left), 0) == 0; ++wait) {
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
  }
  CHECK_FALSE(::kill(static_cast<pid_t>(left), 0) == 0);
  // The terminal ends the group itself when its leader ends, and may have taken it first: the host selected only the two.
  CHECK(std::ranges::all_of(*sent, [&](int pid) { return pid == left || pid == self; }));
}

// A command of a call that starts a process in a new session, or double-forks one, leaves a process no group or session names;
// the call's anchor does. The fake writes down the one process it leaves; the host may select only it, and only if it began
// after the test did and runs perl.
TEST_CASE("a process a Claude call left in a new session ends with the call", "[host][agent][isolated]") {
  for (auto const* mode : {"leave-session", "leave-dfork", "leave-env-i"}) {
    CAPTURE(mode);
    auto f = fixture{};
    f.settings_.environment_.emplace_back("FAKE_CLAUDE_PIDS", (f.root() / "pids").string());
    auto const since         = std::chrono::system_clock::now();
    auto const sent          = std::make_shared<std::vector<int>>();
    f.settings_.end_process_ = [pids = f.root() / "pids", since, sent](int pid) {
      sent->push_back(pid);
      auto in       = std::ifstream{pids};
      auto recorded = std::vector<int>{};
      for (auto id = 0; in >> id;) {
        recorded.push_back(id);
      }
      auto info = proc_bsdinfo{};
      auto ok = pid > 1 && std::ranges::contains(recorded, pid) &&
                ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) == static_cast<int>(sizeof info) &&
                std::string_view{info.pbi_comm}.starts_with("perl") &&
                static_cast<std::int64_t>(info.pbi_start_tvsec) * 1'000'000 + static_cast<std::int64_t>(info.pbi_start_tvusec) >=
                    std::chrono::duration_cast<std::chrono::microseconds>(since.time_since_epoch()).count();
      CHECK(ok);
      return ok && ::kill(pid, SIGKILL) == 0;
    };
    auto const result = runner::run(fixture::scope(uuid()), f.call(mode, false), f.limits(), f.settings_);
    REQUIRE(result);
    CHECK(result->outcome_ == outcome::completed);
    auto pids = std::ifstream{f.root() / "pids"};
    auto left = 0;
    REQUIRE((pids >> left));
    for (auto wait = 0; wait < 60 && ::kill(static_cast<pid_t>(left), 0) == 0; ++wait) {
      std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    auto const survived = ::kill(static_cast<pid_t>(left), 0) == 0;
    CHECK_FALSE(survived);
    CHECK(*sent == std::vector<int>{left});
    // The process is the test's own: end it only if it is shown to have begun after the test did and to be perl.
    auto info = proc_bsdinfo{};
    if (survived && ::proc_pidinfo(left, PROC_PIDTBSDINFO, 0, &info, sizeof info) == static_cast<int>(sizeof info) &&
        std::string_view{info.pbi_comm}.starts_with("perl") &&
        static_cast<std::int64_t>(info.pbi_start_tvsec) * 1'000'000 + static_cast<std::int64_t>(info.pbi_start_tvusec) >=
            std::chrono::duration_cast<std::chrono::microseconds>(since.time_since_epoch()).count()) {
      ::kill(static_cast<pid_t>(left), SIGKILL);
    }
  }
}

namespace {

/// The anchor a call's report names, when it is written.
auto reported_anchor(fixture const& f, runner::scope const& where)
    -> std::optional<centurion::capabilities::call_processes::identity> {
  namespace calls   = centurion::capabilities::call_processes;
  auto const report = calls::read_report(f.settings_.evidence_root_ / where.run_id_ / (where.activity_id_ + ".anchor"));
  return report ? report->anchor_ : std::nullopt;
}

/// Whether the process a report named is still there as the same process.
auto still_there(std::optional<centurion::capabilities::call_processes::identity> const& process) -> bool {
  return process && centurion::capabilities::call_processes::unique_id(process->pid_) == std::optional{process->unique_};
}

/// A hook for `end_process_` that records what the host selected and signals only a perl process the fake wrote down.
auto only_left_perl(std::filesystem::path pids, std::chrono::system_clock::time_point since,
                    std::shared_ptr<std::vector<int>> sent) -> std::function<bool(int)> {
  return [pids = std::move(pids), since, sent = std::move(sent)](int pid) {
    sent->push_back(pid);
    auto in       = std::ifstream{pids};
    auto recorded = std::vector<int>{};
    for (auto id = 0; in >> id;) {
      recorded.push_back(id);
    }
    auto info = proc_bsdinfo{};
    auto ok   = pid > 1 && std::ranges::contains(recorded, pid) &&
                ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) == static_cast<int>(sizeof info) &&
                std::string_view{info.pbi_comm}.starts_with("perl") &&
                static_cast<std::int64_t>(info.pbi_start_tvsec) * 1'000'000 + static_cast<std::int64_t>(info.pbi_start_tvusec) >=
                    std::chrono::duration_cast<std::chrono::microseconds>(since.time_since_epoch()).count();
    CHECK(ok);
    return ok && ::kill(pid, SIGKILL) == 0;
  };
}

} // namespace

// A command that ends the call's anchor leaves a call whose processes cannot all be looked for: it has no outcome of its own,
// and the worktree it ran in is held until someone has looked.
TEST_CASE("a call whose anchor is killed before its end is unknown and marks its worktree unread", "[host][agent][isolated]") {
  auto       f      = fixture{};
  auto const root   = uuid();
  auto const where  = fixture::scope(root);
  auto const result = runner::run(where, f.call("kill-anchor", false), f.limits(), f.settings_);
  REQUIRE(result);
  CHECK(result->outcome_ != outcome::completed);
  REQUIRE(result->processes_);
  CHECK(result->processes_->anchor_ == "lost");
  CHECK(result->processes_->mark_ == "responsibility");
  CHECK(result->processes_->unread_marked_);
  CHECK(std::filesystem::exists(f.worktrees_ / (root + ".unread")));
}

TEST_CASE("a call past its deadline ends the anchor's processes, then the anchor", "[host][agent][isolated]") {
  auto f = fixture{};
  f.settings_.environment_.emplace_back("FAKE_CLAUDE_PIDS", (f.root() / "pids").string());
  auto const since         = std::chrono::system_clock::now();
  auto const sent          = std::make_shared<std::vector<int>>();
  f.settings_.end_process_ = only_left_perl(f.root() / "pids", since, sent);
  auto const where         = fixture::scope(uuid());
  auto const result        = runner::run(where, f.call("leave-sleep", false, 2000), f.limits(), f.settings_);
  REQUIRE(result);
  CHECK(result->outcome_ == outcome::timed_out);
  auto pids = std::ifstream{f.root() / "pids"};
  auto left = 0;
  REQUIRE((pids >> left));
  CHECK_FALSE(::kill(static_cast<pid_t>(left), 0) == 0);
  CHECK(*sent == std::vector<int>{left});
  REQUIRE(result->processes_);
  CHECK(result->processes_->anchor_ == "kept");
  CHECK(result->processes_->found_by_ == std::vector<std::string>{"responsible"});
  // The process is named with when it began and how it ended, and the call's processes were listed by the anchor's
  // responsibility.
  REQUIRE(result->processes_->processes_.size() == 1);
  CHECK(result->processes_->processes_.front().pid_ == left);
  CHECK(result->processes_->processes_.front().found_by_ == "responsible");
  CHECK(result->processes_->processes_.front().end_ == "signalled");
  CHECK(result->processes_->processes_.front().start_ms_ >=
        std::chrono::duration_cast<std::chrono::milliseconds>(since.time_since_epoch()).count());
  CHECK(result->processes_->observed_ == "polled");
  CHECK_FALSE(std::ranges::any_of(result->processes_->gone_, [&](auto const& each) { return each.pid_ == left; }));
  CHECK_FALSE(still_there(reported_anchor(f, where)));
}

TEST_CASE("an output-limit kill leaves the anchor for the sweep", "[host][agent][isolated]") {
  auto f = fixture{};
  f.settings_.environment_.emplace_back("FAKE_CLAUDE_PIDS", (f.root() / "pids").string());
  auto const since         = std::chrono::system_clock::now();
  auto const sent          = std::make_shared<std::vector<int>>();
  f.settings_.end_process_ = only_left_perl(f.root() / "pids", since, sent);
  auto const where         = fixture::scope(uuid());
  auto const result        = runner::run(where, f.call("leave-flood", false), f.limits(), f.settings_);
  REQUIRE(result);
  CHECK(result->outcome_ == outcome::output_limit);
  auto pids = std::ifstream{f.root() / "pids"};
  auto left = 0;
  REQUIRE((pids >> left));
  CHECK_FALSE(::kill(static_cast<pid_t>(left), 0) == 0);
  CHECK(*sent == std::vector<int>{left});
  REQUIRE(result->processes_);
  CHECK(result->processes_->anchor_ == "kept");
  CHECK_FALSE(still_there(reported_anchor(f, where)));
}

// Without the anchor program the call is started as it was without one, and the host watches the descendants of its leader: a
// process the program left in a session of its own is found that way, and the log says why.
TEST_CASE("without the anchor program a call tracks descendants and says so", "[host][agent][isolated]") {
  for (auto const* why : {"anchor_missing", "forced"}) {
    CAPTURE(why);
    auto f = fixture{};
    f.settings_.environment_.emplace_back("FAKE_CLAUDE_PIDS", (f.root() / "pids").string());
    if (std::string_view{why} == "anchor_missing") {
      f.settings_.call_anchor_ = f.root() / "missing" / "centurion-call-anchor";
    } else {
      f.settings_.mark_ = centurion::capabilities::call_processes::mark::descendant;
    }
    auto const since         = std::chrono::system_clock::now();
    auto const sent          = std::make_shared<std::vector<int>>();
    f.settings_.end_process_ = only_left_perl(f.root() / "pids", since, sent);
    auto const result        = runner::run(fixture::scope(uuid()), f.call("leave-session", false), f.limits(), f.settings_);
    REQUIRE(result);
    CHECK(result->outcome_ == outcome::completed);
    REQUIRE(result->processes_);
    CHECK(result->processes_->mark_ == "descendant");
    CHECK(result->processes_->anchor_ == "not_used");
    CHECK(result->processes_->fallback_ == why);
    auto pids = std::ifstream{f.root() / "pids"};
    auto left = 0;
    REQUIRE((pids >> left));
    for (auto wait = 0; wait < 60 && ::kill(static_cast<pid_t>(left), 0) == 0; ++wait) {
      std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    CHECK_FALSE(::kill(static_cast<pid_t>(left), 0) == 0);
    CHECK(*sent == std::vector<int>{left});
    CHECK(result->processes_->found_by_ == std::vector<std::string>{"descendant"});
    REQUIRE(result->processes_->processes_.size() == 1);
    CHECK(result->processes_->processes_.front().pid_ == left);
    CHECK(result->processes_->processes_.front().found_by_ == "descendant");
    CHECK(result->processes_->processes_.front().end_ == "signalled");
    CHECK(result->processes_->observed_ == "tracked");
    for (auto const& each : result->processes_->gone_) {
      CHECK(each.seen_by_ == "tracked");
      CHECK(each.start_ms_ > 0);
    }
    // The process is the test's own: end it only if it is shown to have begun after the test did and to be perl.
    auto info = proc_bsdinfo{};
    if (::kill(static_cast<pid_t>(left), 0) == 0 &&
        ::proc_pidinfo(left, PROC_PIDTBSDINFO, 0, &info, sizeof info) == static_cast<int>(sizeof info) &&
        std::string_view{info.pbi_comm}.starts_with("perl") &&
        static_cast<std::int64_t>(info.pbi_start_tvsec) * 1'000'000 + static_cast<std::int64_t>(info.pbi_start_tvusec) >=
            std::chrono::duration_cast<std::chrono::microseconds>(since.time_since_epoch()).count()) {
      ::kill(static_cast<pid_t>(left), SIGKILL);
    }
  }
}

// An anchor program that cannot start the call (the system refuses the disclaim, the report cannot be written, the program
// cannot be run) is no reason to fail the call: the vendor never ran, so the call is started again, once, with its descendants
// watched instead, and the log says why.
TEST_CASE("a call whose anchor cannot start runs again with its descendants watched", "[host][agent][isolated]") {
  struct broken {
    char const* name_;
    char const* script_;
  };
  for (auto const& what : {broken{"reports a failed step", "#!/bin/sh\nprintf 'failed disclaim 1\\n' >\"$2\"\nexit 127\n"},
                           broken{"ends without a report", "#!/bin/sh\nexit 3\n"}}) {
    CAPTURE(what.name_);
    auto f = fixture{};
    f.settings_.environment_.emplace_back("FAKE_CLAUDE_PIDS", (f.root() / "pids").string());
    auto const program = f.root() / "broken-anchor";
    {
      auto out = std::ofstream(program);
      out << what.script_;
    }
    REQUIRE(::chmod(program.c_str(), 0755) == 0);
    f.settings_.call_anchor_ = program;
    auto const since         = std::chrono::system_clock::now();
    auto const sent          = std::make_shared<std::vector<int>>();
    f.settings_.end_process_ = only_left_perl(f.root() / "pids", since, sent);
    auto const result        = runner::run(fixture::scope(uuid()), f.call("leave-session", false), f.limits(), f.settings_);
    REQUIRE(result);
    CHECK(result->outcome_ == outcome::completed);
    REQUIRE(result->processes_);
    CHECK(result->processes_->mark_ == "descendant");
    CHECK(result->processes_->anchor_ == "not_used");
    CHECK(result->processes_->fallback_ == "anchor_failed");
    CHECK_FALSE(result->processes_->unread_marked_);
    auto pids = std::ifstream{f.root() / "pids"};
    auto left = 0;
    REQUIRE((pids >> left));
    for (auto wait = 0; wait < 60 && ::kill(static_cast<pid_t>(left), 0) == 0; ++wait) {
      std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    CHECK_FALSE(::kill(static_cast<pid_t>(left), 0) == 0);
    CHECK(*sent == std::vector<int>{left});
  }
}

// A report that is there and cannot be read says nothing of whether the program ran, so the call is not run again: it has no
// outcome of its own and its worktree is marked, rather than the program running twice.
TEST_CASE("a call whose anchor left an unreadable report is not run again", "[host][agent][isolated]") {
  struct broken {
    char const* name_;
    char const* script_;
  };
  // Each program writes the report itself, then runs the vendor program that follows the anchor's own seven words.
  for (auto const& what :
       {broken{"malformed", "#!/bin/sh\nprintf 'not a report\\n' >\"$2\"\nshift 7\nexec \"$@\"\n"},
        broken{"over its bound", "#!/bin/sh\nhead -c 5000 /dev/zero | tr '\\0' x >\"$2\"\nshift 7\nexec \"$@\"\n"}}) {
    CAPTURE(what.name_);
    auto f = fixture{};
    f.settings_.environment_.emplace_back("FAKE_CLAUDE_PIDS", (f.root() / "pids").string());
    auto const program = f.root() / "broken-anchor";
    {
      auto out = std::ofstream(program);
      out << what.script_;
    }
    REQUIRE(::chmod(program.c_str(), 0755) == 0);
    f.settings_.call_anchor_ = program;
    auto const since         = std::chrono::system_clock::now();
    auto const sent          = std::make_shared<std::vector<int>>();
    auto const end_recorded  = only_left_perl(f.root() / "pids", since, sent);
    f.settings_.end_process_ = [](int) { return false; };
    auto const root          = uuid();
    auto const result        = runner::run(fixture::scope(root), f.call("leave-session", false), f.limits(), f.settings_);
    REQUIRE(result);
    CHECK(result->outcome_ != outcome::completed);
    REQUIRE(result->processes_);
    CHECK(result->processes_->mark_ == "responsibility");
    CHECK(result->processes_->anchor_ == "unread");
    CHECK(result->processes_->fallback_.empty());
    CHECK(result->processes_->unread_marked_);
    // The program ran once: it wrote one process id.
    auto pids = std::ifstream{f.root() / "pids"};
    auto left = std::vector<int>{};
    for (auto id = 0; pids >> id;) {
      left.push_back(id);
    }
    CHECK(left.size() == 1);
    // That process is the test's own: end it through the hook that signals only a process the test recorded.
    for (auto const id : left) {
      static_cast<void>(end_recorded(id));
    }
  }
}

// What ending a call's processes found is reported with the result, for the host's log: how many it found, which it could not
// end and whether it wrote the marker that holds the root's worktrees. Here nothing is signalled, so what the call left is
// left; the terminal may have ended the group itself first, so the report is checked against what it says, not for a count.
TEST_CASE("a call's report says which processes could not be ended and that the marker was written", "[host][agent][isolated]") {
  auto f = fixture{};
  f.settings_.environment_.emplace_back("FAKE_CLAUDE_PIDS", (f.root() / "pids").string());
  auto const since         = std::chrono::system_clock::now();
  f.settings_.end_process_ = [](int) { return false; };
  auto const root          = uuid();
  auto const result        = runner::run(fixture::scope(root), f.call("leave-in-group", false), f.limits(), f.settings_);
  REQUIRE(result);
  REQUIRE(result->processes_);
  auto pids = std::ifstream{f.root() / "pids"};
  auto left = 0;
  auto self = 0;
  REQUIRE((pids >> left >> self));
  auto const& report = *result->processes_;
  CHECK(report.found_ <= 2);
  CHECK(report.left_.size() <= report.found_);
  CHECK(std::ranges::all_of(report.left_, [&](int pid) { return pid == left || pid == self; }));
  CHECK(report.leftover_marked_ == !report.left_.empty());
  CHECK(std::filesystem::exists(f.worktrees_ / (root + ".leftover")) == !report.left_.empty());
  CHECK_FALSE(report.unread_marked_);
  // The process the fake left is the test's own: end it, once it is shown to have begun after the test did.
  auto info = proc_bsdinfo{};
  if (::proc_pidinfo(left, PROC_PIDTBSDINFO, 0, &info, sizeof info) == static_cast<int>(sizeof info) &&
      static_cast<std::int64_t>(info.pbi_start_tvsec) * 1'000'000 + static_cast<std::int64_t>(info.pbi_start_tvusec) >=
          std::chrono::duration_cast<std::chrono::microseconds>(since.time_since_epoch()).count()) {
    ::kill(static_cast<pid_t>(left), SIGKILL);
  }
}
#endif

TEST_CASE("an isolated call past the grant's bound is refused, and an existing path is never reused", "[host][agent][isolated]") {
  auto const f    = fixture{};
  auto const root = uuid();
  REQUIRE(runner::run(fixture::scope(root), f.call("ok-text"), f.limits(1), f.settings_));
  auto const past = runner::run(fixture::scope(root), f.call("ok-text"), f.limits(1), f.settings_);
  REQUIRE_FALSE(past);
  CHECK(past.error().code_ == "agent_input_refused");
  CHECK(past.error().reason_ == "the run's isolated worktrees are used: 1 of 1");
  // A call without isolation still runs in the root's worktree.
  auto const shared = runner::run(fixture::scope(root), f.call("ok-text", false), f.limits(1), f.settings_);
  REQUIRE(shared);
  CHECK(shared->workspace_->path_ == (f.worktrees_ / root).string());
  CHECK_FALSE(shared->workspace_->isolated_);

  auto const where = fixture::scope(root);
  REQUIRE(std::filesystem::create_directories(f.worktrees_ / (root + ".calls") / where.activity_id_));
  auto const taken = runner::run(where, f.call("ok-text"), f.limits(), f.settings_);
  REQUIRE(taken);
  CHECK(taken->outcome_ == outcome::launch_failure);
  CHECK(taken->reason_ == contract::launch_reason::worktree_failed);

  // An activity id that is not a UUID is refused as a worktree failure.
  auto odd         = fixture::scope(root);
  odd.activity_id_ = "act-1";
  auto const named = runner::run(odd, f.call("ok-text"), f.limits(), f.settings_);
  REQUIRE(named);
  CHECK(named->reason_ == contract::launch_reason::worktree_failed);
}

// The same holds for the root's shared worktree: a process the root's earlier calls left may still write it, so its state is
// neither recorded after a call nor set from an earlier run's while the process is there.
TEST_CASE("no state of the shared worktree is recorded or set while a process of the root's calls could not be ended",
          "[host][agent][isolated]") {
  auto const f     = fixture{};
  auto const first = fixture::scope(uuid());
  auto const root  = first.root_run_id_;
  auto const alive = [&](std::string const& which) {
    auto out = std::ofstream(f.worktrees_ / (which + ".leftover"));
    out << ::getpid() << '\n';
  };
  auto const gone = [&](std::string const& which) {
    auto out = std::ofstream(f.worktrees_ / (which + ".leftover"));
    out << std::stol(output("/bin/sh -c 'echo $$'")) << '\n';
  };

  auto const earlier = runner::run(first, f.call("edit-files", false), f.limits(), f.settings_);
  REQUIRE(earlier);
  REQUIRE(earlier->workspace_);
  REQUIRE(earlier->workspace_->state_commit_.size() == 40);

  // A call that completes while a process of its root is left records no state; the result stands.
  alive(root);
  auto const held = runner::run(fixture::scope(root), f.call("edit-files", false), f.limits(), f.settings_);
  REQUIRE(held);
  CHECK(held->outcome_ == outcome::completed);
  CHECK(held->workspace_->state_commit_.empty());
  CHECK(std::filesystem::exists(f.worktrees_ / (root + ".leftover")));
  gone(root);
  auto const free = runner::run(fixture::scope(root), f.call("edit-files", false), f.limits(), f.settings_);
  REQUIRE(free);
  CHECK(free->workspace_->state_commit_.size() == 40);

  // A resumed run's worktree is not set to the earlier run's state while a process of the resumed root is left.
  auto const source  = runner::source_state{.store_        = earlier->workspace_->state_store_,
                                            .state_ref_    = "refs/centurion/states/" + first.activity_id_,
                                            .state_commit_ = earlier->workspace_->state_commit_};
  auto const resumed = uuid();
  alive(resumed);
  auto const refused =
      runner::advance(fixture::scope(resumed), f.limits(), f.settings_, earlier->workspace_->base_commit_, source);
  REQUIRE_FALSE(refused);
  CHECK(refused.error().kind_ == runner::advance_failure::failed);
  CHECK_FALSE(std::filesystem::exists(f.worktrees_ / resumed / "NEW.txt"));
  gone(resumed);
  auto const set = runner::advance(fixture::scope(resumed), f.limits(), f.settings_, earlier->workspace_->base_commit_, source);
  REQUIRE(set);
  CHECK(set->state_commit_ == earlier->workspace_->state_commit_);
  CHECK(std::filesystem::exists(f.worktrees_ / resumed / "NEW.txt"));
}

// The marker that says a call's leader id could not be read: a process of the call may still write the worktree, so the state
// of the worktree is not recorded after a call while the marker is there, and is again once it is gone.
TEST_CASE("no state of the shared worktree is recorded while the marker of an unread leader is beside it",
          "[host][agent][isolated]") {
  auto const f      = fixture{};
  auto const first  = fixture::scope(uuid());
  auto const root   = first.root_run_id_;
  auto const marker = f.worktrees_ / (root + ".unread");

  auto const earlier = runner::run(first, f.call("edit-files", false), f.limits(), f.settings_);
  REQUIRE(earlier);
  REQUIRE(earlier->workspace_);
  CHECK(earlier->workspace_->state_commit_.size() == 40);

  {
    auto const out = std::ofstream{marker};
    REQUIRE(out.good());
  }
  auto const held = runner::run(fixture::scope(root), f.call("edit-files", false), f.limits(), f.settings_);
  REQUIRE(held);
  CHECK(held->outcome_ == outcome::completed);
  CHECK(held->workspace_->state_commit_.empty());
  CHECK(held->workspace_->state_store_.empty());
  CHECK(held->workspace_->state_sequence_ == 0);
  // The host never removes the marker.
  CHECK(std::filesystem::exists(marker));

  std::filesystem::remove(marker);
  auto const free = runner::run(fixture::scope(root), f.call("edit-files", false), f.limits(), f.settings_);
  REQUIRE(free);
  CHECK(free->workspace_->state_commit_.size() == 40);
  CHECK(free->workspace_->state_sequence_ > earlier->workspace_->state_sequence_);
}

// The place of the last state a resumed run has set is kept whole, whatever the process does next: written beside the file and
// renamed over it, so no half-written file is ever read and no temporary one is left.
TEST_CASE("the place of the states a resumed run has set is kept by replacing the file", "[host][agent][isolated]") {
  auto const f       = fixture{};
  auto const first   = fixture::scope(uuid());
  auto const earlier = runner::run(first, f.call("edit-files", false), f.limits(), f.settings_);
  REQUIRE(earlier);
  REQUIRE(earlier->workspace_);
  auto const resumed = uuid();
  auto const source  = runner::source_state{.store_           = earlier->workspace_->state_store_,
                                            .state_ref_       = "refs/centurion/states/" + first.activity_id_,
                                            .state_commit_    = earlier->workspace_->state_commit_,
                                            .source_sequence_ = 7};
  auto const set = runner::advance(fixture::scope(resumed), f.limits(), f.settings_, earlier->workspace_->base_commit_, source);
  REQUIRE(set);
  auto const kept = f.worktrees_ / (resumed + ".reused");
  REQUIRE(std::filesystem::exists(kept));
  auto in    = std::ifstream{kept};
  auto place = std::uint64_t{};
  REQUIRE(static_cast<bool>(in >> place));
  CHECK(place == 7);
  CHECK_FALSE(std::filesystem::exists(f.worktrees_ / (resumed + ".reused.tmp")));

  // A state the earlier run recorded before the kept place does not set the worktree back.
  auto const older = runner::source_state{.store_           = earlier->workspace_->state_store_,
                                          .state_ref_       = "refs/centurion/states/" + first.activity_id_,
                                          .state_commit_    = earlier->workspace_->state_commit_,
                                          .source_sequence_ = 3};
  auto const kept_state =
      runner::advance(fixture::scope(resumed), f.limits(), f.settings_, earlier->workspace_->base_commit_, older);
  REQUIRE(kept_state);
  CHECK(kept_state->sequence_ == set->sequence_);
  auto again = std::ifstream{kept};
  place      = 0;
  REQUIRE(static_cast<bool>(again >> place));
  CHECK(place == 7);
}

namespace {

/// Writes @p text to @p path, which may be new.
void put(std::filesystem::path const& path, std::string_view text) {
  std::filesystem::create_directories(path.parent_path());
  auto out = std::ofstream{path, std::ios::binary | std::ios::trunc};
  out << text;
}

/// The scope of an isolated call that kept its worktree, made in @p root's tree after a call that shares the root's.
struct kept_call {
  runner::scope                   where_;
  std::optional<contract::result> done_;
};

auto isolated_call(fixture const& f, std::string const& root, std::string const& prompt) -> kept_call {
  auto out  = kept_call{.where_ = fixture::scope(root), .done_ = std::nullopt};
  auto done = runner::run(out.where_, f.call(prompt), f.limits(8), f.settings_);
  REQUIRE(done);
  REQUIRE(done->outcome_ == outcome::completed);
  REQUIRE(done->workspace_);
  REQUIRE(done->workspace_->kept_);
  out.done_ = std::move(*done);
  return out;
}

/// The root's worktree after a call that shares it: the worktree exists, and an isolated call is cut from it.
auto root_tree(fixture const& f, std::string const& root) -> std::filesystem::path {
  REQUIRE(runner::run(fixture::scope(root), f.call("ok-text", false), f.limits(8), f.settings_));
  return f.worktrees_ / root;
}

} // namespace

TEST_CASE("a take brings an isolated call's kept work into the root's worktree, recorded in the run's own store",
          "[host][agent][isolated][take]") {
  auto const f      = fixture{};
  auto const root   = uuid();
  auto const tree   = root_tree(f, root);
  auto const before = f.repository_state();
  auto const call   = isolated_call(f, root, "edit-file-a");
  // The root's worktree changes on its own meanwhile: a file of its own, which the take keeps.
  put(tree / "OTHER.txt", "the root's own\n");
  auto const index = std::filesystem::path{f.git(tree.string(), "rev-parse --git-dir")} / "index";
  auto const own   = slurp(index);

  auto const taking = fixture::scope(root);
  auto const taken  = runner::take(taking, f.repository_, f.settings_, call.where_.activity_id_);
  REQUIRE(taken);
  CHECK(taken->outcome_ == runner::take_outcome::taken);
  CHECK(taken->kept_commit_ == call.done_->workspace_->head_commit_);
  CHECK(taken->base_commit_ == call.done_->workspace_->base_commit_);
  CHECK(taken->files_ == 1);
  CHECK(taken->sequence_ > 0);
  CHECK(taken->store_ == f.store(root));
  CHECK(taken->worktree_base_ == f.git(f.repository_.string(), "rev-parse HEAD"));
  CHECK(slurp(tree / "A.txt") == "written by A.txt\n");
  CHECK(slurp(tree / "OTHER.txt") == "the root's own\n");
  // The state is a merge of the worktree's own state and the kept one, named by the take's activity, and the worktree's
  // own index was not touched.
  auto const store = f.store(root);
  auto const state = taken->state_commit_;
  REQUIRE(state.size() == 40);
  CHECK(f.in_store(store, "rev-parse " + state + "^2") == taken->kept_commit_);
  CHECK(f.in_store(store, "rev-parse refs/centurion/states/" + taking.activity_id_) == state);
  CHECK(f.in_store(store, "rev-parse refs/centurion/worktree") == state);
  CHECK(f.in_store(store, "show " + state + ":A.txt") == "written by A.txt");
  CHECK(f.in_store(store, "show " + state + ":OTHER.txt") == "the root's own");
  CHECK(slurp(index) == own);
  CHECK(f.git(tree.string(), "status --porcelain --untracked-files=all") == "?? A.txt\n?? OTHER.txt");
  // The kept worktree and its ref are as they were, and the repository gained no object and no ref.
  CHECK(std::filesystem::is_directory(call.done_->workspace_->path_));
  CHECK(f.in_store(store, "rev-parse refs/centurion/calls/" + call.where_.activity_id_) == taken->kept_commit_);
  CHECK(f.repository_state() == before);
  CHECK(f.git(f.repository_.string(), "cat-file -e " + state + " 2>&1; echo $?").ends_with("1"));
}

TEST_CASE("a take of work that conflicts with the root's worktree fails and leaves everything as it was",
          "[host][agent][isolated][take]") {
  auto const f    = fixture{};
  auto const root = uuid();
  auto const tree = root_tree(f, root);
  auto const call = isolated_call(f, root, "edit-files");
  // The root added a line to NOTES.md in the same place the kept work did.
  put(tree / "NOTES.md", "notes\nthe root's line\n");
  auto const status   = f.git(tree.string(), "status --porcelain --untracked-files=all");
  auto const store    = f.store(root);
  auto const refs     = f.in_store(store, "for-each-ref");
  auto const sequence = slurp(f.worktrees_ / (root + ".sequence"));
  auto const before   = f.repository_state();

  auto const taken = runner::take(fixture::scope(root), f.repository_, f.settings_, call.where_.activity_id_);
  REQUIRE_FALSE(taken);
  CHECK(taken.error().kind_ == runner::take_failure_kind::conflict);
  CHECK(taken.error().conflicts_ == std::vector<std::string>{"NOTES.md"});
  CHECK(slurp(tree / "NOTES.md") == "notes\nthe root's line\n");
  CHECK_FALSE(std::filesystem::exists(tree / "NEW.txt"));
  CHECK(f.git(tree.string(), "status --porcelain --untracked-files=all") == status);
  // Nothing was recorded: no state, no place in the order, and the kept work is as it was.
  CHECK(f.in_store(store, "for-each-ref") == refs);
  CHECK(slurp(f.worktrees_ / (root + ".sequence")) == sequence);
  CHECK(std::filesystem::is_directory(call.done_->workspace_->path_));
  CHECK(f.repository_state() == before);
  // Taking it again fails the same way.
  auto const again = runner::take(fixture::scope(root), f.repository_, f.settings_, call.where_.activity_id_);
  REQUIRE_FALSE(again);
  CHECK(again.error().kind_ == runner::take_failure_kind::conflict);
}

TEST_CASE("taking the same work twice changes nothing the second time, and a take made again is the same commit",
          "[host][agent][isolated][take]") {
  auto const f    = fixture{};
  auto const root = uuid();
  auto const tree = root_tree(f, root);
  auto const call = isolated_call(f, root, "edit-file-a");

  auto const first = runner::take(fixture::scope(root), f.repository_, f.settings_, call.where_.activity_id_);
  REQUIRE(first);
  REQUIRE(first->outcome_ == runner::take_outcome::taken);
  auto const sequence = slurp(f.worktrees_ / (root + ".sequence"));

  // The work is in the worktree: taking it again changes no file, and the worktree's own state is the take's state, in a place of
  // its own.
  auto const second = runner::take(fixture::scope(root), f.repository_, f.settings_, call.where_.activity_id_);
  REQUIRE(second);
  CHECK(second->outcome_ == runner::take_outcome::unchanged);
  CHECK(second->files_ == 0);
  CHECK(second->sequence_ > first->sequence_);
  CHECK(second->kept_commit_ == first->kept_commit_);
  CHECK(slurp(f.worktrees_ / (root + ".sequence")) != sequence);
  CHECK(f.in_store(f.store(root), "rev-parse refs/centurion/worktree") == second->state_commit_);
  CHECK(slurp(tree / "A.txt") == "written by A.txt\n");

  // A take made again after the worktree went back to what it was is the same commit: the author and the date are fixed.
  std::filesystem::remove(tree / "A.txt");
  auto const retried = runner::take(fixture::scope(root), f.repository_, f.settings_, call.where_.activity_id_);
  REQUIRE(retried);
  CHECK(retried->outcome_ == runner::take_outcome::taken);
  CHECK(retried->state_commit_ == first->state_commit_);
}

TEST_CASE("a take of a call that kept nothing, or that is not this root's, is refused", "[host][agent][isolated][take]") {
  auto const f     = fixture{};
  auto const root  = uuid();
  auto const other = uuid();
  root_tree(f, root);
  root_tree(f, other);
  auto const mine   = isolated_call(f, root, "edit-file-a");
  auto const theirs = isolated_call(f, other, "edit-file-b");
  // An isolated call that changed nothing has its worktree removed and keeps no ref.
  auto const removed = fixture::scope(root);
  REQUIRE(runner::run(removed, f.call("ok-text"), f.limits(8), f.settings_));
  auto const refs = f.in_store(f.store(root), "for-each-ref");

  for (auto const& id : {uuid(), theirs.where_.activity_id_, removed.activity_id_}) {
    CAPTURE(id);
    auto const taken = runner::take(fixture::scope(root), f.repository_, f.settings_, id);
    REQUIRE_FALSE(taken);
    CHECK(taken.error().kind_ == runner::take_failure_kind::nothing_kept);
  }
  // Nothing but a UUID names a call, so no ref name is built out of a path.
  for (auto const* id : {"", "../x", "refs/centurion/calls/x", "a b"}) {
    CAPTURE(id);
    auto const taken = runner::take(fixture::scope(root), f.repository_, f.settings_, id);
    REQUIRE_FALSE(taken);
    CHECK(taken.error().kind_ == runner::take_failure_kind::nothing_kept);
  }
  CHECK(f.in_store(f.store(root), "for-each-ref") == refs);
  CHECK_FALSE(std::filesystem::exists(f.worktrees_ / root / "B.txt"));
  // A root with no store at all has nothing kept either, and no store is made for it.
  auto const empty = uuid();
  auto const none  = runner::take(fixture::scope(empty), f.repository_, f.settings_, mine.where_.activity_id_);
  REQUIRE_FALSE(none);
  CHECK(none.error().kind_ == runner::take_failure_kind::nothing_kept);
  CHECK_FALSE(std::filesystem::exists(f.store(empty)));
  // The origin is checked as a call's is: only an installed bundle takes.
  auto script        = fixture::scope(root);
  script.origin_     = "script";
  auto const refused = runner::take(script, f.repository_, f.settings_, mine.where_.activity_id_);
  REQUIRE_FALSE(refused);
  CHECK(refused.error().kind_ == runner::take_failure_kind::failed);
  CHECK_FALSE(std::filesystem::exists(f.worktrees_ / root / "A.txt"));
}

TEST_CASE("a take is refused while a process of the root's calls could not be ended, and writes nothing",
          "[host][agent][isolated][take]") {
  auto const f    = fixture{};
  auto const root = uuid();
  auto const tree = root_tree(f, root);
  auto const call = isolated_call(f, root, "edit-file-a");
  auto const refs = f.in_store(f.store(root), "for-each-ref");

  SECTION("a process the leftover file names is still there") {
    put(f.worktrees_ / (root + ".leftover"), std::to_string(::getpid()) + "\n");
  }
  SECTION("the marker of an unread leader is beside the worktree") {
    put(std::filesystem::path{tree.string() + ".unread"}, "");
  }
  auto const taken = runner::take(fixture::scope(root), f.repository_, f.settings_, call.where_.activity_id_);
  REQUIRE_FALSE(taken);
  CHECK(taken.error().kind_ == runner::take_failure_kind::worktree_busy);
  CHECK_FALSE(std::filesystem::exists(tree / "A.txt"));
  CHECK(f.in_store(f.store(root), "for-each-ref") == refs);
}

TEST_CASE("a take that finds the worktree changed on a path it changes leaves the worktree as it is",
          "[host][agent][isolated][take]") {
  auto const f     = fixture{};
  auto const root  = uuid();
  auto const tree  = root_tree(f, root);
  auto const call  = isolated_call(f, root, "edit-files");
  auto const calls = f.in_store(f.store(root), "for-each-ref refs/centurion/calls");
  // A call that shares the worktree writes NOTES.md after the take recorded it and before the take sets it.
  auto settings                 = f.settings_;
  settings.before_take_restore_ = [&] { put(tree / "NOTES.md", "changed in between\n"); };

  auto const taken = runner::take(fixture::scope(root), f.repository_, settings, call.where_.activity_id_);
  REQUIRE_FALSE(taken);
  CHECK(taken.error().kind_ == runner::take_failure_kind::worktree_changed);
  CHECK(slurp(tree / "NOTES.md") == "changed in between\n");
  CHECK_FALSE(std::filesystem::exists(tree / "NEW.txt"));
  // The refs name the state the worktree is in, not the merge that was never set.
  CHECK(f.in_store(f.store(root), "for-each-ref refs/centurion/calls") == calls);
  CHECK(f.in_store(f.store(root), "ls-tree -r --name-only refs/centurion/worktree").find("NEW.txt") == std::string::npos);

  // A path the take does not change may change meanwhile, and the take keeps it.
  settings.before_take_restore_ = [&] { put(tree / "ELSEWHERE.txt", "kept\n"); };
  put(tree / "NOTES.md", "notes\n");
  auto const again = runner::take(fixture::scope(root), f.repository_, settings, call.where_.activity_id_);
  REQUIRE(again);
  CHECK(slurp(tree / "NEW.txt") == "a new file\n");
  CHECK(slurp(tree / "ELSEWHERE.txt") == "kept\n");
}

TEST_CASE("the kept work of several isolated calls is taken one after another, in the order the takes are made",
          "[host][agent][isolated][take]") {
  auto const f    = fixture{};
  auto const root = uuid();
  auto const tree = root_tree(f, root);
  // Both are cut from the same state, as the items of one parallel group are, and edit disjoint files.
  auto const first  = isolated_call(f, root, "edit-file-a");
  auto const second = isolated_call(f, root, "edit-file-b");

  auto const one = runner::take(fixture::scope(root), f.repository_, f.settings_, first.where_.activity_id_);
  auto const two = runner::take(fixture::scope(root), f.repository_, f.settings_, second.where_.activity_id_);
  REQUIRE(one);
  REQUIRE(two);
  CHECK(slurp(tree / "A.txt") == "written by A.txt\n");
  CHECK(slurp(tree / "B.txt") == "written by B.txt\n");
  CHECK(two->sequence_ > one->sequence_);
  // The second take's state is the worktree's, with the first take's work in it, and the second kept state as its other parent.
  CHECK(f.in_store(f.store(root), "rev-parse " + two->state_commit_ + "^2") == second.done_->workspace_->head_commit_);
  CHECK(f.in_store(f.store(root), "show " + two->state_commit_ + ":A.txt") == "written by A.txt");
  CHECK(f.in_store(f.store(root), "show " + two->state_commit_ + ":B.txt") == "written by B.txt");
}
#endif
