/// @file
/// @brief A root run's own store of worktree states.
module;

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

module centurion.host.state_store;

import std;

namespace centurion::host::state_store {
namespace {

using environment = std::vector<std::pair<std::string, std::string>>;
using namespace std::chrono_literals;

constexpr auto fixed_path = std::string_view{"/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin"};

auto variable(char const* name) -> std::optional<std::string> {
  if (auto const* value = std::getenv(name); value && *value) {
    return std::string{value};
  }
  return std::nullopt;
}

/// What every git command of the store runs with: no prompt, and neither the user's nor the system's configuration.
auto base_environment() -> environment {
  auto out = environment{};
  for (auto const* name : {"HOME", "USER", "LOGNAME"}) {
    if (auto value = variable(name)) {
      out.emplace_back(name, std::move(*value));
    }
  }
  out.emplace_back("LANG", variable("LANG").value_or("en_US.UTF-8"));
  out.emplace_back("PATH", std::string{fixed_path});
  out.emplace_back("GIT_TERMINAL_PROMPT", "0");
  out.emplace_back("GIT_CONFIG_GLOBAL", "/dev/null");
  out.emplace_back("GIT_CONFIG_NOSYSTEM", "1");
  return out;
}

/// Runs @p argv to completion with its stdout captured, stdin and stderr on /dev/null, and an explicit environment. A helper that
/// outlives its timeout is killed. Only an exit with code 0 is a result.
auto capture(std::vector<std::string> const& argv, environment const& env, std::chrono::milliseconds timeout)
    -> std::optional<std::string> {
  constexpr auto limit = std::size_t{1} << 20U;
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
  ::posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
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
  if (!healthy || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    return std::nullopt;
  }
  return text;
}

auto trimmed(std::string text) -> std::string {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
    text.pop_back();
  }
  return text;
}

auto commit_id(std::optional<std::string> const& text) -> bool {
  return text && text->size() == 40 &&
         std::ranges::all_of(*text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

/// git with the hardened flags: no hooks and no file-system monitor.
auto git_argv(handle const& where, std::vector<std::string> arguments) -> std::vector<std::string> {
  arguments.insert(arguments.begin(), {where.program_.string(), "-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false"});
  return arguments;
}

/// The environment of a command on the store, with the worktree and index when it works on one.
auto store_environment(handle const& where, std::filesystem::path const& worktree = {}, std::filesystem::path const& index = {})
    -> environment {
  auto env = base_environment();
  env.emplace_back("GIT_DIR", where.git_dir_.string());
  if (!worktree.empty()) {
    env.emplace_back("GIT_WORK_TREE", worktree.string());
  }
  if (!index.empty()) {
    env.emplace_back("GIT_INDEX_FILE", index.string());
  }
  for (auto const* who : {"AUTHOR", "COMMITTER"}) {
    env.emplace_back(std::format("GIT_{}_NAME", who), "Centurion");
    env.emplace_back(std::format("GIT_{}_EMAIL", who), "centurion@localhost");
    env.emplace_back(std::format("GIT_{}_DATE", who), "2000-01-01T00:00:00+0000");
  }
  return env;
}

auto on_store(handle const& where, std::vector<std::string> arguments, std::filesystem::path const& worktree = {},
              std::filesystem::path const& index = {}, std::chrono::milliseconds timeout = 120s) -> std::optional<std::string> {
  return capture(git_argv(where, std::move(arguments)), store_environment(where, worktree, index), timeout);
}

/// A name for a private index that no other call of this process uses.
auto index_name(handle const& where) -> std::filesystem::path {
  static std::atomic_uint64_t counter{0};
  return where.git_dir_ / std::format("centurion-index-{}-{}", ::getpid(), counter.fetch_add(1));
}

auto real(std::filesystem::path const& path) -> std::optional<std::filesystem::path> {
  auto error = std::error_code{};
  auto out   = std::filesystem::canonical(path, error);
  if (error) {
    return std::nullopt;
  }
  return out;
}

} // namespace

auto path_of(std::filesystem::path const& worktree) -> std::filesystem::path {
  return worktree.parent_path().parent_path() / "states" / (worktree.filename().string() + ".git");
}

auto state_ref(std::string_view activity_id) -> std::string {
  return std::format("refs/centurion/states/{}", activity_id);
}

auto open(std::filesystem::path const& git_dir, std::filesystem::path const& repository, std::filesystem::path const& git)
    -> std::expected<handle, std::string> {
  if (!git.is_absolute() || !git_dir.is_absolute()) {
    return std::unexpected("the state store and git are absolute paths");
  }
  auto const common =
      capture({git.string(), "-C", repository.string(), "rev-parse", "--path-format=absolute", "--git-common-dir"},
              base_environment(), 30s);
  auto const common_real = common ? real(trimmed(*common)) : std::nullopt;
  if (!common_real) {
    return std::unexpected("the repository's git directory cannot be read");
  }
  auto out   = handle{.git_dir_ = git_dir.lexically_normal(), .program_ = git, .objects_ = *common_real / "objects"};
  auto error = std::error_code{};
  std::filesystem::create_directories(out.git_dir_.parent_path(), error);
  if (error) {
    return std::unexpected("the state store's directory cannot be made");
  }
  ::chmod(out.git_dir_.parent_path().c_str(), 0700);
  if (!std::filesystem::exists(out.git_dir_ / "HEAD", error)) {
    // An empty template: no sample hooks, and nothing of the user's.
    auto const made =
        capture({git.string(), "init", "--bare", "--quiet", "--template=", out.git_dir_.string()}, base_environment(), 30s);
    if (!made) {
      return std::unexpected("the state store cannot be made");
    }
  }
  ::chmod(out.git_dir_.c_str(), 0700);
  std::filesystem::create_directories(out.git_dir_ / "objects" / "info", error);
  std::filesystem::create_directories(out.git_dir_ / "refs", error);
  auto alternates = std::ofstream{out.git_dir_ / "objects" / "info" / "alternates", std::ios::trunc};
  alternates << out.objects_.string() << '\n';
  if (!alternates.flush()) {
    return std::unexpected("the state store's alternates cannot be written");
  }
  return out;
}

auto open_existing(std::filesystem::path const& git_dir, std::filesystem::path const& git) -> std::expected<handle, std::string> {
  auto in   = std::ifstream{git_dir / "objects" / "info" / "alternates"};
  auto line = std::string{};
  if (!git.is_absolute() || !in || !std::getline(in, line) || line.empty()) {
    return std::unexpected("the state store is not there");
  }
  return handle{.git_dir_ = git_dir, .program_ = git, .objects_ = line};
}

auto record(handle const& where, std::filesystem::path const& worktree, std::string_view ref) -> std::optional<recorded> {
  auto const at   = worktree.string();
  auto const head = [&] {
    auto text = capture(git_argv(where, {"-C", at, "rev-parse", "HEAD"}), base_environment(), 30s);
    return text ? std::optional{trimmed(*text)} : std::nullopt;
  }();
  auto const base_tree = [&] {
    auto text = capture(git_argv(where, {"-C", at, "rev-parse", "HEAD^{tree}"}), base_environment(), 30s);
    return text ? std::optional{trimmed(*text)} : std::nullopt;
  }();
  if (!commit_id(head) || !commit_id(base_tree)) {
    return std::nullopt;
  }
  auto const index = index_name(where);
  auto const clear = [&] {
    auto error = std::error_code{};
    std::filesystem::remove(index, error);
  };
  clear();
  auto tree = std::optional<std::string>{};
  if (on_store(where, {"read-tree", *head}, worktree, index).has_value() &&
      on_store(where, {"add", "-A"}, worktree, index).has_value()) {
    if (auto written = on_store(where, {"write-tree"}, worktree, index)) {
      tree = trimmed(*written);
    }
  }
  clear();
  if (!commit_id(tree)) {
    return std::nullopt;
  }
  auto commit = *head;
  if (*tree != *base_tree) {
    auto made = on_store(where, {"commit-tree", "--no-gpg-sign", *tree, "-p", *head, "-m", "Centurion: the state of a worktree"});
    if (!made || !commit_id(std::optional{trimmed(*made)})) {
      return std::nullopt;
    }
    commit = trimmed(*made);
  }
  if (!on_store(where, {"update-ref", std::string{ref}, commit})) {
    return std::nullopt;
  }
  return recorded{.base_commit_ = *head, .state_commit_ = std::move(commit), .ref_ = std::string{ref}};
}

auto fetch(handle const& into, std::filesystem::path const& from, std::string_view ref) -> bool {
  auto const spec = std::format("+{}:{}", ref, ref);
  return on_store(into, {"fetch", "--quiet", "--no-tags", from.string(), spec}).has_value();
}

auto has_commit(handle const& where, std::string_view commit) -> bool {
  auto env = base_environment();
  env.emplace_back("GIT_DIR", where.objects_.parent_path().string());
  return capture(git_argv(where, {"cat-file", "-e", std::format("{}^{{commit}}", commit)}), env, 30s).has_value();
}

auto add_worktree(handle const& where, std::filesystem::path const& repository, std::filesystem::path const& path,
                  std::string_view base) -> bool {
  return capture(git_argv(where, {"-C", repository.string(), "worktree", "add", "--detach", path.string(), std::string{base}}),
                 base_environment(), 120s)
      .has_value();
}

auto restore(handle const& where, std::filesystem::path const& worktree, std::string_view base, std::string_view state) -> bool {
  auto const index = index_name(where);
  auto const clear = [&] {
    auto error = std::error_code{};
    std::filesystem::remove(index, error);
  };
  clear();
  auto const done =
      on_store(where, {"read-tree", std::string{base}}, worktree, index).has_value() &&
      on_store(where, {"update-index", "-q", "--refresh"}, worktree, index).has_value() &&
      on_store(where, {"read-tree", "-m", "-u", std::string{base}, std::string{state}}, worktree, index).has_value();
  clear();
  return done;
}

} // namespace centurion::host::state_store
