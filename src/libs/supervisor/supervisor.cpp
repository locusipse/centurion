/// @file
/// @brief The supervisor: fork, poll, signal, reap.
module;

#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

module centurion.supervisor;

import std;

namespace centurion::supervisor {
namespace {

using clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto tick          = 10ms;   // the longest sleep: how late a deadline, a stop or a reap is noticed
constexpr auto kill_window   = 5000ms; // SIGKILL is repeated for this long, then the group is called unconfirmed
constexpr auto kill_interval = 50ms;
constexpr auto drain_window  = 100ms; // pipes are read this long after the group is gone
constexpr auto read_size     = std::size_t{64U * 1024U};

/// Owns one descriptor.
class descriptor {
  int _fd{-1};

public:
  descriptor() = default;
  explicit descriptor(int fd) : _fd(fd) {
  }
  descriptor(const descriptor&)                    = delete;
  auto operator=(const descriptor&) -> descriptor& = delete;
  descriptor(descriptor&& other) noexcept : _fd(std::exchange(other._fd, -1)) {
  }
  auto operator=(descriptor&& other) noexcept -> descriptor& {
    if (this != &other) {
      reset();
      _fd = std::exchange(other._fd, -1);
    }
    return *this;
  }
  ~descriptor() {
    reset();
  }
  [[nodiscard]] auto get() const noexcept -> int {
    return _fd;
  }
  [[nodiscard]] auto open() const noexcept -> bool {
    return _fd >= 0;
  }
  auto reset() noexcept -> void {
    if (_fd >= 0) {
      ::close(_fd);
      _fd = -1;
    }
  }
};

struct pipe_ends {
  descriptor read_;
  descriptor write_;
};

/// A close-on-exec pipe whose ends are numbered 3 or more, so the child's `dup2` onto 0, 1 and 2 never lands on one.
auto make_pipe() -> std::optional<pipe_ends> {
  auto raw = std::array<int, 2>{-1, -1};
  if (::pipe(raw.data()) != 0) {
    return std::nullopt;
  }
  auto ends = pipe_ends{};
  for (std::size_t index = 0U; index < 2U; ++index) {
    const int moved = ::fcntl(raw.at(index), F_DUPFD_CLOEXEC, 3);
    ::close(raw.at(index));
    if (moved < 0) {
      return std::nullopt;
    }
    (index == 0U ? ends.read_ : ends.write_) = descriptor{moved};
  }
  return ends;
}

auto set_nonblocking(int fd) noexcept -> bool {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

/// Keeps a write to a pipe whose reader has gone from raising SIGPIPE in the caller's process.
class sigpipe_guard {
#ifndef F_SETNOSIGPIPE
  sigset_t _saved{};
  sigset_t _pipe{};
  bool     _blocked{false};
#endif

public:
  explicit sigpipe_guard([[maybe_unused]] int fd) {
#ifdef F_SETNOSIGPIPE
    ::fcntl(fd, F_SETNOSIGPIPE, 1);
#else
    sigemptyset(&_pipe);
    sigaddset(&_pipe, SIGPIPE);
    _blocked = ::pthread_sigmask(SIG_BLOCK, &_pipe, &_saved) == 0;
#endif
  }
  sigpipe_guard(const sigpipe_guard&)                    = delete;
  auto operator=(const sigpipe_guard&) -> sigpipe_guard& = delete;

  /// Drops a SIGPIPE a failed write left pending on this thread.
  auto clear() noexcept -> void {
#ifndef F_SETNOSIGPIPE
    if (_blocked) {
      const auto none = ::timespec{};
      while (::sigtimedwait(&_pipe, nullptr, &none) > 0) {
      }
    }
#endif
  }

  ~sigpipe_guard() {
#ifndef F_SETNOSIGPIPE
    if (_blocked) {
      clear();
      ::pthread_sigmask(SIG_SETMASK, &_saved, nullptr);
    }
#endif
  }
};

/// Everything the child needs, built before the fork so the child allocates nothing.
struct child_plan {
  const char*  executable_;
  char* const* argv_;
  char* const* envp_;
  int          stdin_fd_;
  int          stdout_fd_;
  int          stderr_fd_;
  int          cwd_fd_;
  int          status_fd_;
  bool         keep_cwd_;
};

auto write_errno(int fd, int value) noexcept -> void {
  const auto* cursor    = reinterpret_cast<const char*>(&value);
  auto        remaining = sizeof(value);
  while (remaining > 0U) {
    const auto written = ::write(fd, cursor, remaining);
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written <= 0) {
      return;
    }
    cursor += written;
    remaining -= static_cast<std::size_t>(written);
  }
}

/// Closes every descriptor above stderr except `keep` and `kept`, which may be -1. Relying on every opener in the process to have
/// set close-on-exec is not a boundary; closing them here is. Async-signal-safe and allocation-free.
auto close_inherited(int keep, int kept) noexcept -> void {
  auto limit   = ::rlimit{};
  auto ceiling = long{4096};
  if (::getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY) {
    ceiling = static_cast<long>(limit.rlim_cur);
  }
  ceiling = std::min(ceiling, long{1} << 16U); // an absurd ceiling must not make this a very long loop
  for (long fd = STDERR_FILENO + 1; fd < ceiling; ++fd) {
    if (static_cast<int>(fd) != keep && static_cast<int>(fd) != kept) {
      ::close(static_cast<int>(fd));
    }
  }
}

/// Runs in the forked child. Only async-signal-safe calls, and nothing allocates.
[[noreturn]] auto run_child(const child_plan& plan) noexcept -> void {
  ::setsid(); // a session and group of its own, so a signal to the group reaches the whole tree

  // Default dispositions and an empty mask both survive `execve`. The host may ignore SIGPIPE, and a command that
  // inherited that would see EPIPE where a pipeline expects to die; a blocked SIGTERM would make the deadline a no-op.
  struct sigaction action = {};
  action.sa_handler       = SIG_DFL;
  sigemptyset(&action.sa_mask);
  for (int number = 1; number < NSIG; ++number) {
    if (number != SIGKILL && number != SIGSTOP) {
      ::sigaction(number, &action, nullptr);
    }
  }
  auto none = sigset_t{};
  sigemptyset(&none);
  ::pthread_sigmask(SIG_SETMASK, &none, nullptr);

  if (::dup2(plan.stdin_fd_, STDIN_FILENO) < 0 || ::dup2(plan.stdout_fd_, STDOUT_FILENO) < 0 ||
      ::dup2(plan.stderr_fd_, STDERR_FILENO) < 0 || ::fchdir(plan.cwd_fd_) != 0) {
    write_errno(plan.status_fd_, errno);
    ::_exit(127);
  }
  if (plan.keep_cwd_ && ::fcntl(plan.cwd_fd_, F_SETFD, 0) != 0) {
    write_errno(plan.status_fd_, errno);
    ::_exit(127);
  }
  close_inherited(plan.status_fd_, plan.keep_cwd_ ? plan.cwd_fd_ : -1);

  // Resource ceilings would be applied here, after the descriptor sweep and before `execve`: lowering
  // RLIMIT_NOFILE earlier would shrink the range the sweep walks. Nothing is applied by this library.

  ::execve(plan.executable_, plan.argv_, plan.envp_);
  write_errno(plan.status_fd_, errno);
  ::_exit(127);
}

/// The pointer array `execve` wants, over strings that outlive it.
auto pointers(std::vector<std::string>& strings) -> std::vector<char*> {
  auto result = std::vector<char*>{};
  result.reserve(strings.size() + 1U);
  for (auto& entry : strings) {
    result.push_back(entry.data());
  }
  result.push_back(nullptr);
  return result;
}

auto has_nul(std::string_view text) noexcept -> bool {
  return text.contains('\0');
}

auto validate(const request& call) -> std::optional<error> {
  const auto refuse = [](std::string message) {
    return std::optional<error>{error{.code_ = error_code::invalid_request, .message_ = std::move(message)}};
  };
  const auto executable = call.executable_.native();
  if (!call.executable_.is_absolute() || has_nul(executable)) {
    return refuse("the executable must be an absolute path");
  }
  if (call.argv_.empty()) {
    return refuse("argv must have at least argv[0]");
  }
  if (std::ranges::any_of(call.argv_, has_nul)) {
    return refuse("argv must not contain NUL");
  }
  if (call.cwd_ < 3) {
    return refuse("the working directory descriptor must be numbered 3 or more");
  }
  for (const auto& entry : call.environment_) {
    if (entry.name_.empty() || entry.name_.contains('=') || has_nul(entry.name_) || has_nul(entry.value_)) {
      return refuse("an environment entry has an invalid name or value");
    }
  }
  if (call.deadline_ <= 0ms || call.grace_ <= 0ms || call.output_limit_ == 0U) {
    return refuse("the deadline, the grace and the output limit must be positive");
  }
  if (call.keep_end_ && call.on_stdout_) {
    return refuse("the end of the output is known only when it ended: it is not given out while it runs");
  }
  return std::nullopt;
}

auto failure(error_code code, std::string message) -> std::unexpected<error> {
  return std::unexpected{error{.code_ = code, .message_ = std::move(message)}};
}

auto describe(int number) -> std::string {
  return std::strerror(number);
}

/// The group exists while its leader is unreaped (a zombie still counts) or any member remains. A group id cannot be
/// handed to another process while the group has a member, so the check is safe until it first reports that none is left.
auto group_exists(pid_t group) noexcept -> bool {
  return ::kill(-group, 0) == 0 || errno == EPERM;
}

/// Reads what is ready from one stream; closes it at end of file or on a hard error.
auto read_ready(descriptor& pipe, stream_collector& into, std::array<char, read_size>& buffer) -> void {
  for (int round = 0; round < 16 && pipe.open(); ++round) {
    const auto count = ::read(pipe.get(), buffer.data(), buffer.size());
    if (count > 0) {
      into.feed(std::string_view{buffer.data(), static_cast<std::size_t>(count)});
      continue;
    }
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      return;
    }
    pipe.reset(); // end of file, or a hard error: nothing more will come
  }
}

/// Gives the caller's callback the stdout read since it was last called, which may be none; with @p final, the held tail
/// too. It is called every round, so a caller can act on time when no output comes.
auto tell(const request& call, stream_collector& from, bool final) -> void {
  if (call.on_stdout_) {
    call.on_stdout_(from.fresh(final));
  }
}

} // namespace

