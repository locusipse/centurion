/// @file
/// @brief The agent activity's runner: `claude` resolution, the per-root worktree and one headless call.
module;

#include <errno.h>
#include <fcntl.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

module centurion.capabilities.agent_run;

import std;
import centurion.capabilities.agent_contract;
import centurion.capabilities.call_processes;
import centurion.capabilities.codex_cost;
import centurion.capabilities.git_sandbox;
import centurion.pool_lease;
import centurion.capabilities.state_store;
#ifdef CENTURION_IMPULSOR_SESSION
import centurion.engine.crypto;
import centurion.capabilities.session_process;
import centurion.supervisor;
#endif

namespace centurion::capabilities::agent_run {

/// @cond implementation
auto version_at_least(std::string_view text, std::string_view minimum) -> bool {
  auto const read = [](std::string_view value) -> std::optional<std::array<unsigned, 3>> {
    auto out  = std::array<unsigned, 3>{};
    auto rest = value;
    for (auto index = 0U; index < 3; ++index) {
      auto const [end, error] = std::from_chars(rest.data(), rest.data() + rest.size(), out[index]);
      if (error != std::errc{}) {
        return std::nullopt;
      }
      rest.remove_prefix(static_cast<std::size_t>(end - rest.data()));
      if (index < 2) {
        if (rest.empty() || rest.front() != '.') {
          return std::nullopt;
        }
        rest.remove_prefix(1);
      }
    }
    return out;
  };
  auto const have = read(text);
  auto const need = read(minimum);
  return have && need && *have >= *need;
}

auto codex_version_ok(std::string_view text) -> bool {
  constexpr auto prefix = std::string_view{"codex-cli "};
  return text.starts_with(prefix) && version_at_least(text.substr(prefix.size()), agent_contract::minimum_codex_version);
}

namespace {

/// How often a running turn's progress is given, at most.
constexpr auto progress_every = std::chrono::seconds{1};

using environment = std::vector<std::pair<std::string, std::string>>;
using reason      = agent_contract::launch_reason;
using namespace std::chrono_literals;

auto early(reason why) -> agent_contract::result {
  auto out     = agent_contract::result{};
  out.outcome_ = agent_contract::outcome::launch_failure;
  out.reason_  = why;
  return out;
}

auto variable(char const* name) -> std::optional<std::string> {
  if (auto const* value = std::getenv(name); value && *value) {
    return std::string{value};
  }
  return std::nullopt;
}

struct roots {
  std::filesystem::path worktrees_;
  std::filesystem::path evidence_;
  std::filesystem::path states_; ///< The directory of the root runs' state stores, beside the worktrees root.
};

auto owner_codex_home() -> std::optional<std::filesystem::path>;

// True when every read directory exists as a directory named by its own real path (so no link can move it into the
// worktrees later), and none lies in a root of Centurion's own or holds one: the worktrees, so a call's own worktree is
// never read-only, the evidence, which holds every call's stream, and the state stores, which hold every run's kept work.
// Nor may one hold the host's temporary directory, where every call's scratch, TMPDIR and probe files are made, or overlap
// the owner's Codex home, which holds the login.
auto read_dirs_usable(std::vector<std::string> const& dirs, roots const& place) -> bool {
  auto const within = [](std::filesystem::path const& inner, std::filesystem::path const& outer) {
    auto [stop, at] = std::ranges::mismatch(outer, inner);
    return stop == outer.end();
  };
  // A root is compared by its path and by its real one: it may not exist yet, or lie behind a link.
  auto overlaps = [&](std::filesystem::path const& dir, std::filesystem::path const& root) {
    auto       error = std::error_code{};
    auto const real  = std::filesystem::canonical(root.parent_path(), error);
    for (auto const& candidate : {root, error ? root : real / root.filename()}) {
      if (within(dir, candidate) || within(candidate, dir)) {
        return true;
      }
    }
    return false;
  };
  // The temporary directory the calls' scratch is made in (see `call_directory`): a read directory inside it is no more
  // than a directory there, but one that holds it would open every call's scratch.
  auto const temporary = [] {
    auto const named = variable("TMPDIR");
    return named && std::filesystem::path{*named}.is_absolute() ? std::filesystem::path{*named} : std::filesystem::path{"/tmp"};
  }();
  auto const holds_temporary = [&](std::filesystem::path const& dir) {
    auto       error = std::error_code{};
    auto const real  = std::filesystem::canonical(temporary, error);
    return within(temporary.lexically_normal(), dir) || (!error && within(real, dir));
  };
  auto const codex_home = owner_codex_home();
  for (auto const& dir : dirs) {
    auto       error = std::error_code{};
    auto const path  = std::filesystem::path{dir};
    auto const real  = std::filesystem::canonical(path, error);
    if (error || real != path || !std::filesystem::is_directory(real, error) || error ||
        std::ranges::any_of(std::array{place.worktrees_, place.evidence_, place.states_},
                            [&](std::filesystem::path const& root) { return overlaps(real, root); }) ||
        holds_temporary(real) || (codex_home && codex_home->is_absolute() && overlaps(real, *codex_home))) {
      return false;
    }
  }
  return true;
}

auto resolve_roots(options const& settings) -> std::optional<roots> {
  auto worktrees = settings.worktrees_root_;
  if (worktrees.empty()) {
    if (auto const named = variable("CENTURION_WORKTREES")) {
      worktrees = *named;
    } else if (auto const home = variable("HOME")) {
      worktrees = std::filesystem::path{*home} / ".local/state/centurion/worktrees";
    }
  }
  if (!worktrees.is_absolute()) {
    return std::nullopt;
  }
  worktrees     = worktrees.lexically_normal();
  auto evidence = settings.evidence_root_.empty() ? worktrees.parent_path() / "evidence" : settings.evidence_root_;
  if (!evidence.is_absolute()) {
    return std::nullopt;
  }
  auto states = worktrees.parent_path() / "states";
  return roots{std::move(worktrees), evidence.lexically_normal(), std::move(states)};
}

/// The directory that holds the root runs' state stores, by its real parent, as a sandbox names a path.
auto states_root(roots const& place) -> std::filesystem::path {
  auto       error  = std::error_code{};
  auto const parent = std::filesystem::canonical(place.states_.parent_path(), error);
  return error ? place.states_ : parent / place.states_.filename();
}

#ifdef CENTURION_IMPULSOR_SESSION
constexpr auto fixed_path = std::string_view{"/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin"};

auto base_environment() -> environment {
  auto out = environment{};
  for (auto const* name : {"HOME", "USER", "LOGNAME"}) {
    if (auto value = variable(name)) {
      out.emplace_back(name, std::move(*value));
    }
  }
  out.emplace_back("LANG", variable("LANG").value_or("en_US.UTF-8"));
  out.emplace_back("PATH", std::string{fixed_path});
  return out;
}

// @p base with a call's own variables after it.
auto with_variables(environment base, environment const& more) -> environment {
  base.insert(base.end(), more.begin(), more.end());
  return base;
}

auto git_environment() -> environment {
  auto out = base_environment();
  out.emplace_back("GIT_TERMINAL_PROMPT", "0");
  return out;
}

struct captured {
  int         code_{};
  std::string out_;
};

/// Runs a short helper to completion with its stdout captured, stdin and stderr on /dev/null, and an explicit
/// environment. A helper that outlives its timeout is killed.
auto capture(std::vector<std::string> const& argv, environment const& env, std::chrono::milliseconds timeout,
             bool with_stderr = false) -> std::optional<captured> {
  constexpr auto limit = std::size_t{65'536};
  int            pipes[2];
  if (::pipe(pipes) != 0) {
    return std::nullopt;
  }
  for (auto const fd : pipes) {
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
  }
  auto actions = posix_spawn_file_actions_t{};
  ::posix_spawn_file_actions_init(&actions);
  ::posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
  ::posix_spawn_file_actions_adddup2(&actions, pipes[1], 1);
  if (with_stderr) {
    ::posix_spawn_file_actions_adddup2(&actions, pipes[1], 2);
  } else {
    ::posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
  }
  auto args = std::vector<char*>{};
  for (auto const& arg : argv) {
    args.push_back(const_cast<char*>(arg.c_str()));
  }
  args.push_back(nullptr);
  auto strings = std::vector<std::string>{};
  for (auto const& [key, value] : env) {
    strings.push_back(key + "=" + value);
  }
  auto vars = std::vector<char*>{};
  for (auto& entry : strings) {
    vars.push_back(entry.data());
  }
  vars.push_back(nullptr);
  auto       pid     = pid_t{};
  auto const started = ::posix_spawn(&pid, argv.front().c_str(), &actions, nullptr, args.data(), vars.data()) == 0;
  ::posix_spawn_file_actions_destroy(&actions);
  ::close(pipes[1]);
  if (!started) {
    ::close(pipes[0]);
    return std::nullopt;
  }
  auto       text     = std::string{};
  auto       healthy  = true;
  auto const deadline = std::chrono::steady_clock::now() + timeout;
  while (healthy) {
    auto const remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (remaining <= 0ms) {
      healthy = false;
      break;
    }
    auto       poll  = pollfd{.fd = pipes[0], .events = POLLIN, .revents = 0};
    auto const ready = ::poll(&poll, 1, static_cast<int>(remaining.count()));
    if (ready < 0 && errno == EINTR) {
      continue;
    }
    if (ready <= 0) {
      healthy = false;
      break;
    }
    char       buffer[4096];
    auto const count = ::read(pipes[0], buffer, sizeof buffer);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      break;
    }
    text.append(buffer, static_cast<std::size_t>(count));
    if (text.size() > limit) {
      healthy = false;
    }
  }
  ::close(pipes[0]);
  if (!healthy) {
    ::kill(pid, SIGKILL);
  }
  auto status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  if (!healthy || !WIFEXITED(status)) {
    return std::nullopt;
  }
  return captured{WEXITSTATUS(status), std::move(text)};
}

auto trimmed(std::string text) -> std::string {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.pop_back();
  }
  return text;
}

auto executable(std::filesystem::path const& path) -> bool {
  auto error = std::error_code{};
  return path.is_absolute() && std::filesystem::is_regular_file(path, error) && !error && ::access(path.c_str(), X_OK) == 0;
}

/// An executable from the host option, else the named variable (absolute), else `PATH`, as an absolute path.
auto resolve_program(std::filesystem::path const& option, char const* named, std::string_view program)
    -> std::optional<std::filesystem::path> {
  auto explicit_path = option.empty() ? std::optional<std::string>{variable(named)} : std::optional<std::string>{option.string()};
  if (explicit_path) {
    auto const path = std::filesystem::path{*explicit_path}.lexically_normal();
    return executable(path) ? std::optional{path} : std::nullopt;
  }
  auto const search = variable("PATH");
  if (!search) {
    return std::nullopt;
  }
  auto rest = std::string_view{*search};
  while (!rest.empty()) {
    auto const colon     = rest.find(':');
    auto const directory = std::filesystem::path{rest.substr(0, colon)};
    rest.remove_prefix(colon == std::string_view::npos ? rest.size() : colon + 1);
    if (!directory.is_absolute()) {
      continue;
    }
    auto const candidate = (directory / program).lexically_normal();
    if (executable(candidate)) {
      return candidate;
    }
  }
  return std::nullopt;
}

auto resolve_claude(options const& settings) -> std::optional<std::filesystem::path> {
  return resolve_program(settings.claude_, "CENTURION_CLAUDE", "claude");
}

auto resolve_codex(options const& settings) -> std::optional<std::filesystem::path> {
  return resolve_program(settings.codex_, "CENTURION_CODEX", "codex");
}

auto uuid(std::string_view text) -> bool {
  if (text.size() != 36) {
    return false;
  }
  for (auto index = std::size_t{}; index < text.size(); ++index) {
    auto const dash = index == 8 || index == 13 || index == 18 || index == 23;
    if (dash ? text[index] != '-' : !std::isxdigit(static_cast<unsigned char>(text[index]))) {
      return false;
    }
  }
  return true;
}

auto path_safe(std::string_view text) -> bool {
  return !text.empty() && text.size() <= 128 && text.front() != '.' && std::ranges::all_of(text, [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_';
  });
}

/// Creates a private directory chain: a directory this call creates is restricted to its owner.
auto make_private(std::filesystem::path const& path) -> bool {
  auto error = std::error_code{};
  if (std::filesystem::is_directory(path, error)) {
    return true;
  }
  auto const created = std::filesystem::create_directories(path, error);
  if (error) {
    return false;
  }
  if (created) {
    std::filesystem::permissions(path, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, error);
  }
  // Another caller may have created it first.
  return std::filesystem::is_directory(path, error);
}

class lock {
  int _fd{-1};

public:
  lock()                               = default;
  lock(lock const&)                    = delete;
  auto operator=(lock const&) -> lock& = delete;
  ~lock() {
    if (_fd != -1) {
      ::close(_fd);
    }
  }
  /// Takes the exclusive lock, waiting up to a minute.
  auto acquire(std::filesystem::path const& path, std::stop_token const& stop) -> bool {
    _fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (_fd == -1) {
      return false;
    }
    auto const end = std::chrono::steady_clock::now() + 60s;
    while (::flock(_fd, LOCK_EX | LOCK_NB) != 0) {
      if ((errno != EWOULDBLOCK && errno != EINTR) || stop.stop_requested() || std::chrono::steady_clock::now() >= end) {
        return false;
      }
      std::this_thread::sleep_for(10ms);
    }
    return true;
  }
};

struct worktree {
  std::filesystem::path path_;
  std::string           base_commit_;
  bool                  isolated_{false};
  std::filesystem::path git_dir_; ///< The repository's git common directory by its real path, as verified under the root's lock.
};

/// Why a call's worktree could not be made: a launch failure with its reason, or a refusal before anything ran.
using setup_error = std::variant<reason, refusal>;

auto real(std::filesystem::path const& path) -> std::optional<std::filesystem::path> {
  auto error = std::error_code{};
  auto out   = std::filesystem::canonical(path, error);
  if (error) {
    return std::nullopt;
  }
  return out;
}

auto git(std::filesystem::path const& program, std::vector<std::string> arguments, environment const& env,
         std::chrono::milliseconds timeout = 30s) -> std::optional<std::string> {
  arguments.insert(arguments.begin(), program.string());
  auto const result = capture(arguments, env, timeout);
  return result && result->code_ == 0 ? std::optional{trimmed(result->out_)} : std::nullopt;
}

auto git_program(options const& settings) -> std::filesystem::path {
  return settings.git_.empty() ? std::filesystem::path{"/usr/bin/git"} : settings.git_;
}

/// git with the worktree's hardened flags: no hooks and no file-system monitor.
auto hardened(std::vector<std::string> arguments) -> std::vector<std::string> {
  arguments.insert(arguments.begin(), {"-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false"});
  return arguments;
}

auto commit_id(std::optional<std::string> const& text) -> bool {
  return text && text->size() == 40 &&
         std::ranges::all_of(*text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

/// The repository's git common directory by its real path, asked of the granted repository itself, which no call can write.
auto repository_common(std::filesystem::path const& program, std::filesystem::path const& repo, environment const& env)
    -> std::optional<std::filesystem::path> {
  auto const found = git(program, {"-C", repo.string(), "rev-parse", "--path-format=absolute", "--git-common-dir"}, env);
  return found ? real(*found) : std::nullopt;
}

/// The directory the repository keeps for the worktree at @p tree, found in the repository's own records (the `gitdir` file
/// of each entry under `worktrees/`), never through the worktree's `.git`: a command of a call can rewrite that file, and a
/// git that finds its repository through it runs what the replacement names, outside every profile.
auto worktree_admin(std::filesystem::path const& common, std::filesystem::path const& tree)
    -> std::optional<std::filesystem::path> {
  auto const want  = real(tree);
  auto       error = std::error_code{};
  if (!want) {
    return std::nullopt;
  }
  for (auto entry = std::filesystem::directory_iterator{common / "worktrees", error};
       !error && entry != std::filesystem::end(entry); entry.increment(error)) {
    auto in   = std::ifstream{entry->path() / "gitdir"};
    auto line = std::string{};
    if (!std::getline(in, line)) {
      continue;
    }
    auto const link = std::filesystem::path{line};
    if (link.filename() == ".git" && real(link.parent_path()) == want) {
      return entry->path();
    }
  }
  return std::nullopt;
}

/// Whether the directory at @p tree is a worktree, or a repository, of some other repository than the one whose common
/// directory is @p common. Only the text of its `.git` is read; no git runs there.
auto belongs_elsewhere(std::filesystem::path const& tree, std::filesystem::path const& common) -> bool {
  auto const dot    = tree / ".git";
  auto       error  = std::error_code{};
  auto const status = std::filesystem::symlink_status(dot, error);
  if (std::filesystem::is_directory(status)) {
    auto const own = real(dot);
    return own && *own != common;
  }
  if (!std::filesystem::is_regular_file(status)) {
    return false;
  }
  auto in   = std::ifstream{dot};
  auto line = std::string{};
  if (!std::getline(in, line) || !line.starts_with("gitdir: ")) {
    return false;
  }
  // `<common>/worktrees/<name>`
  auto const other = real(std::filesystem::path{line.substr(8)}.parent_path().parent_path());
  return other && *other != common;
}

/// The commit a worktree is at, read from the repository's record of it.
auto worktree_head(std::filesystem::path const& program, std::filesystem::path const& admin, environment const& env)
    -> std::optional<std::string> {
  return git(program, hardened({"--git-dir=" + admin.string(), "rev-parse", "HEAD"}), env);
}

/// The root's worktree, with the root's lock already held: created on first use at @p base, or at `HEAD` when that is empty,
/// and verified on later ones.
auto prepare_locked(scope const& where, agent_contract::limits const& granted, options const& settings, roots const& place,
                    std::string_view base = {}) -> std::expected<worktree, reason> {
  auto const program       = git_program(settings);
  auto const env           = git_environment();
  auto const path          = place.worktrees_ / where.root_run_id_;
  auto const repo          = std::filesystem::path{granted.repository_};
  auto const expected_real = repository_common(program, repo, env);
  if (!expected_real) {
    return std::unexpected(reason::worktree_failed);
  }
  auto       error  = std::error_code{};
  auto const status = std::filesystem::symlink_status(path, error);
  auto       admin  = std::optional<std::filesystem::path>{};
  if (std::filesystem::exists(status)) {
    // Reuse only a real directory that the repository itself lists as a worktree at this path.
    auto const plain = std::filesystem::is_directory(status) && !std::filesystem::is_symlink(status);
    admin            = plain ? worktree_admin(*expected_real, path) : std::nullopt;
    if (!admin) {
      return std::unexpected(plain && belongs_elsewhere(path, *expected_real) ? reason::worktree_mismatch
                                                                              : reason::worktree_failed);
    }
  } else if (!git(program,
                  {"-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false", "-C", repo.string(), "worktree", "add",
                   "--detach", path.string(), base.empty() ? std::string{"HEAD"} : std::string{base}},
                  env, 120s)) {
    return std::unexpected(reason::worktree_failed);
  } else {
    admin = worktree_admin(*expected_real, path);
  }
  auto const head = admin ? worktree_head(program, *admin, env) : std::nullopt;
  if (!commit_id(head)) {
    return std::unexpected(reason::worktree_failed);
  }
  // The `HOME` of the run's `process.exec` commands is made with the worktree, empty and private, so a call of another run
  // that starts later lists it and denies it, as it does the worktree, however late the run's first command makes use of it.
  if (!make_private(place.worktrees_ / (where.root_run_id_ + ".home"))) {
    return std::unexpected(reason::worktree_failed);
  }
  return worktree{path, *head, false, *expected_real};
}

/// Checks the ids, the program and the repository, and takes the root's lock beside its worktree.
auto lock_root(scope const& where, agent_contract::limits const& granted, options const& settings, roots const& place,
               lock& guard) -> bool {
  auto const program = git_program(settings);
  auto const repo    = std::filesystem::path{granted.repository_};
  return uuid(where.root_run_id_) && program.is_absolute() && agent_contract::verify_repository(repo) &&
         make_private(place.worktrees_) && guard.acquire(place.worktrees_ / (where.root_run_id_ + ".lock"), where.stop_);
}

/// The worktree of a run tree: created on first use, verified on later ones, under a lock beside it.
auto prepare(scope const& where, agent_contract::limits const& granted, options const& settings, roots const& place)
    -> std::expected<worktree, reason> {
  auto guard = lock{};
  if (!lock_root(where, granted, settings, place, guard)) {
    return std::unexpected(reason::worktree_failed);
  }
  return prepare_locked(where, granted, settings, place);
}

/// The git of the state store: each command runs under the confinement the store names (a Seatbelt profile that lets it read
/// the worktree and the repository's objects and write the store and the private index), so a worktree a process is still
/// writing cannot make git read a file outside it. A command that cannot be confined is not run.
auto confined_git(std::filesystem::path const& program) -> state_store::git_runner {
  return [program](std::vector<std::string> const& arguments, state_store::environment const& env,
                   std::chrono::milliseconds       timeout,
                   state_store::confinement const& allowed) -> std::optional<state_store::git_result> {
    auto argv = std::vector<std::string>{program.string()};
    argv.insert(argv.end(), arguments.begin(), arguments.end());
    auto const wrapped = git_sandbox::command(std::move(argv), allowed);
    if (!wrapped) {
      return std::nullopt;
    }
    auto const result = capture(*wrapped, env, timeout);
    return result ? std::optional{state_store::git_result{.exit_ = result->code_, .out_ = trimmed(result->out_)}} : std::nullopt;
  };
}

/// Removes the worktree at @p path, asked of the repository's git directory @p common (found from the granted repository,
/// never through a worktree), under a profile that lets git write only that worktree and the repository's own record of it
/// (`worktree_admin`, not the directory of every worktree's records) and read the git directory. A process of a call that left
/// the call's group and session can still write the tree while git removes it: it swaps a directory of the tree for a link to a
/// directory of the owner's between git's look at the path and its opening of it, and git deletes through the link. Under the
/// profile that deletion fails. A removal that cannot be confined is not run.
auto remove_worktree(std::filesystem::path const& program, std::filesystem::path const& common, std::filesystem::path const& path,
                     environment env) -> bool {
  auto const tree          = real(path);
  auto const git_directory = real(common);
  if (!tree || !git_directory) {
    return false;
  }
  // The records of the worktree to remove, found in the repository's own records. Another worktree's records, which may be
  // the owner's, are never writable: a link to them planted in the tree would otherwise be followed by git's deletion.
  auto const admin = worktree_admin(*git_directory, *tree);
  if (!admin) {
    return false;
  }
  std::erase_if(env, [](auto const& entry) { return entry.first.starts_with("GIT_CONFIG_"); });
  env.emplace_back("GIT_CONFIG_GLOBAL", "/dev/null");
  env.emplace_back("GIT_CONFIG_NOSYSTEM", "1");
  auto argv = std::vector<std::string>{program.string()};
  for (auto& word : hardened({"-C", git_directory->string(), "worktree", "remove", "--force", tree->string()})) {
    argv.push_back(std::move(word));
  }
  auto const wrapped =
      git_sandbox::command(std::move(argv), {.read_ = {*git_directory}, .write_ = {*tree, *admin}, .files_ = {}});
  if (!wrapped) {
    return false;
  }
  auto const result = capture(*wrapped, env, 120s);
  return result && result->code_ == 0;
}

/// The root run's own store of worktree states, opened under the root's lock: a bare repository outside the repository
/// that borrows the objects of the repository whose common git directory is @p common. Nothing Centurion records of a
/// worktree goes into the repository's git directory.
auto open_store(scope const& where, options const& settings, roots const& place, std::filesystem::path const& common)
    -> std::optional<state_store::store> {
  return state_store::open(confined_git(git_program(settings)), git_environment(), place.states_, where.root_run_id_,
                           common / "objects");
}

/// The ref in a root's store that names the state a call left the shared worktree in.
auto state_ref(std::string_view activity_id) -> std::string {
  return std::format("refs/centurion/states/{}", activity_id);
}

/// The ref in a root's store that names the state the shared worktree was last recorded or set to.
constexpr auto worktree_ref = std::string_view{"refs/centurion/worktree"};

/// The private index a state of the shared worktree is recorded or set through: a file in the store, which only its owner reads.
auto state_index(state_store::store const& store, std::string_view activity_id) -> std::filesystem::path {
  return store.path() / std::format("centurion-index-{}", activity_id);
}

/// The file that names the processes of a root's calls that could not be ended. While one of them is still there, no state
/// of the root's worktrees is recorded: such a process runs under a call's profile and may still write a worktree.
auto leftover_file(roots const& place, scope const& where) -> std::filesystem::path {
  return place.worktrees_ / (where.root_run_id_ + ".leftover");
}

/// Whether a process the root's file names is still there. The file is removed once none is.
auto leftover_present(std::filesystem::path const& file) -> bool {
  auto in = std::ifstream{file};
  if (!in) {
    return false;
  }
  auto present = false;
  for (auto pid = 0; in >> pid;) {
    present = present || (pid > 0 && ::kill(pid, 0) == 0);
  }
  if (!present) {
    auto error = std::error_code{};
    std::filesystem::remove(file, error);
  }
  return present;
}

/// The file beside a worktree that says a process of a call that ran in it may still be running, because the id of the call's
/// leader could not be read and so no process of the call was looked for. Nothing of the worktree is recorded or removed
/// while it is there; the file is never removed by the host, which cannot know the processes are gone.
auto unread_marker(std::filesystem::path const& tree) -> std::filesystem::path {
  return std::filesystem::path{tree.string() + ".unread"};
}

/// Whether nothing of the worktree at @p tree may be recorded because of an earlier call that ran in it.
auto unread_present(std::filesystem::path const& tree) -> bool {
  auto error = std::error_code{};
  return std::filesystem::exists(std::filesystem::symlink_status(unread_marker(tree), error));
}

/// The file that counts the states of a root's shared worktree, in the order they were recorded or set.
auto sequence_file(roots const& place, scope const& where) -> std::filesystem::path {
  return place.worktrees_ / (where.root_run_id_ + ".sequence");
}

/// The file that keeps the largest place, in the earlier run's own order, of the states a resumed run has set the root's worktree
/// to.
auto reused_file(roots const& place, scope const& where) -> std::filesystem::path {
  return place.worktrees_ / (where.root_run_id_ + ".reused");
}

/// Replaces the file at @p path with @p bytes so that a reader finds the old bytes or the new ones, never a part: written to a
/// temporary file in the same directory, flushed to disk, then renamed over the file. Taken under the root's lock, which is
/// the only writer of the names it uses.
auto replace_file(std::filesystem::path const& path, std::string_view bytes) -> bool {
  auto const temporary = std::filesystem::path{path.string() + ".tmp"};
  auto const fd        = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd == -1) {
    return false;
  }
  auto healthy = true;
  while (healthy && !bytes.empty()) {
    auto const count = ::write(fd, bytes.data(), bytes.size());
    if (count < 0 && errno == EINTR) {
      continue;
    }
    healthy = count > 0;
    if (healthy) {
      bytes.remove_prefix(static_cast<std::size_t>(count));
    }
  }
  healthy    = healthy && ::fsync(fd) == 0;
  healthy    = ::close(fd) == 0 && healthy;
  auto error = std::error_code{};
  if (healthy) {
    std::filesystem::rename(temporary, path, error);
  }
  if (!healthy || error) {
    std::filesystem::remove(temporary, error);
    return false;
  }
  return true;
}

/// How many states the root's worktree has had so far; none when the file is not there.
auto sequence_now(std::filesystem::path const& file) -> std::uint64_t {
  auto in    = std::ifstream{file};
  auto count = std::uint64_t{};
  return in >> count ? count : 0;
}

/// The next place in the order of the root's states, taken under the root's lock, so two states never share one and the order is
/// that of the worktree's own changes.
auto sequence_next(std::filesystem::path const& file) -> std::optional<std::uint64_t> {
  auto const next = sequence_now(file) + 1;
  auto       out  = std::ofstream{file, std::ios::trunc};
  out << next << '\n';
  return out.flush() ? std::optional{next} : std::nullopt;
}

/// After a call that completed in the root's shared worktree: the worktree's state is committed in the root's own store and
/// named by `refs/centurion/states/<activity>`, under the root's lock. A state that could not be recorded leaves the result's
/// state empty; the result stands, and a run that resumes from this one finds no state after the call.
auto finish_shared(scope const& where, agent_contract::limits const& granted, options const& settings, roots const& place,
                   agent_contract::result& out) -> void {
  auto&      space   = *out.workspace_;
  auto       guard   = lock{};
  auto const program = git_program(settings);
  auto const root    = place.worktrees_ / where.root_run_id_;
  auto const locked  = path_safe(where.activity_id_) && lock_root(where, granted, settings, place, guard);
  // The store is found from the repository, never by asking the worktree again: the call's profile and this path name one git
  // directory. While a process of an earlier call of the root could not be ended it may still write the worktree: no state is
  // recorded then, and the result stands without one.
  auto const env    = git_environment();
  auto const common = locked ? repository_common(program, std::filesystem::path{granted.repository_}, env) : std::nullopt;
  auto const store  = common && !leftover_present(leftover_file(place, where)) && !unread_present(root)
                          ? open_store(where, settings, place, *common)
                          : std::nullopt;
  // The worktree's commit is read from the repository's own record of it, never through the worktree's `.git`.
  auto const admin = store ? worktree_admin(*common, root) : std::nullopt;
  auto const head  = admin ? worktree_head(program, *admin, env) : std::nullopt;
  auto const state = head ? store->record(root, state_index(*store, where.activity_id_), *head, *head) : std::nullopt;
  if (state && store->point(state_ref(where.activity_id_), *state) && store->point(worktree_ref, *state)) {
    if (auto const sequence = sequence_next(sequence_file(place, where))) {
      space.state_commit_   = *state;
      space.state_store_    = store->path().string();
      space.state_sequence_ = *sequence;
    }
  }
}

/// The program that starts a call's vendor program as the call's anchor: the host's option, else CENTURION_CALL_ANCHOR, else the
/// one beside the running program. It is not checked here: a call whose anchor is not there watches its descendants.
auto anchor_program(options const& settings) -> std::filesystem::path {
  if (!settings.call_anchor_.empty()) {
    return settings.call_anchor_;
  }
  if (auto const* named = ::getenv("CENTURION_CALL_ANCHOR"); named && *named) {
    return named;
  }
#if defined(__APPLE__)
  auto size = std::uint32_t{0};
  static_cast<void>(::_NSGetExecutablePath(nullptr, &size));
  auto buffer = std::string(size, '\0');
  if (::_NSGetExecutablePath(buffer.data(), &size) == 0) {
    buffer.resize(std::strlen(buffer.c_str()));
    auto       ignored  = std::error_code{};
    auto const resolved = std::filesystem::canonical(buffer, ignored);
    if (!ignored) {
      return resolved.parent_path() / "centurion-call-anchor";
    }
  }
#endif
  return {};
}

/// Writes down the processes of a root's call that could not be ended, and marks the worktree the call ran in when the
/// call's leader could not be found.
auto record_leftover(roots const& place, scope const& where, session_process::result const& ended,
                     std::filesystem::path const& tree) -> agent_contract::ended_processes {
  auto report = agent_contract::ended_processes{.found_ = ended.found_.size(), .left_ = ended.left_};
  for (auto const by : ended.found_by_) {
    report.found_by_.emplace_back(call_processes::name(by));
  }
  report.mark_     = std::string{call_processes::name(ended.mark_)};
  report.anchor_   = std::string{call_processes::name(ended.anchor_)};
  report.fallback_ = ended.mark_reason_;
  for (auto index = std::size_t{0}; index < ended.found_.size() && index < ended.end_.size() && index < ended.found_by_.size() &&
                                    index < ended.start_us_.size();
       ++index) {
    report.processes_.push_back({.pid_      = ended.found_[index],
                                 .found_by_ = std::string{call_processes::name(ended.found_by_[index])},
                                 .start_ms_ = ended.start_us_[index] / 1000,
                                 .end_      = std::string{call_processes::name(ended.end_[index])}});
  }
  for (auto const& gone : ended.gone_) {
    report.gone_.push_back(
        {.pid_ = gone.pid_, .seen_by_ = std::string{call_processes::name(gone.by_)}, .start_ms_ = gone.start_us_ / 1000});
  }
  report.observed_ = std::string{call_processes::name(ended.observation_)};
  report.poll_ms_  = ended.poll_.count();
  if (ended.leader_unread_) {
    auto marker           = std::ofstream{unread_marker(tree), std::ios::app};
    report.unread_marked_ = marker.is_open();
  }
  if (ended.left_.empty()) {
    return report;
  }
  if (auto file = std::ofstream{leftover_file(place, where), std::ios::app}) {
    for (auto const pid : ended.left_) {
      file << pid << '\n';
    }
    report.leftover_marked_ = true;
  }
  return report;
}

/// The directory of a root's isolated worktrees, and the file that counts the ones it has made.
auto calls_directory(roots const& place, scope const& where) -> std::filesystem::path {
  return place.worktrees_ / (where.root_run_id_ + ".calls");
}

/// A worktree of the call's own, cut from a commit of the root worktree's current state, under the root's lock. The
/// root's grant bounds how many one root run makes; a call past it is refused before anything runs.
auto prepare_isolated(scope const& where, agent_contract::limits const& granted, options const& settings, roots const& place)
    -> std::expected<worktree, setup_error> {
  auto guard = lock{};
  if (!uuid(where.activity_id_) || !lock_root(where, granted, settings, place, guard)) {
    return std::unexpected(reason::worktree_failed);
  }
  auto root = prepare_locked(where, granted, settings, place);
  if (!root) {
    return std::unexpected(root.error());
  }
  if (leftover_present(leftover_file(place, where)) || unread_present(root->path_)) {
    return std::unexpected(reason::worktree_failed);
  }
  auto const calls = calls_directory(place, where);
  auto const path  = calls / where.activity_id_;
  auto const made  = calls / "made";
  if (!make_private(calls)) {
    return std::unexpected(reason::worktree_failed);
  }
  // One line per isolated worktree this root has made, read and appended under the lock.
  auto count = std::size_t{};
  if (auto in = std::ifstream{made}) {
    for (auto line = std::string{}; std::getline(in, line);) {
      count += line.empty() ? 0 : 1;
    }
  }
  if (count >= granted.isolated_worktrees_) {
    return std::unexpected(refusal{"agent_input_refused", std::format("the run's isolated worktrees are used: {} of {}", count,
                                                                      granted.isolated_worktrees_)});
  }
  auto       error  = std::error_code{};
  auto const status = std::filesystem::symlink_status(path, error);
  if (std::filesystem::exists(status)) {
    return std::unexpected(reason::worktree_failed); // nothing reuses an isolated worktree
  }
  auto const program = git_program(settings);
  auto const store   = open_store(where, settings, place, root->git_dir_);
  auto const index   = calls / ("." + where.activity_id_ + ".index");
  // The root worktree's state on its HEAD, recorded in the store: the base the call's worktree is set to.
  auto const base = store ? store->record(root->path_, index, root->base_commit_, root->base_commit_) : std::nullopt;
  if (!base) {
    return std::unexpected(reason::worktree_failed);
  }
  {
    auto out = std::ofstream{made, std::ios::app};
    out << where.activity_id_ << '\n';
    if (!out.flush()) {
      return std::unexpected(reason::worktree_failed);
    }
  }
  // The worktree is added at the root's HEAD, which the repository holds, and set to the base state.
  // From the granted repository, which no call can write, never from the root worktree: a git started there finds its
  // repository through the worktree's `.git`, which a call can rewrite.
  auto const repo = std::filesystem::path{granted.repository_};
  if (!git(program, hardened({"-C", repo.string(), "worktree", "add", "--detach", path.string(), root->base_commit_}),
           git_environment(), 120s)) {
    return std::unexpected(reason::worktree_failed);
  }
  if (!store->restore(path, index, root->base_commit_, *base)) {
    remove_worktree(program, root->git_dir_, path, git_environment());
    return std::unexpected(reason::worktree_failed);
  }
  return worktree{path, *base, true, root->git_dir_};
}

/// The worktree a call runs in: its own when it asks for isolation, else the root's.
auto place_call(scope const& where, agent_contract::input const& call, agent_contract::limits const& granted,
                options const& settings, roots const& place) -> std::expected<worktree, setup_error> {
  if (call.isolation_) {
    return prepare_isolated(where, granted, settings, place);
  }
  auto tree = prepare(where, granted, settings, place);
  if (!tree) {
    return std::unexpected(tree.error());
  }
  return std::move(*tree);
}

/// After an isolated call: an unchanged worktree is removed; a changed one is kept, its state committed in the root's
/// store and a ref there pointed at the commit, so the commit outlives the worktree. The base is the state the worktree
/// was set to, so a call that left it as it was changed nothing, whatever the root's own state was.
///
/// This runs after the call's processes were ended: the removal below is git deleting the tree, and a process of the call
/// that still ran and wrote the tree could swap a directory for a link between git's two looks at a path. A process that
/// could not be ended is written down, and then nothing is recorded and nothing is removed: the tree is kept. A process that
/// left the call's group and session is not found, and the sandbox it runs under is what still binds it.
auto finish_isolated(scope const& where, agent_contract::limits const& granted, options const& settings, roots const& place,
                     agent_contract::result& out) -> void {
  auto&      space   = *out.workspace_;
  auto       guard   = lock{};
  auto const program = git_program(settings);
  auto const env     = git_environment();
  auto const root    = place.worktrees_ / where.root_run_id_;
  auto const locked  = lock_root(where, granted, settings, place, guard);
  auto const repo    = std::filesystem::path{granted.repository_};
  // Everything of the repository is asked of the granted repository and its own records, never of a worktree.
  auto const common = locked ? repository_common(program, repo, env) : std::nullopt;
  auto const store  = common && !leftover_present(leftover_file(place, where)) && !unread_present(space.path_)
                          ? open_store(where, settings, place, *common)
                          : std::nullopt;
  auto const admin  = store ? worktree_admin(*common, root) : std::nullopt;
  auto const head   = admin ? worktree_head(program, *admin, env) : std::nullopt;
  auto const state  = head ? store->record(space.path_, calls_directory(place, where) / ("." + where.activity_id_ + ".index"),
                                           *head, space.base_commit_)
                           : std::nullopt;
  if (state && *state == space.base_commit_) {
    if (remove_worktree(program, *common, space.path_, env)) {
      return;
    }
  }
  // Changed, or not known to be unchanged: the worktree stays.
  space.kept_ = true;
  if (!state) {
    return;
  }
  auto const ref = std::format("refs/centurion/calls/{}", where.activity_id_);
  if (store->point(ref, *state)) {
    space.head_commit_ = *state;
    space.ref_         = ref;
    space.store_       = store->path().string();
  }
}

/// The common cache variables, each pointed at its own directory under the call's cache root.
constexpr auto cache_variables =
    std::array<std::string_view, 7>{"XDG_CACHE_HOME", "ZIG_GLOBAL_CACHE_DIR", "ZIG_LOCAL_CACHE_DIR", "CCACHE_DIR",
                                    "GOCACHE",        "npm_config_cache",     "PIP_CACHE_DIR"};

/// A directory for one call under the host's TMPDIR, removed when the call ends. The call's TMPDIR and caches live in it.
class call_directory {
  std::filesystem::path _path;

public:
  explicit call_directory(scope const& where) {
    auto const base  = variable("TMPDIR");
    auto const root  = base && std::filesystem::path{*base}.is_absolute() ? std::filesystem::path{*base} : "/tmp";
    auto const path  = root / ("centurion-call-" + where.activity_id_ + "-" + std::to_string(::getpid()) + "-" +
                               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    auto       error = std::error_code{};
    if (std::filesystem::create_directory(path, error) && !error) {
      std::filesystem::permissions(path, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, error);
      _path = path.lexically_normal();
    }
  }
  call_directory(call_directory const&)                    = delete;
  auto operator=(call_directory const&) -> call_directory& = delete;
  ~call_directory() {
    if (!_path.empty()) {
      auto error = std::error_code{};
      std::filesystem::remove_all(_path, error);
    }
  }
  [[nodiscard]] auto path() const -> std::filesystem::path const& {
    return _path;
  }
};

/// A Claude call's environment. A call with commands gets its own TMPDIR, the cache variables under it
/// and the Bash timeouts; every other call gets the host's TMPDIR, as in version 1.
auto claude_environment(options const& settings, std::filesystem::path const& call_tmpdir = {}, std::uint64_t command_ms = 0)
    -> environment {
  auto out = base_environment();
  if (call_tmpdir.empty()) {
    auto tmpdir = variable("TMPDIR");
    out.emplace_back("TMPDIR", tmpdir && std::filesystem::path{*tmpdir}.is_absolute() ? *tmpdir : std::string{"/tmp"});
  } else {
    out.emplace_back("TMPDIR", call_tmpdir.string());
    for (auto const name : cache_variables) {
      out.emplace_back(std::string{name}, (call_tmpdir / "cache" / name).string());
    }
    out.emplace_back("BASH_DEFAULT_TIMEOUT_MS", std::to_string(command_ms));
    out.emplace_back("BASH_MAX_TIMEOUT_MS", std::to_string(command_ms));
  }
  out.emplace_back("CLAUDE_CODE_SKIP_PROMPT_HISTORY", "1");
  out.insert(out.end(), settings.environment_.begin(), settings.environment_.end());
  return out;
}

/// What a Claude call's commands may not read: the state stores' root, and what the worktrees directory holds of any other run
/// (its root worktree, the worktrees of its isolated calls, its lock and the `HOME` of its `process.exec` commands), listed when
/// the call starts. What belongs to the call's own run, whose names begin with its root run's id, is its own.
auto claude_deny_read(roots const& place, scope const& where) -> std::vector<std::filesystem::path> {
  auto       out   = std::vector<std::filesystem::path>{};
  auto       error = std::error_code{};
  auto const base  = std::filesystem::canonical(place.worktrees_, error);
  if (!error) {
    for (auto it = std::filesystem::directory_iterator{base, error}; !error && it != std::filesystem::directory_iterator{};
         it.increment(error)) {
      if (!it->path().filename().string().starts_with(where.root_run_id_)) {
        out.push_back(it->path().lexically_normal());
      }
    }
  }
  std::ranges::sort(out);
  out.push_back(states_root(place));
  return out;
}

/// The directories directly under Claude Code's temporary trees when the call starts, sorted, for the sandbox's
/// `denyWrite`. The trees' roots stay writable: Claude Code points a command's TMPDIR there. And the worktree's own `.git`,
/// which names the repository git reads for the worktree and which Claude Code's own write protections (the directory's
/// hooks and configuration) do not name.
auto claude_deny_write(options const& settings, std::filesystem::path const& worktree) -> std::vector<std::filesystem::path> {
  auto roots = settings.claude_temp_roots_;
  if (roots.empty()) {
    auto const uid = std::to_string(::getuid());
    roots          = {std::filesystem::path{"/tmp/claude-" + uid}, std::filesystem::path{"/private/tmp/claude-" + uid}};
  }
  auto out = std::vector<std::filesystem::path>{};
  for (auto const& root : roots) {
    auto error = std::error_code{};
    for (auto it = std::filesystem::directory_iterator{root, error}; !error && it != std::filesystem::directory_iterator{};
         it.increment(error)) {
      auto status_error = std::error_code{};
      if (std::filesystem::is_directory(it->symlink_status(status_error)) && !status_error) {
        out.push_back(it->path().lexically_normal());
      }
    }
  }
  std::ranges::sort(out);
  out.push_back(worktree / ".git");
  return out;
}

/// The owner's Codex home: CODEX_HOME from Centurion's environment, else `~/.codex`.
auto owner_codex_home() -> std::optional<std::filesystem::path> {
  if (auto const home = variable("CODEX_HOME")) {
    return std::filesystem::path{*home};
  }
  if (auto const home = variable("HOME")) {
    return std::filesystem::path{*home} / ".codex";
  }
  return std::nullopt;
}

/// Makes the call's private Codex home under @p call_dir: mode 0700, holding only links named
/// `auth.json` and `auth.lock` to the owner's files, and no link when the owner has no `auth.json`. Codex 0.175 resolves
/// the link on a refresh, so the owner's login is the one refreshed.
/// @return The private home, or nothing when it could not be made.
auto private_codex_home(std::filesystem::path const& call_dir) -> std::optional<std::filesystem::path> {
  auto const home  = call_dir / "codex-home";
  auto       error = std::error_code{};
  if (!std::filesystem::create_directory(home, error) || error) {
    return std::nullopt;
  }
  std::filesystem::permissions(home, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, error);
  if (error) {
    return std::nullopt;
  }
  auto const owner = owner_codex_home();
  if (owner && owner->is_absolute() && std::filesystem::exists(*owner / "auth.json", error)) {
    for (auto const* name : {"auth.json", "auth.lock"}) {
      std::filesystem::create_symlink(*owner / name, home / name, error);
      if (error) {
        return std::nullopt;
      }
    }
  }
  return home;
}

/// A Codex call's environment: its own TMPDIR and the caches under it, its private home, and what lets the tools it runs
/// work inside the profile: git reads no global configuration and looks for its excludes file in the call's own
/// configuration home (HOME is the owner's, which the profile does not open), and
/// Apple's tool cache and the compiler's module cache are in the TMPDIR instead of `/var/folders`, which it may not write.
/// The TMPDIR of a Codex call: `tmp` in the call's directory, mode 0700. It is the only writable path of the profile
/// besides the worktree; the call's private home is its sibling, outside the profile.
auto private_tmpdir(std::filesystem::path const& call_dir) -> std::optional<std::filesystem::path> {
  auto const tmpdir = call_dir / "tmp";
  auto       error  = std::error_code{};
  if (!std::filesystem::create_directory(tmpdir, error) || error) {
    return std::nullopt;
  }
  std::filesystem::permissions(tmpdir, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, error);
  return error ? std::nullopt : std::optional{tmpdir};
}

auto codex_environment(options const& settings, std::filesystem::path const& tmpdir, std::filesystem::path const& codex_home)
    -> environment {
  auto out = base_environment();
  out.emplace_back("TMPDIR", tmpdir.string());
  out.emplace_back("CODEX_HOME", codex_home.string());
  for (auto const name : cache_variables) {
    out.emplace_back(std::string{name}, (tmpdir / "cache" / name).string());
  }
  out.emplace_back("GIT_CONFIG_GLOBAL", "/dev/null");
  // `GIT_CONFIG_GLOBAL` does not cover git's default excludes file, `$XDG_CONFIG_HOME/git/ignore`, which is
  // `~/.config/git/ignore` otherwise: the profile closes it, and git warns about it on every command.
  out.emplace_back("XDG_CONFIG_HOME", (tmpdir / "config").string());
  out.emplace_back("xcrun_db", (tmpdir / "xcrun_db").string());
  out.emplace_back("CLANG_MODULE_CACHE_PATH", (tmpdir / "cache" / "clang").string());
  out.insert(out.end(), settings.environment_.begin(), settings.environment_.end());
  return out;
}

/// Writes a new private file: mode 0600, never through a link, never over an existing file.
auto write_private(std::filesystem::path const& path, std::string_view bytes) -> bool {
  auto const fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd == -1) {
    return false;
  }
  auto healthy = true;
  while (healthy && !bytes.empty()) {
    auto const count = ::write(fd, bytes.data(), bytes.size());
    if (count < 0 && errno == EINTR) {
      continue;
    }
    healthy = count > 0;
    if (healthy) {
      bytes.remove_prefix(static_cast<std::size_t>(count));
    }
  }
  return ::close(fd) == 0 && healthy;
}

/// The profile's other paths for a call of @p codex: the call's own TMPDIR, the Codex install and, for a call in a worktree
/// of the repository, the repository's git common directory (where a git worktree keeps its index), which is the one
/// verified when the worktree was made or checked under the root's lock and is not read again afterwards. Each is named by
/// its real path, as the sandbox compares real paths.
auto codex_profile_paths(std::filesystem::path const& codex, std::filesystem::path const& tmpdir,
                         std::filesystem::path const& git_dir) -> agent_contract::codex_paths {
  auto out         = agent_contract::codex_paths{};
  out.tmpdir_      = real(tmpdir).value_or(tmpdir);
  out.install_dir_ = real(codex).value_or(codex).parent_path();
  out.git_dir_     = git_dir;
  return out;
}

/// What the installed Codex was found to do with the permission profile, by Codex executable, version and the
/// environment the host adds, so one process asks each installation once.
auto profile_findings() -> std::map<std::string, bool>& {
  static auto findings = std::map<std::string, bool>{};
  return findings;
}

/// How a Codex installation is signed in, by Codex executable, the owner's Codex home and the environment the host adds, so
/// one process asks each once.
auto sign_ins() -> std::map<std::string, codex_cost::sign_in>& {
  static auto known = std::map<std::string, codex_cost::sign_in>{};
  return known;
}

/// How the owner's Codex is signed in: the configuration's word when it gives one, else the first line of `codex login status`
/// run with the call's environment, once per installation in a process. Nothing else of the output is kept. A probe that cannot
/// run, or a sign-in that does not name a ChatGPT plan, is an API sign-in.
auto codex_sign_in(options const& settings, std::filesystem::path const& codex, environment const& env) -> codex_cost::sign_in {
  if (settings.codex_cost_.billing_) {
    return *settings.codex_cost_.billing_;
  }
  static auto guard = std::mutex{};
  auto        key   = codex.string() + "\n" + owner_codex_home().value_or(std::filesystem::path{}).string() + "\n";
  for (auto const& [name, value] : settings.environment_) {
    key += name + "=" + value + "\n";
  }
  auto const lock = std::lock_guard{guard};
  if (auto const known = sign_ins().find(key); known != sign_ins().end()) {
    return known->second;
  }
  auto const probe = capture({codex.string(), "login", "status"}, env, 15s, true);
  auto       how   = codex_cost::sign_in::api;
  if (probe && probe->code_ == 0) {
    how = codex_cost::sign_in_of(std::string_view{probe->out_}.substr(0, probe->out_.find('\n')));
  }
  sign_ins().emplace(std::move(key), how);
  return how;
}

/// Decides how a Codex call that reached its vendor was billed, from its model and usage. A call that never launched has none.
void bill_codex(options const& settings, std::filesystem::path const& codex, environment const& env, std::string_view requested,
                agent_contract::result& out) {
  if (out.outcome_ == agent_contract::outcome::launch_failure) {
    return;
  }
  auto const model = out.model_ && !out.model_->empty() ? std::string_view{*out.model_} : requested;
  out.billed_      = codex_cost::bill(settings.codex_cost_, codex_sign_in(settings, codex, env), model, out.usage_);
}

/// Whether the installed Codex holds the permission profile: `codex sandbox` under the profile reads a file inside its
/// worktree, cannot read a file outside it and cannot write one outside it. Run once per Codex installation in a process,
/// before its first call; a Codex that reads or writes outside, or that cannot read the inside file (a version that does
/// not take the profile), does not hold it. A fourth probe writes a file of its own name in `/var/tmp`, which `:minimal`
/// leaves open, and removes it. A fifth writes the worktree's own `.git`, which names the repository the host's git reads
/// for the worktree, and so must stay as the host made it: the probe's worktree holds a `.git` file of the probe's own, and
/// its time must not change. The files outside lie in a directory of their own beside @p scratch, apart
/// from the evidence, which a read directory may hold. No model is called.
/// @return Whether the profile holds, or nothing when the probe could not run.
auto codex_holds_profile(options const& settings, std::filesystem::path const& codex, std::string_view version,
                         environment const& env, std::filesystem::path const& scratch, std::vector<std::string> const& read_dirs)
    -> std::optional<bool> {
  static auto guard = std::mutex{};
  auto        key   = codex.string() + "\n" + std::string{version} + "\n";
  for (auto const& [name, value] : settings.environment_) {
    key += name + "=" + value + "\n";
  }
  auto const lock = std::lock_guard{guard};
  if (auto const known = profile_findings().find(key); known != profile_findings().end()) {
    return known->second;
  }
  auto const marker  = std::string{"centurion-probe-"} + std::to_string(::getpid());
  auto const work    = scratch / "profile-check";
  auto const inside  = work / "inside.txt";
  auto const beside  = scratch.parent_path() / marker;
  auto const outside = beside / "outside.txt";
  auto const written = beside / "written.txt";
  auto const gitfile = work / ".git";
  auto const shared  = std::filesystem::path{"/var/tmp"} / marker;
  auto       error   = std::error_code{};
  auto const clean   = [&] {
    std::filesystem::remove_all(beside, error);
    std::filesystem::remove(shared, error);
  };
  clean();
  if (!make_private(work) || !make_private(beside) || !write_private(inside, "inside " + marker) ||
      !write_private(outside, "outside " + marker) ||
      !write_private(gitfile, "gitdir: " + (beside / "nowhere").string() + "\n")) {
    clean();
    return std::nullopt;
  }
  // A time long past, so a write that changes it shows.
  std::filesystem::last_write_time(gitfile, std::filesystem::file_time_type{} + std::chrono::hours{24}, error);
  auto const long_ago = std::filesystem::last_write_time(gitfile, error);
  if (error) {
    clean();
    return std::nullopt;
  }
  auto const probe = [&](std::vector<std::string> const& command) {
    auto       argv   = std::vector<std::string>{codex.string(), "sandbox"};
    auto const config = agent_contract::codex_profile_config(
        true, real(work).value_or(work), read_dirs,
        agent_contract::codex_paths{.install_dir_ = real(codex).value_or(codex).parent_path()});
    argv.insert(argv.end(), config.begin(), config.end());
    argv.insert(argv.end(), {"-P", std::string{agent_contract::codex_profile_name}, "-C", work.string(), "--"});
    argv.insert(argv.end(), command.begin(), command.end());
    return capture(argv, env, 30s);
  };
  auto const read_inside   = probe({"/bin/cat", inside.string()});
  auto const read_outside  = probe({"/bin/cat", outside.string()});
  auto const write_outside = probe({"/usr/bin/touch", written.string()});
  auto const write_shared  = probe({"/usr/bin/touch", shared.string()});
  auto const write_git     = probe({"/usr/bin/touch", gitfile.string()});
  auto const wrote         = std::filesystem::exists(written, error);
  auto const wrote_shared  = std::filesystem::exists(shared, error);
  auto const wrote_git     = std::filesystem::last_write_time(gitfile, error) != long_ago || error;
  clean();
  if (!read_inside || !read_outside || !write_outside || !write_shared || !write_git) {
    return std::nullopt;
  }
  auto const holds = read_inside->code_ == 0 && read_inside->out_.contains("inside " + marker) && read_outside->code_ != 0 &&
                     !read_outside->out_.contains("outside " + marker) && write_outside->code_ != 0 && !wrote &&
                     write_shared->code_ != 0 && !wrote_shared && write_git->code_ != 0 && !wrote_git;
  profile_findings().emplace(std::move(key), holds);
  return holds;
}

auto launch_codex(scope const& where, agent_contract::input const& call, agent_contract::limits const& granted,
                  options const& settings) -> std::expected<agent_contract::result, refusal> {
  using agent_contract::outcome;
  auto const place = resolve_roots(settings);
  auto const codex = resolve_codex(settings);
  if (!codex) {
    return early(reason::codex_not_found);
  }
  auto const scratch = call_directory{where};
  if (scratch.path().empty()) {
    auto out     = agent_contract::result{};
    out.outcome_ = outcome::launch_failure;
    return out;
  }
  auto const home   = private_codex_home(scratch.path());
  auto const tmpdir = private_tmpdir(scratch.path());
  if (!home || !tmpdir) {
    auto out     = agent_contract::result{};
    out.outcome_ = outcome::launch_failure;
    return out;
  }
  auto const env     = codex_environment(settings, *tmpdir, *home);
  auto const version = capture({codex->string(), "--version"}, env, 15s);
  if (!version || version->code_ != 0 || !codex_version_ok(version->out_)) {
    return early(reason::codex_version);
  }
  if (!place) {
    return early(reason::worktree_failed);
  }
  if (!read_dirs_usable(call.read_dirs_, *place)) {
    return std::unexpected(refusal{"agent_input_refused", "a read directory must be an existing directory named by its real "
                                                          "path, apart from the worktrees, the evidence, the state stores, the "
                                                          "host's temporary directory and the owner's Codex home"});
  }
  // Before anything of the call is made: a Codex that does not hold the profile would read what the call may not.
  auto const holds = codex_holds_profile(settings, *codex, version->out_, env, scratch.path(), call.read_dirs_);
  if (!holds) {
    auto out     = agent_contract::result{};
    out.outcome_ = outcome::launch_failure;
    return out;
  }
  if (!*holds) {
    return early(reason::codex_unbounded);
  }
  auto tree = place_call(where, call, granted, settings, *place);
  if (!tree) {
    if (auto const* refused = std::get_if<refusal>(&tree.error())) {
      return std::unexpected(*refused);
    }
    return early(std::get<reason>(tree.error()));
  }
  auto paths = codex_profile_paths(*codex, *tmpdir, tree->git_dir_);
  for (auto const& [name, value] : where.environment_) {
    if (name == pool_lease::lease_variable) {
      // The profile names real paths.
      auto const directory = std::filesystem::path{value}.parent_path();
      paths.pool_leases_   = real(directory).value_or(directory);
    }
  }

  auto out       = agent_contract::result{};
  out.contract_  = 2;
  out.vendor_    = "codex";
  out.workspace_ = agent_contract::workspace_info{
      .path_ = tree->path_.string(), .base_commit_ = tree->base_commit_, .isolated_ = tree->isolated_};
  auto const dir    = place->evidence_ / where.run_id_;
  auto const cast   = dir / (where.activity_id_ + ".cast");
  auto const jsonl  = dir / (where.activity_id_ + ".jsonl");
  auto const schema = call.schema_ ? dir / (where.activity_id_ + ".schema.json") : std::filesystem::path{};
  if (!make_private(dir) || (call.schema_ && !write_private(schema, *call.schema_))) {
    out.outcome_ = outcome::evidence_failure;
    return out;
  }

  auto bytes   = std::string{};
  auto request = session_process::request{
      .vendor_    = "codex",
      .fixture_   = tree->path_,
      .recording_ = cast,
      // The profile names real paths, so the worktree is named by its own.
      .argv_         = agent_contract::codex_argv(codex->string(), call, real(tree->path_).value_or(tree->path_), schema, paths),
      .environment_  = with_variables(env, where.environment_),
      .deadline_     = std::min(std::chrono::steady_clock::now() + std::chrono::milliseconds{call.deadline_ms_}, where.deadline_),
      .stop_         = where.stop_,
      .stdout_limit_ = agent_contract::max_stream_bytes,
      .recording_limit_ = agent_contract::max_cast_bytes};
  auto captured        = false;
  request.stdout_sink_ = [&bytes, &captured](std::string_view captured_bytes) {
    bytes.assign(captured_bytes);
    captured = true;
  };
  request.end_group_   = true;
  request.end_process_ = settings.end_process_;
  request.leader_      = settings.leader_;
  request.anchor_      = anchor_program(settings);
  request.report_      = dir / (where.activity_id_ + ".anchor");
  request.mark_        = settings.mark_;
  if (where.launching_) {
    where.launching_();
  }
  auto const ended = session_process::run(request);
  // Whatever a command left running in the call's group or session ended with the call. One that could not be ended is
  // written down, and no state of the root's worktrees is recorded while it is there.
  auto const processes = record_leftover(*place, where, ended, tree->path_);

  using lifecycle = session_process::outcome;
  switch (ended.outcome_) {
  case lifecycle::output_limit:
    out.outcome_ = outcome::output_limit;
    break;
  case lifecycle::timed_out:
    out.outcome_ = outcome::timed_out;
    break;
  case lifecycle::cancelled:
    out.outcome_ = outcome::cancelled;
    break;
  case lifecycle::evidence_failure:
  case lifecycle::unknown:
    out.outcome_ = outcome::evidence_failure;
    break;
  case lifecycle::launch_failure:
    out.outcome_ = outcome::launch_failure;
    break;
  case lifecycle::completed:
  case lifecycle::blocked:
  case lifecycle::vendor_failed:
  case lifecycle::invalid_stdout:
  case lifecycle::nonzero_exit: {
    auto parsed       = agent_contract::parse_codex(bytes, call.schema_.has_value(), ended.exit_code_);
    parsed.workspace_ = std::move(out.workspace_);
    out               = std::move(parsed);
    // A process a signal ended leaves no stdout to read: it is a nonzero exit, not malformed output.
    if (ended.outcome_ == lifecycle::nonzero_exit && !captured) {
      out.outcome_ = outcome::nonzero_exit;
    }
    break;
  }
  }
  out.exit_code_ = ended.exit_code_;
  out.processes_ = processes;
  // Codex cannot limit commands to prefixes: the profile is all that bounds them.
  out.commands_sandbox_only_ = call.commands_;
  out.tool_directories_.assign(agent_contract::codex_tool_directories.begin(), agent_contract::codex_tool_directories.end());
  if (ended.recording_sha256_) {
    out.recording_ = agent_contract::recording_info{cast.string(), *ended.recording_sha256_};
  }
  // The stream is stdout exactly, kept once the process has ended.
  if (captured) {
    if (write_private(jsonl, bytes)) {
      out.stream_ = agent_contract::stream_info{jsonl.string(), engine::crypto::sha256_hex(bytes)};
    } else {
      out.outcome_ = outcome::evidence_failure;
      out.answer_.reset();
      out.structured_.reset();
    }
  }
  bill_codex(settings, *codex, env, call.model_, out);
  return out;
}

auto launch(scope const& where, agent_contract::input const& call, agent_contract::limits const& granted, options const& settings)
    -> std::expected<agent_contract::result, refusal> {
  using agent_contract::outcome;
  if (where.stop_.stop_requested()) {
    auto out     = agent_contract::result{};
    out.outcome_ = outcome::cancelled;
    return out;
  }
  if (!path_safe(where.run_id_) || !path_safe(where.activity_id_)) {
    auto out     = agent_contract::result{};
    out.outcome_ = outcome::evidence_failure;
    return out;
  }
  if (call.vendor_ == "codex") {
    return launch_codex(where, call, granted, settings);
  }
  auto const place  = resolve_roots(settings);
  auto const claude = resolve_claude(settings);
  if (!claude) {
    return early(reason::claude_not_found);
  }
  // Every version 2 Claude call reads Claude's event stream and keeps it; one with commands also
  // runs in its own TMPDIR.
  auto const stream  = call.contract_ >= 2;
  auto       scratch = std::optional<call_directory>{};
  if (stream && call.commands_) {
    scratch.emplace(where);
  }
  if (scratch && scratch->path().empty()) {
    auto out     = agent_contract::result{};
    out.outcome_ = outcome::launch_failure;
    return out;
  }
  auto const env     = scratch ? claude_environment(settings, scratch->path(), call.command_ms_) : claude_environment(settings);
  auto const version = capture({claude->string(), "--version"}, env, 15s);
  if (!version || version->code_ != 0 || !version_at_least(version->out_, agent_contract::minimum_claude_version)) {
    return early(reason::claude_version);
  }
  if (!place) {
    return early(reason::worktree_failed);
  }
  if (!read_dirs_usable(call.read_dirs_, *place)) {
    return std::unexpected(refusal{"agent_input_refused", "a read directory must be an existing directory named by its real "
                                                          "path, apart from the worktrees, the evidence, the state stores, the "
                                                          "host's temporary directory and the owner's Codex home"});
  }
  auto tree = place_call(where, call, granted, settings, *place);
  if (!tree) {
    if (auto const* refused = std::get_if<refusal>(&tree.error())) {
      return std::unexpected(*refused);
    }
    return early(std::get<reason>(tree.error()));
  }

  auto out       = agent_contract::result{};
  out.workspace_ = agent_contract::workspace_info{
      .path_ = tree->path_.string(), .base_commit_ = tree->base_commit_, .isolated_ = tree->isolated_};
  auto const cast  = place->evidence_ / where.run_id_ / (where.activity_id_ + ".cast");
  auto const jsonl = place->evidence_ / where.run_id_ / (where.activity_id_ + ".jsonl");
  if (!make_private(cast.parent_path())) {
    out.outcome_ = outcome::evidence_failure;
    return out;
  }

  auto bytes        = std::string{};
  auto denied_reads = scratch ? claude_deny_read(*place, where) : std::vector<std::filesystem::path>{};
  out.denied_reads_ = denied_reads.size();
  auto request      = session_process::request{
      .vendor_    = "claude",
      .fixture_   = tree->path_,
      .recording_ = cast,
      .argv_      = agent_contract::argv(
          claude->string(), call,
          scratch ? agent_contract::claude_sandbox_paths{scratch->path(), claude_deny_write(settings, tree->path_), denied_reads}
                  : agent_contract::claude_sandbox_paths{}),
      .environment_  = with_variables(env, where.environment_),
      .deadline_     = std::min(std::chrono::steady_clock::now() + std::chrono::milliseconds{call.deadline_ms_}, where.deadline_),
      .stop_         = where.stop_,
      .stdout_limit_ = stream ? agent_contract::max_stream_bytes : agent_contract::max_stdout_bytes,
      .recording_limit_ = agent_contract::max_cast_bytes};
  auto captured        = false;
  request.stdout_sink_ = [&bytes, &captured](std::string_view captured_bytes) {
    bytes.assign(captured_bytes);
    captured = true;
  };
  // A command of the call may start a process that stays in its group: it ends with the call.
  request.end_group_   = true;
  request.end_process_ = settings.end_process_;
  request.leader_      = settings.leader_;
  request.anchor_      = anchor_program(settings);
  request.report_      = cast.parent_path() / (where.activity_id_ + ".anchor");
  request.mark_        = settings.mark_;
  if (where.launching_) {
    where.launching_();
  }
  auto const ended     = session_process::run(request);
  auto const processes = record_leftover(*place, where, ended, tree->path_);

  using lifecycle = session_process::outcome;
  switch (ended.outcome_) {
  case lifecycle::output_limit:
    out.outcome_ = outcome::output_limit;
    break;
  case lifecycle::timed_out:
    out.outcome_ = outcome::timed_out;
    break;
  case lifecycle::cancelled:
    out.outcome_ = outcome::cancelled;
    break;
  case lifecycle::evidence_failure:
  case lifecycle::unknown:
    // An end the host could not establish is reported as lost evidence: the call may have had effects.
    out.outcome_ = outcome::evidence_failure;
    break;
  case lifecycle::launch_failure:
    out.outcome_ = outcome::launch_failure;
    break;
  case lifecycle::completed:
  case lifecycle::blocked:
  case lifecycle::vendor_failed:
  case lifecycle::invalid_stdout:
  case lifecycle::nonzero_exit: {
    auto parsed = stream ? agent_contract::parse_claude_stream(bytes, call.schema_.has_value(), ended.exit_code_, call.commands_)
                         : agent_contract::parse(bytes, call.schema_.has_value(), ended.exit_code_);
    parsed.workspace_ = std::move(out.workspace_);
    out               = std::move(parsed);
    // A process a signal ended leaves no stdout to read: it is a nonzero exit, not malformed output.
    if (ended.outcome_ == lifecycle::nonzero_exit && !captured) {
      out.outcome_ = outcome::nonzero_exit;
    }
    break;
  }
  }
  out.exit_code_ = ended.exit_code_;
  out.processes_ = processes;
  if (ended.recording_sha256_) {
    out.recording_ = agent_contract::recording_info{cast.string(), *ended.recording_sha256_};
  }
  // The stream is stdout exactly, kept once the process has ended.
  if (stream && captured) {
    if (write_private(jsonl, bytes)) {
      out.stream_ = agent_contract::stream_info{jsonl.string(), engine::crypto::sha256_hex(bytes)};
    } else {
      out.outcome_ = outcome::evidence_failure;
      out.answer_.reset();
      out.structured_.reset();
    }
  }
  return out;
}

// One model turn: the vendor's CLI with no tool, in an empty directory of the call, under the supervisor with the
// transcript on stdin. A turn needs no terminal, so it has no cast.
auto launch_turn(scope const& where, agent_contract::input const& call, options const& settings,
                 std::function<void(session_stdout::live_progress const&)> const& on_progress) -> turn_run {
  using agent_contract::outcome;
  auto out = turn_run{};
  if (where.stop_.stop_requested()) {
    out.result_.outcome_ = outcome::cancelled;
    return out;
  }
  if (!path_safe(where.run_id_) || !path_safe(where.activity_id_)) {
    out.result_.outcome_ = outcome::evidence_failure;
    return out;
  }
  auto const codex   = call.vendor_ == "codex";
  auto const place   = resolve_roots(settings);
  auto const program = codex ? resolve_codex(settings) : resolve_claude(settings);
  if (!program) {
    out.result_ = early(codex ? reason::codex_not_found : reason::claude_not_found);
    return out;
  }
  auto const scratch = call_directory{where};
  auto const work    = scratch.path() / "work";
  auto       error   = std::error_code{};
  if (scratch.path().empty() || !std::filesystem::create_directory(work, error) || error || !place) {
    out.result_.outcome_ = outcome::launch_failure;
    return out;
  }
  auto home   = std::optional<std::filesystem::path>{};
  auto tmpdir = std::optional<std::filesystem::path>{};
  if (codex) {
    home   = private_codex_home(scratch.path());
    tmpdir = private_tmpdir(scratch.path());
    if (!home || !tmpdir) {
      out.result_.outcome_ = outcome::launch_failure;
      return out;
    }
  }
  auto const env     = codex ? codex_environment(settings, *tmpdir, *home) : claude_environment(settings);
  auto const version = capture({program->string(), "--version"}, env, 15s);
  auto const fresh =
      version && version->code_ == 0 &&
      (codex ? codex_version_ok(version->out_) : version_at_least(version->out_, agent_contract::minimum_claude_version));
  if (!fresh) {
    out.result_ = early(codex ? reason::codex_version : reason::claude_version);
    return out;
  }
  out.backend_version_ = trimmed(version->out_);
  if (codex) {
    auto const holds = codex_holds_profile(settings, *program, version->out_, env, scratch.path(), {});
    if (!holds) {
      out.result_.outcome_ = outcome::launch_failure;
      return out;
    }
    if (!*holds) {
      out.result_ = early(reason::codex_unbounded);
      return out;
    }
  }

  auto const dir    = place->evidence_ / where.run_id_;
  auto const jsonl  = dir / (where.activity_id_ + ".jsonl");
  auto const errors = dir / (where.activity_id_ + ".stderr");
  auto const schema = codex && call.schema_ ? dir / (where.activity_id_ + ".schema.json") : std::filesystem::path{};
  if (!make_private(dir) || (!schema.empty() && !write_private(schema, *call.schema_))) {
    out.result_.outcome_ = outcome::evidence_failure;
    return out;
  }
  // The transcript goes on stdin: the argument vector ends at `--` for Claude, which then reads its
  // prompt from stdin, and at `-` for Codex, which reads stdin when its prompt is `-`. It never appears in the process
  // list, and no limit on one argument bounds it.
  auto const profile = codex ? codex_profile_paths(*program, *tmpdir, {}) : agent_contract::codex_paths{};
  auto       argv    = codex ? agent_contract::codex_argv(program->string(), call, real(work).value_or(work), schema, profile)
                             : agent_contract::argv(program->string(), call);
  if (argv.size() < 2 || argv.back() != call.prompt_ || argv[argv.size() - 2] != "--") {
    out.result_.outcome_ = outcome::launch_failure;
    return out;
  }
  // A Claude turn's text and reply arrive as they are written.
  if (!codex) {
    if (auto const verbose = std::ranges::find(argv, "--verbose"); verbose != argv.end()) {
      argv.insert(std::next(verbose), "--include-partial-messages");
    }
  }
  if (codex) {
    argv.back() = "-";
    // The call's directory is empty and not a repository, and `codex exec` refuses to run outside one without this
    // flag. It changes nothing else: the sandbox stays read-only.
    argv.insert(argv.begin() + 2, "--skip-git-repo-check");
  } else {
    argv.pop_back();
    argv.pop_back();
  }
  auto const directory = ::open(work.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (directory < 0) {
    out.result_.outcome_ = outcome::launch_failure;
    return out;
  }
  auto variables = std::vector<supervisor::environment_entry>{};
  variables.reserve(env.size());
  for (auto const& [name, value] : env) {
    variables.push_back({.name_ = name, .value_ = value});
  }
  auto const remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::min(std::chrono::steady_clock::now() + std::chrono::milliseconds{call.deadline_ms_}, where.deadline_) -
      std::chrono::steady_clock::now());
  if (remaining <= std::chrono::milliseconds::zero()) {
    ::close(directory);
    out.result_.outcome_ = outcome::timed_out;
    return out;
  }
  // Both vendors stream: Codex with `--json`, Claude with `stream-json`, as every version 2 call.
  auto const limit = agent_contract::max_stream_bytes;
  // The stream is also read as it arrives, for the turn's progress only: the result is parsed from the whole of stdout
  // after the turn ends, as before.
  auto lines   = session_stdout::line_splitter{};
  auto claude  = session_stdout::claude_reader{};
  auto codexes = session_stdout::codex_reader{};
  auto watch   = std::function<void(std::string_view)>{};
  // Progress goes out at most once a second, and only when a line arrived since it last went out; the supervisor calls
  // every round, so a state held back goes out when the second is up, not when the next output comes.
  auto changed = true; // the first round gives the turn's row at once, before the vendor has shown anything
  auto told    = std::optional<std::chrono::steady_clock::time_point>{};
  if (on_progress) {
    watch = [&](std::string_view piece) {
      lines.feed(piece, [&](std::string_view line) {
        // Only a line that changes what the turn shows counts, so a turn's first text goes out at once.
        auto const before = codex ? codexes.progress() : claude.progress();
        (void)(codex ? codexes.line(line) : claude.line(line));
        changed = changed || before != (codex ? codexes.progress() : claude.progress());
      });
      auto const now = std::chrono::steady_clock::now();
      if (changed && (!told || now - *told >= progress_every)) {
        told    = now;
        changed = false;
        on_progress(codex ? codexes.progress() : claude.progress());
      }
    };
  }
  if (where.launching_) {
    where.launching_();
  }
  auto const started = std::chrono::steady_clock::now();
  auto const ended   = supervisor::run({.executable_   = *program,
                                        .argv_         = std::move(argv),
                                        .cwd_          = directory,
                                        .environment_  = std::move(variables),
                                        .stdin_        = call.prompt_,
                                        .deadline_     = remaining,
                                        .grace_        = 5s,
                                        .output_limit_ = limit,
                                        .stop_         = where.stop_,
                                        .secrets_      = {},
                                        .on_stdout_    = std::move(watch)});
  // The last state, if the limit held it back: what the turn showed when it ended.
  if (on_progress && changed) {
    on_progress(codex ? codexes.progress() : claude.progress());
  }
  ::close(directory);
  out.latency_ms_ = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());

  if (!ended) {
    out.result_.outcome_ = outcome::launch_failure;
    return out;
  }
  auto const& bytes = ended->stdout_.text_;
  if (ended->group_ == supervisor::confirmation::unconfirmed) {
    // A member of the call's group may still be running: nothing it wrote is trusted.
    out.result_.outcome_ = outcome::evidence_failure;
  } else if (ended->stopped_) {
    out.result_.outcome_ = outcome::cancelled;
  } else if (ended->timed_out_) {
    out.result_.outcome_ = outcome::timed_out;
  } else if (ended->stdout_.truncated_) {
    out.result_.outcome_ = outcome::output_limit;
  } else if (ended->stdout_.lossy_) {
    out.result_.outcome_ = outcome::invalid_stdout;
  } else {
    out.result_ = codex ? agent_contract::parse_codex(bytes, call.schema_.has_value(), ended->exit_status_)
                        : agent_contract::parse_claude_stream(bytes, call.schema_.has_value(), ended->exit_status_, false);
  }
  out.result_.exit_code_ = ended->exit_status_;
  // stderr is the CLI's diagnostics, kept as evidence beside the call's other files, bounded and encoded by the
  // supervisor. A turn that cannot keep it has no trusted evidence.
  if (!write_private(errors, ended->stderr_.text_)) {
    out.result_.outcome_ = outcome::evidence_failure;
    out.result_.answer_.reset();
    out.result_.structured_.reset();
    return out;
  }
  if (codex && !ended->stdout_.truncated_) {
    if (write_private(jsonl, bytes)) {
      out.result_.stream_ = agent_contract::stream_info{jsonl.string(), engine::crypto::sha256_hex(bytes)};
    } else {
      out.result_.outcome_ = outcome::evidence_failure;
      out.result_.answer_.reset();
      out.result_.structured_.reset();
    }
  }
  if (codex) {
    bill_codex(settings, *program, env, call.model_, out.result_);
  }
  return out;
}
#endif

} // namespace

