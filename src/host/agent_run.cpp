/// @file
/// @brief The agent activity's runner: `claude` resolution, the per-root worktree and one headless call.
module;

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

module centurion.host.agent_run;

import std;
import centurion.host.agent_contract;
#ifdef CENTURION_IMPULSOR_SESSION
import centurion.host.session_process;
#endif

namespace centurion::host::agent_run {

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

namespace {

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
};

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
  return roots{std::move(worktrees), evidence.lexically_normal()};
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

auto claude_environment(options const& settings) -> environment {
  auto out    = base_environment();
  auto tmpdir = variable("TMPDIR");
  out.emplace_back("TMPDIR", tmpdir && std::filesystem::path{*tmpdir}.is_absolute() ? *tmpdir : std::string{"/tmp"});
  out.emplace_back("CLAUDE_CODE_SKIP_PROMPT_HISTORY", "1");
  out.insert(out.end(), settings.environment_.begin(), settings.environment_.end());
  return out;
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
auto capture(std::vector<std::string> const& argv, environment const& env, std::chrono::milliseconds timeout)
    -> std::optional<captured> {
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

auto resolve_claude(options const& settings) -> std::optional<std::filesystem::path> {
  auto explicit_path = settings.claude_.empty() ? std::optional<std::string>{variable("CENTURION_CLAUDE")}
                                                : std::optional<std::string>{settings.claude_.string()};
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
    auto const candidate = (directory / "claude").lexically_normal();
    if (executable(candidate)) {
      return candidate;
    }
  }
  return std::nullopt;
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
};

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

/// The worktree of a run tree: created on first use, verified on later ones, under a lock beside it.
auto prepare(scope const& where, agent_contract::limits const& granted, options const& settings, roots const& place)
    -> std::expected<worktree, reason> {
  auto const program = settings.git_.empty() ? std::filesystem::path{"/usr/bin/git"} : settings.git_;
  auto const env     = git_environment();
  auto const path    = place.worktrees_ / where.root_run_id_;
  auto const repo    = std::filesystem::path{granted.repository_};
  if (!uuid(where.root_run_id_) || !program.is_absolute() || !agent_contract::verify_repository(repo) ||
      !make_private(place.worktrees_)) {
    return std::unexpected(reason::worktree_failed);
  }
  auto guard = lock{};
  if (!guard.acquire(place.worktrees_ / (where.root_run_id_ + ".lock"), where.stop_)) {
    return std::unexpected(reason::worktree_failed);
  }
  auto const expected      = git(program, {"-C", repo.string(), "rev-parse", "--path-format=absolute", "--git-common-dir"}, env);
  auto const expected_real = expected ? real(*expected) : std::nullopt;
  if (!expected_real) {
    return std::unexpected(reason::worktree_failed);
  }
  auto       error  = std::error_code{};
  auto const status = std::filesystem::symlink_status(path, error);
  if (std::filesystem::exists(status)) {
    // Reuse only a real directory that is itself the top of a work tree of this repository.
    auto const found =
        std::filesystem::is_directory(status) && !std::filesystem::is_symlink(status)
            ? git(program, {"-C", path.string(), "rev-parse", "--path-format=absolute", "--git-common-dir", "--show-toplevel"},
                  env)
            : std::nullopt;
    auto const newline = found ? found->find('\n') : std::string::npos;
    if (newline == std::string::npos) {
      return std::unexpected(reason::worktree_failed);
    }
    auto const common = real(found->substr(0, newline));
    auto const top    = real(found->substr(newline + 1));
    if (!common || !top || *top != real(path)) {
      return std::unexpected(reason::worktree_failed);
    }
    if (*common != *expected_real) {
      return std::unexpected(reason::worktree_mismatch);
    }
  } else if (!git(program,
                  {"-c", "core.hooksPath=/dev/null", "-c", "core.symlinks=false", "-c", "core.fsmonitor=false", "-C",
                   repo.string(), "worktree", "add", "--detach", path.string(), "HEAD"},
                  env, 120s)) {
    return std::unexpected(reason::worktree_failed);
  }
  auto const head = git(program, {"-C", path.string(), "rev-parse", "HEAD"}, env);
  if (!head || head->size() != 40 ||
      !std::ranges::all_of(*head, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })) {
    return std::unexpected(reason::worktree_failed);
  }
  return worktree{path, *head};
}

auto launch(scope const& where, agent_contract::input const& call, agent_contract::limits const& granted, options const& settings)
    -> agent_contract::result {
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
  auto const place  = resolve_roots(settings);
  auto const claude = resolve_claude(settings);
  if (!claude) {
    return early(reason::claude_not_found);
  }
  auto const env     = claude_environment(settings);
  auto const version = capture({claude->string(), "--version"}, env, 15s);
  if (!version || version->code_ != 0 || !version_at_least(version->out_, agent_contract::minimum_claude_version)) {
    return early(reason::claude_version);
  }
  if (!place) {
    return early(reason::worktree_failed);
  }
  auto tree = prepare(where, granted, settings, *place);
  if (!tree) {
    return early(tree.error());
  }

  auto out        = agent_contract::result{};
  out.workspace_  = agent_contract::workspace_info{tree->path_.string(), tree->base_commit_};
  auto const cast = place->evidence_ / where.run_id_ / (where.activity_id_ + ".cast");
  if (!make_private(cast.parent_path())) {
    out.outcome_ = outcome::evidence_failure;
    return out;
  }

  auto bytes   = std::string{};
  auto request = session_process::request{
      .vendor_       = "claude",
      .fixture_      = tree->path_,
      .recording_    = cast,
      .argv_         = agent_contract::argv(claude->string(), call),
      .environment_  = env,
      .deadline_     = std::min(std::chrono::steady_clock::now() + std::chrono::milliseconds{call.deadline_ms_}, where.deadline_),
      .stop_         = where.stop_,
      .stdout_limit_ = agent_contract::max_stdout_bytes,
      .recording_limit_ = agent_contract::max_cast_bytes};
  request.stdout_sink_ = [&bytes](std::string_view captured_bytes) { bytes.assign(captured_bytes); };
  auto const ended     = session_process::run(request);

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
    auto parsed       = agent_contract::parse(bytes, call.schema_.has_value(), ended.exit_code_);
    parsed.workspace_ = std::move(out.workspace_);
    out               = std::move(parsed);
    break;
  }
  }
  out.exit_code_ = ended.exit_code_;
  if (ended.recording_sha256_) {
    out.recording_ = agent_contract::recording_info{cast.string(), *ended.recording_sha256_};
  }
  return out;
}
#endif

} // namespace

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
  return launch(where, call, granted, settings);
#else
  static_cast<void>(call);
  static_cast<void>(granted);
  static_cast<void>(settings);
  return early(reason::profile_unavailable);
#endif
}
/// @endcond

} // namespace centurion::host::agent_run