auto run(const request& call) -> std::expected<outcome, error> {
  if (auto refused = validate(call)) {
    return std::unexpected{std::move(*refused)};
  }

  // Everything the child needs, before the fork.
  auto executable = call.executable_.string();
  auto argv_text  = call.argv_;
  auto env_text   = std::vector<std::string>{};
  env_text.reserve(call.environment_.size());
  for (const auto& entry : call.environment_) {
    env_text.push_back(entry.name_ + "=" + entry.value_);
  }
  auto argv = pointers(argv_text);
  auto envp = pointers(env_text);

  auto stdout_collector = stream_collector{call.output_limit_, call.secrets_, call.keep_end_};
  auto stderr_collector = stream_collector{call.output_limit_, call.secrets_, call.keep_end_};

  auto       out_pipe    = std::optional<pipe_ends>{};
  auto       err_pipe    = std::optional<pipe_ends>{};
  auto       status_pipe = std::optional<pipe_ends>{};
  auto       in_pipe     = std::optional<pipe_ends>{};
  auto       null_in     = descriptor{};
  auto       child       = pid_t{-1};
  const auto started     = clock::now();
  {
    // One call forks at a time, so a pipe another call has just made, and not yet marked close-on-exec, is never
    // copied into this call's child. The child closes everything it should not hold regardless.
    static auto fork_lock = std::mutex{};
    const auto  held      = std::scoped_lock{fork_lock};
    out_pipe              = make_pipe();
    err_pipe              = make_pipe();
    status_pipe           = make_pipe();
    if (call.stdin_) {
      in_pipe = make_pipe();
    } else {
      const int opened = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
      const int moved  = opened < 0 ? -1 : ::fcntl(opened, F_DUPFD_CLOEXEC, 3);
      if (opened >= 0) {
        ::close(opened);
      }
      null_in = descriptor{moved};
    }
    if (!out_pipe || !err_pipe || !status_pipe || (call.stdin_ ? !in_pipe : !null_in.open())) {
      return failure(error_code::supervisor_failed, "cannot create the child's pipes: " + describe(errno));
    }
    const auto plan = child_plan{.executable_ = executable.c_str(),
                                 .argv_       = argv.data(),
                                 .envp_       = envp.data(),
                                 .stdin_fd_   = call.stdin_ ? in_pipe->read_.get() : null_in.get(),
                                 .stdout_fd_  = out_pipe->write_.get(),
                                 .stderr_fd_  = err_pipe->write_.get(),
                                 .cwd_fd_     = call.cwd_,
                                 .status_fd_  = status_pipe->write_.get(),
                                 .keep_cwd_   = call.keep_cwd_};
    child           = ::fork();
    if (child == 0) {
      run_child(plan);
    }
    if (child < 0) {
      return failure(error_code::spawn_failed, "cannot fork to run " + executable + ": " + describe(errno));
    }
  }

  // The parent keeps the read ends of output and status, and the write end of stdin.
  out_pipe->write_.reset();
  err_pipe->write_.reset();
  status_pipe->write_.reset();
  null_in.reset();
  auto stdin_fd = descriptor{};
  if (in_pipe) {
    in_pipe->read_.reset();
    stdin_fd = std::move(in_pipe->write_);
  }
  const pid_t group = child; // the child is a session leader, so its pid is its group's id

  // The status pipe is close-on-exec: end of file means `execve` succeeded, a value is the errno that stopped it.
  {
    auto reported = 0;
    auto got      = std::size_t{0U};
    while (got < sizeof(reported)) {
      const auto count = ::read(status_pipe->read_.get(), reinterpret_cast<char*>(&reported) + got, sizeof(reported) - got);
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count <= 0) {
        break;
      }
      got += static_cast<std::size_t>(count);
    }
    status_pipe.reset();
    if (got == sizeof(reported)) {
      auto status = 0;
      while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
      }
      return failure(error_code::spawn_failed, "cannot start " + executable + ": " + describe(reported));
    }
  }

  auto out_fd = std::move(out_pipe->read_);
  auto err_fd = std::move(err_pipe->read_);
  set_nonblocking(out_fd.get());
  set_nonblocking(err_fd.get());
  auto writing = std::optional<sigpipe_guard>{};
  auto sent    = std::size_t{0U};
  if (stdin_fd.open()) {
    set_nonblocking(stdin_fd.get());
    writing.emplace(stdin_fd.get());
    if (call.stdin_->empty()) {
      stdin_fd.reset();
    }
  }

  auto       buffer      = std::array<char, read_size>{};
  auto       reaped      = false;
  auto       wait_status = 0;
  auto       timed_out   = false;
  auto       stopped     = false;
  auto       ending      = false; // SIGTERM has been sent
  auto       term_at     = clock::time_point{};
  auto       kill_at     = std::optional<clock::time_point>{};
  auto       last_kill   = clock::time_point{};
  auto       gave_up     = false;
  auto       drain_until = std::optional<clock::time_point>{};
  auto       broken      = std::optional<std::string>{};
  const auto expires     = started + call.deadline_;

  const auto end_group = [&](clock::time_point now) {
    ending  = true;
    term_at = now;
    ::kill(-group, SIGTERM);
  };

  for (;;) {
    auto now = clock::now();

    if (!reaped) {
      const auto result = ::waitpid(child, &wait_status, WNOHANG);
      if (result == child) {
        reaped = true;
      } else if (result < 0 && errno != EINTR) {
        broken = "waitpid failed: " + describe(errno);
        break;
      }
    }
    // An unreaped leader, even a zombie, keeps its group in existence.
    const bool alive = !reaped || group_exists(group);

    if (!ending && alive) {
      if (reaped) {
        end_group(now); // the leader is gone and members are left: they do not outlive the call
      } else if (now >= expires) {
        timed_out = true;
        end_group(now);
      } else if (call.stop_.stop_requested()) {
        stopped = true;
        end_group(now);
      }
    }
    if (ending && alive) {
      if (!kill_at && now - term_at >= call.grace_) {
        kill_at   = now;
        last_kill = now;
        ::kill(-group, SIGKILL);
      } else if (kill_at && now - *kill_at >= kill_window) {
        gave_up = true;
      } else if (kill_at && now - last_kill >= kill_interval) {
        last_kill = now;
        ::kill(-group, SIGKILL);
      }
    }
    if (reaped && !alive && !drain_until) {
      drain_until = now + drain_window;
      stdin_fd.reset();
    }

    const bool pipes_done = !out_fd.open() && !err_fd.open();
    if (gave_up || (reaped && !alive && (pipes_done || now >= *drain_until))) {
      break;
    }

    auto fds     = std::array<::pollfd, 3>{};
    auto count   = std::size_t{0U};
    auto in_slot = std::optional<std::size_t>{};
    if (out_fd.open()) {
      fds.at(count++) = ::pollfd{.fd = out_fd.get(), .events = POLLIN, .revents = 0};
    }
    if (err_fd.open()) {
      fds.at(count++) = ::pollfd{.fd = err_fd.get(), .events = POLLIN, .revents = 0};
    }
    if (stdin_fd.open()) {
      in_slot         = count;
      fds.at(count++) = ::pollfd{.fd = stdin_fd.get(), .events = POLLOUT, .revents = 0};
    }
    const auto ready = ::poll(fds.data(), static_cast<nfds_t>(count), static_cast<int>(tick.count()));
    if (ready < 0 && errno != EINTR) {
      broken = "poll failed: " + describe(errno);
      break;
    }
    // Read both streams every round: a revents bit says there is something, and a nonblocking read says how much.
    if (out_fd.open()) {
      read_ready(out_fd, stdout_collector, buffer);
      tell(call, stdout_collector, false);
    }
    if (err_fd.open()) {
      read_ready(err_fd, stderr_collector, buffer);
    }
    if (stdin_fd.open() && in_slot && (fds.at(*in_slot).revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
      const auto& text    = *call.stdin_;
      const auto  written = ::write(stdin_fd.get(), text.data() + sent, text.size() - sent);
      if (written > 0) {
        sent += static_cast<std::size_t>(written);
        if (sent == text.size()) {
          stdin_fd.reset(); // end of input
        }
      } else if (written < 0 && errno != EAGAIN && errno != EINTR) {
        writing->clear(); // the child has gone or closed its stdin: not an error, and no SIGPIPE
        stdin_fd.reset();
      }
    }
  }

  if (broken) {
    // Do not leave the group running because the supervisor failed.
    ::kill(-group, SIGKILL);
    if (!reaped) {
      while (::waitpid(child, &wait_status, 0) < 0 && errno == EINTR) {
      }
    }
    return failure(error_code::supervisor_failed, *broken);
  }
  if (!reaped) {
    reaped = ::waitpid(child, &wait_status, WNOHANG) == child; // a last chance; never wait on a process that will not die
  }
  // Drain what the closing pass left, without waiting.
  if (out_fd.open()) {
    read_ready(out_fd, stdout_collector, buffer);
  }
  if (err_fd.open()) {
    read_ready(err_fd, stderr_collector, buffer);
  }
  tell(call, stdout_collector, true);

  auto result = outcome{.exit_status_ = std::nullopt,
                        .signal_      = std::nullopt,
                        .timed_out_   = timed_out,
                        .stopped_     = stopped,
                        .stdout_      = stdout_collector.finish(),
                        .stderr_      = stderr_collector.finish(),
                        .group_       = confirmation::not_required,
                        .duration_    = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - started)};
  if (reaped && WIFEXITED(wait_status)) {
    result.exit_status_ = WEXITSTATUS(wait_status);
  } else if (reaped && WIFSIGNALED(wait_status)) {
    result.signal_ = WTERMSIG(wait_status);
  }
  if (ending) {
    result.group_ = gave_up ? confirmation::unconfirmed : confirmation::confirmed;
  }
  return result;
}

} // namespace centurion::supervisor