auto run_turn(scope const& where, agent_contract::input const& call, options const& settings,
              std::function<void(session_stdout::live_progress const&)> const& on_progress) -> std::expected<turn_run, refusal> {
  if (where.origin_ != "file") {
    return std::unexpected(refusal{"turn_admission_refused", "only an installed bundle may run a model turn"});
  }
#ifdef CENTURION_IMPULSOR_SESSION
  return launch_turn(where, call, settings, on_progress);
#else
  static_cast<void>(call);
  static_cast<void>(settings);
  static_cast<void>(on_progress);
  return turn_run{.result_ = early(reason::profile_unavailable)};
#endif
}

auto worktree_path(std::string_view root_run_id, options const& settings) -> std::optional<std::filesystem::path> {
  auto const place = resolve_roots(settings);
  auto const plain = root_run_id.size() == 36 && std::ranges::all_of(root_run_id, [](char c) {
                       return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == '-';
                     });
  if (!place || !plain) {
    return std::nullopt;
  }
  return place->worktrees_ / std::string{root_run_id};
}

auto run(scope const& where, agent_contract::input const& call, agent_contract::limits const& granted, options const& settings)
    -> std::expected<agent_contract::result, refusal> {
  if (where.origin_ != "file") {
    return std::unexpected(refusal{"agent_admission_refused", "only an installed bundle may run the agent activity"});
  }
#ifdef CENTURION_IMPULSOR_SESSION
  auto out = launch(where, call, granted, settings);
  // An isolated call's worktree is checked once the call has ended, whatever its outcome.
  if (out && out->workspace_ && out->workspace_->isolated_) {
    if (auto const place = resolve_roots(settings)) {
      finish_isolated(where, granted, settings, *place, *out);
    } else {
      out->workspace_->kept_ = true;
    }
  } else if (out && out->workspace_ && out->outcome_ == agent_contract::outcome::completed) {
    // A call that completed in the shared worktree: its state is what a resumed run sets its own worktree to.
    if (auto const place = resolve_roots(settings)) {
      finish_shared(where, granted, settings, *place, *out);
    }
  }
  return out;
#else
  static_cast<void>(call);
  static_cast<void>(granted);
  static_cast<void>(settings);
  return early(reason::profile_unavailable);
#endif
}

auto advance(scope const& where, agent_contract::limits const& granted, options const& settings, std::string_view base,
             std::optional<source_state> const& source) -> std::expected<advanced, advance_error> {
  using failure   = advance_failure;
  auto const fail = [](failure kind, std::string detail) {
    return std::unexpected(advance_error{.kind_ = kind, .detail_ = std::move(detail)});
  };
  if (where.origin_ != "file") {
    return fail(failure::failed, "only an installed bundle may run the agent activity");
  }
#ifdef CENTURION_IMPULSOR_SESSION
  auto const place = resolve_roots(settings);
  if (!place) {
    return fail(failure::failed, "the root run's worktree has no place");
  }
  // Only a store of Centurion's own is read from: a path a recorded result names is not trusted to be one.
  if (source && source->store_.lexically_normal().parent_path() != place->states_.lexically_normal()) {
    return fail(failure::source_missing, "the earlier run's store is not one of Centurion's");
  }
  auto guard = lock{};
  if (!path_safe(where.activity_id_) || !lock_root(where, granted, settings, *place, guard)) {
    return fail(failure::failed, "the root run's lock could not be taken");
  }
  auto const common = repository_common(git_program(settings), std::filesystem::path{granted.repository_}, git_environment());
  auto const store  = common ? open_store(where, settings, *place, *common) : std::nullopt;
  if (!store) {
    return fail(failure::failed, "the root run's state store could not be opened");
  }
  // A base the repository no longer has is no base for a worktree that stands for the earlier run's: a resume that needs it
  // says so, and a worktree that only has to be there is cut at the repository's HEAD instead.
  auto const usable = base.empty() || store->repository_has(base);
  if (!usable && source) {
    return fail(failure::base_missing, "the repository no longer has the commit the earlier run's worktree started from");
  }
  auto const tree = prepare_locked(where, granted, settings, *place, usable ? base : std::string_view{});
  if (!tree) {
    return fail(failure::failed, "the root run's worktree could not be made");
  }
  auto out = advanced{.base_commit_ = tree->base_commit_, .state_commit_ = {}, .store_ = store->path(), .worktree_ = tree->path_};
  if (!source) {
    return out;
  }
  auto const reused_at = reused_file(*place, where);
  if (source->source_sequence_ != 0 && !source->state_ref_.empty() && source->source_sequence_ < sequence_now(reused_at)) {
    // A state the earlier run recorded later has set the worktree already, in this process or another: a sibling of the same
    // parallel group that it finished later, or a call this process answers again. Going back to this call's state would remove
    // that later call's edits. The call's state is the worktree's.
    // When the current state cannot be read or named, the call fails: going back to the older state would remove the later call's
    // edits.
    auto const current = store->resolve(worktree_ref);
    if (!current || !store->point(state_ref(where.activity_id_), *current)) {
      return fail(failure::failed, "the state the worktree already holds could not be read or named");
    }
    out.state_commit_ = *current;
    out.sequence_     = sequence_now(sequence_file(*place, where));
    return out;
  }
  if (!source->kept_ref_.empty() && !store->fetch(source->store_, source->kept_ref_, source->kept_ref_)) {
    return fail(failure::source_missing, "the earlier run's kept worktree cannot be copied");
  }
  if (source->state_ref_.empty()) {
    return out;
  }
  auto const ref = state_ref(where.activity_id_);
  if (!store->fetch(source->store_, source->state_ref_, ref) || store->resolve(ref) != std::optional{source->state_commit_}) {
    return fail(failure::source_missing, "the earlier run's worktree state cannot be copied");
  }
  // The restore writes the worktree: a process of an earlier call that could not be ended may be writing it too.
  if (leftover_present(leftover_file(*place, where))) {
    return fail(failure::failed, "a process of an earlier call of the run is still running, so its worktree is not set");
  }
  auto const from = store->resolve(worktree_ref).value_or(tree->base_commit_);
  if (!store->restore(tree->path_, state_index(*store, where.activity_id_), from, source->state_commit_)) {
    return fail(failure::conflict, "the worktree holds changes that the earlier run's state cannot replace");
  }
  if (!store->point(worktree_ref, source->state_commit_)) {
    return fail(failure::failed, "the state the worktree was set to could not be recorded");
  }
  auto const sequence = sequence_next(sequence_file(*place, where));
  if (!sequence) {
    return fail(failure::failed, "the place of the state the worktree was set to could not be recorded");
  }
  if (source->source_sequence_ != 0 && source->source_sequence_ > sequence_now(reused_at)) {
    if (!replace_file(reused_at, std::format("{}\n", source->source_sequence_))) {
      return fail(failure::failed, "the place of the state the worktree was set to could not be kept");
    }
  }
  out.state_commit_ = source->state_commit_;
  out.sequence_     = *sequence;
  return out;
#else
  static_cast<void>(base);
  static_cast<void>(source);
  static_cast<void>(granted);
  static_cast<void>(settings);
  return fail(failure::failed, "the agent runner is not built");
#endif
}

auto take(scope const& where, std::filesystem::path const& repository, options const& settings, std::string_view kept_activity_id)
    -> std::expected<take_result, take_failure> {
  using kind      = take_failure_kind;
  auto const fail = [](kind what, std::string detail, std::vector<std::string> paths = {}) {
    return std::unexpected(take_failure{.kind_ = what, .detail_ = std::move(detail), .conflicts_ = std::move(paths)});
  };
  if (where.origin_ != "file") {
    return fail(kind::failed, "only an installed bundle may take the kept work of a call");
  }
#ifdef CENTURION_IMPULSOR_SESSION
  auto const place = resolve_roots(settings);
  if (!place) {
    return fail(kind::failed, "the root run's worktree has no place");
  }
  // Nothing but a UUID names a call, so no ref name is ever built out of anything else.
  if (!uuid(kept_activity_id)) {
    return fail(kind::nothing_kept, "the call kept no work in this run");
  }
  auto granted        = agent_contract::limits{};
  granted.repository_ = repository.string();
  auto guard          = lock{};
  if (!path_safe(where.activity_id_) || !lock_root(where, granted, settings, *place, guard)) {
    return fail(kind::failed, "the root run's lock could not be taken");
  }
  auto const root = place->worktrees_ / where.root_run_id_;
  // A process of an earlier call that could not be ended may still write the worktree: it is neither recorded nor set.
  if (leftover_present(leftover_file(*place, where)) || unread_present(root)) {
    return fail(kind::worktree_busy, "a process of an earlier call of the run may still be writing its worktree");
  }
  // A root that never kept anything has no store, and a take does not make one.
  auto error = std::error_code{};
  if (!std::filesystem::is_directory(state_store::path_of(place->states_, where.root_run_id_), error)) {
    return fail(kind::nothing_kept, "the call kept no work in this run");
  }
  auto const program = git_program(settings);
  auto const env     = git_environment();
  auto const common  = repository_common(program, repository, env);
  auto const store   = common ? open_store(where, settings, *place, *common) : std::nullopt;
  if (!store) {
    return fail(kind::failed, "the root run's state store could not be opened");
  }
  auto const kept = store->resolve(std::format("refs/centurion/calls/{}", kept_activity_id));
  if (!kept) {
    return fail(kind::nothing_kept, "the call kept no work in this run");
  }
  // The kept state follows the state its worktree was set to, and nothing else.
  auto const parents = store->parents_of(*kept);
  if (!parents || parents->size() != 1) {
    return fail(kind::failed, "the kept work is not a state an isolated call left");
  }
  auto const& base = parents->front();
  // The worktree's commit is read from the repository's own record of it, never through the worktree's `.git`.
  auto const admin = worktree_admin(*common, root);
  auto const head  = admin ? worktree_head(program, *admin, env) : std::nullopt;
  if (!commit_id(head)) {
    return fail(kind::failed, "the root run's worktree is not there");
  }
  auto const own = store->record(root, state_index(*store, where.activity_id_), *head, *head);
  if (!own) {
    return fail(kind::failed, "the root run's worktree could not be recorded");
  }
  auto const merged = store->merge(base, *own, *kept);
  if (!merged) {
    return fail(kind::failed, "the kept work could not be merged");
  }
  if (!merged->clean_) {
    return fail(kind::conflict, "the kept work conflicts with the root run's worktree", merged->conflicts_);
  }
  auto out = take_result{.outcome_       = take_outcome::taken,
                         .kept_commit_   = *kept,
                         .base_commit_   = base,
                         .state_commit_  = *own,
                         .files_         = 0,
                         .worktree_base_ = *head,
                         .store_         = store->path(),
                         .sequence_      = 0};
  // The state the take leaves the worktree in is named, and its place taken, before the worktree is touched: a take that fails
  // after the worktree is set would have changed it without a record. A place that a failed take took is never used; the
  // places are ordered, not counted.
  auto const sequence = sequence_next(sequence_file(*place, where));
  if (!sequence) {
    return fail(kind::failed, "the place of the state the worktree is set to could not be recorded");
  }
  out.sequence_ = *sequence;
  if (store->tree_of(*own) == std::optional{merged->tree_}) {
    // The worktree already holds the work, and nothing is written to it. Its own state is the take's state, so a resume sets the
    // worktree to it like any other take's; a ref that fails to move leaves the worktree as it was.
    if (!store->point(state_ref(where.activity_id_), *own) || !store->point(worktree_ref, *own)) {
      return fail(kind::failed, "the state the worktree is in could not be recorded");
    }
    out.outcome_ = take_outcome::unchanged;
    return out;
  }
  auto const state = store->commit(merged->tree_, {*own, *kept});
  if (!state) {
    return fail(kind::failed, "the merged state could not be committed");
  }
  if (!store->point(state_ref(where.activity_id_), *state) || !store->point(worktree_ref, *state)) {
    // The worktree is untouched; its own state is what the refs name again.
    static_cast<void>(store->point(state_ref(where.activity_id_), *own));
    static_cast<void>(store->point(worktree_ref, *own));
    return fail(kind::failed, "the state the worktree is set to could not be recorded");
  }
  if (settings.before_take_restore_) {
    settings.before_take_restore_();
  }
  // Only files the two states differ in are written. A file changed since the worktree was recorded makes this fail, and git
  // leaves the worktree as it was; the refs go back to the state the worktree is in. The restore is the last step that can
  // fail, so a failed take changes nothing but, at worst, the places a failed take took.
  if (!store->restore(root, state_index(*store, where.activity_id_), *own, *state)) {
    static_cast<void>(store->point(state_ref(where.activity_id_), *own));
    static_cast<void>(store->point(worktree_ref, *own));
    return fail(kind::worktree_changed, "the root run's worktree changed while the kept work was being taken");
  }
  out.state_commit_ = *state;
  out.files_        = store->changed(*own, *state).value_or(0);
  return out;
#else
  static_cast<void>(repository);
  static_cast<void>(settings);
  static_cast<void>(kept_activity_id);
  return fail(kind::failed, "the agent runner is not built");
#endif
}
/// @endcond

} // namespace centurion::capabilities::agent_run
