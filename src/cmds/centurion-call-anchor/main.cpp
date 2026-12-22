/// @file
/// @brief Entry point of `centurion-call-anchor`: the program an agent call's vendor program is started through.
///
/// Centurion starts it as the leader of the call's terminal session (the trampoline). The trampoline starts a copy of the
/// program with the responsibility for its processes disclaimed (the anchor), and the anchor starts the vendor program. The
/// system attributes every process the vendor program starts, however it detaches, to the anchor for as long as the anchor
/// lives, so the host names them through it, ends them, and only then ends the anchor. The trampoline passes the vendor
/// program's end on as its own, so the host reads the call's outcome as it would without the anchor, and writes down in a report
/// file what the host needs to know the anchor by.
#include <cstdio>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/event.h>
#include <sys/time.h>
#endif

import std;
import etcli;
import centurion.process_identity;

#if defined(__APPLE__)
extern char** environ;
#endif

namespace {

constexpr auto tree = etcli::cmd({
    .name_        = "centurion-call-anchor",
    .summary_     = "Runs an agent call's program",
    .options_     = etcli::options(etcli::opt({.long_name_   = "--report",
                                               .description_ = "File to report the anchor in",
                                               .value_       = etcli::value_kind::path,
                                               .required_    = true}),
                                   etcli::opt({.long_name_   = "--host",
                                               .description_ = "Process id of Centurion",
                                               .value_       = etcli::value_kind::unsigned_integer,
                                               .required_    = true}),
                                   etcli::opt({.long_name_   = "--until",
                                               .description_ = "Epoch second to end at",
                                               .value_       = etcli::value_kind::unsigned_integer,
                                               .required_    = true}),
                                   etcli::opt({.long_name_   = "--go",
                                               .description_ = "Descriptor of the start signal",
                                               .value_       = etcli::value_kind::unsigned_integer,
                                               .visibility_  = etcli::visibility::hidden}),
                                   etcli::opt({.long_name_   = "--status",
                                               .description_ = "Descriptor of the status pipe",
                                               .value_       = etcli::value_kind::unsigned_integer,
                                               .visibility_  = etcli::visibility::hidden}),
                                   etcli::opt({.long_name_   = "--group",
                                               .description_ = "Process group of the call",
                                               .value_       = etcli::value_kind::unsigned_integer,
                                               .visibility_  = etcli::visibility::hidden})),
    .positionals_ = etcli::positionals(etcli::pos({.name_          = "command",
                                                   .description_   = "Program and its arguments",
                                                   .value_         = etcli::value_kind::text,
                                                   .required_      = true,
                                                   .maximum_count_ = 1024})),
});

static_assert(etcli::valid(tree));

// The tree's own indexes: one command, its options in declaration order, one positional.
constexpr std::size_t root_command  = 0;
constexpr std::size_t report_option = 0;
constexpr std::size_t host_option   = 1;
constexpr std::size_t until_option  = 2;
constexpr std::size_t go_option     = 3;
constexpr std::size_t status_option = 4;
constexpr std::size_t group_option  = 5;
constexpr std::size_t command_arg   = 0;
/// The most words a program's command line may have: the default of the parser is 32, which a vendor's own does not fit in.
constexpr std::size_t command_capacity = 1024;
constexpr int         exit_usage       = 2;

#if defined(__APPLE__)

namespace calls = centurion::process_identity;

/// Exit status when the program could not be started or the call could not be set up.
constexpr auto exit_failed = 127;
/// Exit status when the anchor ended before the program did.
constexpr auto exit_lost = 125;
/// The descriptors the trampoline gives the anchor.
constexpr auto go_descriptor     = 3;
constexpr auto status_descriptor = 4;

/// The signals the anchor ignores, so that neither the terminal nor a command of the call ends it.
constexpr auto ignored = std::to_array<int>({SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGTSTP, SIGTTIN, SIGTTOU, SIGPIPE});

auto write_all(int fd, std::string_view text) -> bool {
  while (!text.empty()) {
    auto const count = ::write(fd, text.data(), text.size());
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      return false;
    }
    text.remove_prefix(static_cast<std::size_t>(count));
  }
  return true;
}

/// The path of this program.
auto own_path() -> std::string {
  auto size = std::uint32_t{0};
  static_cast<void>(::_NSGetExecutablePath(nullptr, &size));
  auto path = std::string(size, '\0');
  if (::_NSGetExecutablePath(path.data(), &size) != 0) {
    return {};
  }
  path.resize(std::char_traits<char>::length(path.c_str()));
  return path;
}

/// Waits for @p pid to end, for a process that is not this one's child: as a child's would be, an exit code or a signal is not
/// available, so only the end is waited for. Where the process is gone already, or its id now names another process (@p unique
/// is the unique id it had), it returns at once.
void wait_for_end(int pid, std::optional<std::uint64_t> unique) {
  auto const queue = ::kqueue();
  if (queue < 0) {
    return;
  }
  struct kevent change{};
  EV_SET(&change, static_cast<std::uintptr_t>(pid), EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
  // The id is watched first and the unique id read after: an id taken by another process before the watch began is told by
  // the unique id, and one taken after it began is a process this watch does not name.
  if (::kevent(queue, &change, 1, nullptr, 0, nullptr) == 0 && unique && calls::unique_id(pid) == unique) {
    struct kevent event{};
    while (::kevent(queue, nullptr, 0, &event, 1, nullptr) < 0 && errno == EINTR) {
    }
  }
  ::close(queue);
}

/// The wait status as a shell's exit status, and the end of this process as the program's own: its exit code, or the signal that
/// ended it, raised on this process with its default action.
[[noreturn]] void end_as(int wait_status) {
  if (WIFEXITED(wait_status)) {
    ::_exit(WEXITSTATUS(wait_status));
  }
  if (WIFSIGNALED(wait_status)) {
    auto const number = WTERMSIG(wait_status);
    ::signal(number, SIG_DFL);
    auto set = sigset_t{};
    sigemptyset(&set);
    sigaddset(&set, number);
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    ::raise(number);
    ::_exit(128 + number);
  }
  ::_exit(exit_failed);
}

/// Moves @p fd to a descriptor above the ones a child is given, closed on exec.
auto high(int fd) -> int {
  auto const moved = ::fcntl(fd, F_DUPFD_CLOEXEC, 10);
  ::close(fd);
  return moved;
}

/// Makes `argv` for `posix_spawn` over strings that outlive the call.
auto pointers(std::vector<std::string> const& words) -> std::vector<char*> {
  auto out = std::vector<char*>{};
  for (auto const& word : words) {
    out.push_back(const_cast<char*>(word.c_str()));
  }
  out.push_back(nullptr);
  return out;
}

/// Starts the anchor: a copy of this program, in a process group of its own and in the call's session, started with the
/// responsibility for its processes disclaimed. Gives its pid, or the error number.
auto start_anchor(std::vector<std::string> const& arguments, int go_read, int status_write) -> std::expected<pid_t, int> {
  using disclaim_function = int (*)(posix_spawnattr_t*, int);
  auto* const disclaim    = reinterpret_cast<disclaim_function>(::dlsym(RTLD_DEFAULT, "responsibility_spawnattrs_setdisclaim"));
  if (disclaim == nullptr) {
    return std::unexpected(ENOSYS);
  }
  auto attributes = posix_spawnattr_t{};
  posix_spawnattr_init(&attributes);
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
  posix_spawnattr_setpgroup(&attributes, 0);
  if (auto const error = disclaim(&attributes, 1); error != 0) {
    posix_spawnattr_destroy(&attributes);
    return std::unexpected(error);
  }
  auto actions = posix_spawn_file_actions_t{};
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, go_read, go_descriptor);
  posix_spawn_file_actions_adddup2(&actions, status_write, status_descriptor);
  auto const words = pointers(arguments);
  auto       child = pid_t{0};
  auto const error = ::posix_spawn(&child, arguments.front().c_str(), &actions, &attributes, words.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attributes);
  if (error != 0) {
    return std::unexpected(error);
  }
  return child;
}

/// The trampoline: leads the call's session, starts the anchor, tells the host who the anchor is, lets the anchor start the
/// program and ends as the program does.
[[noreturn]] void trampoline(std::string const& report, std::uint64_t host, std::uint64_t until,
                             std::span<std::string_view const> command) {
  auto const report_fd = ::open(report.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (report_fd < 0) {
    ::_exit(exit_failed);
  }
  auto const failed = [&](std::string_view step, int error) {
    write_all(report_fd, std::format("failed {} {}\n", step, error));
    ::_exit(exit_failed);
  };
  auto pipes = std::array<std::array<int, 2>, 2>{};
  if (::pipe(pipes[0].data()) != 0 || ::pipe(pipes[1].data()) != 0) {
    failed("pipe", errno);
  }
  auto const go_read      = high(pipes[0][0]);
  auto const go_write     = high(pipes[0][1]);
  auto const status_read  = high(pipes[1][0]);
  auto const status_write = high(pipes[1][1]);
  if (go_read < 0 || go_write < 0 || status_read < 0 || status_write < 0) {
    failed("pipe", errno);
  }

  auto arguments = std::vector<std::string>{own_path(),
                                            "--report",
                                            report,
                                            "--host",
                                            std::to_string(host),
                                            "--until",
                                            std::to_string(until),
                                            "--go",
                                            std::to_string(go_descriptor),
                                            "--status",
                                            std::to_string(status_descriptor),
                                            "--group",
                                            std::to_string(::getpgrp()),
                                            "--"};
  for (auto const word : command) {
    arguments.emplace_back(word);
  }
  auto const anchor = start_anchor(arguments, go_read, status_write);
  if (!anchor) {
    failed("spawn-anchor", anchor.error());
  }
  ::close(go_read);
  ::close(status_write);

  // The anchor must be the process responsible for itself, or what it starts would not be named through it.
  auto const unique = calls::unique_id(*anchor);
  if (!unique || calls::responsible_for(*anchor) != std::optional{static_cast<int>(*anchor)}) {
    ::kill(*anchor, SIGKILL);
    failed("disclaim", 0);
  }
  if (!write_all(report_fd, std::format("anchor {} {}\n", *anchor, *unique)) || ::fsync(report_fd) != 0) {
    ::kill(*anchor, SIGKILL);
    failed("report", errno);
  }
  if (!write_all(go_write, "g")) {
    failed("go", errno);
  }
  ::close(go_write);

  // What the anchor says: `vendor <pid>` once the program runs, then `exit <wait status>` when it ends.
  auto text          = std::string{};
  auto vendor        = 0;
  auto vendor_unique = std::optional<std::uint64_t>{};
  auto lost          = [&]() {
    // The anchor ended: wait for the program, if it ran, so that the host's leader ends with it, and say so.
    if (vendor > 1) {
      wait_for_end(vendor, vendor_unique);
    }
    write_all(report_fd, "anchor-lost\n");
    ::_exit(exit_lost);
  };
  while (true) {
    auto       buffer = std::array<char, 256>{};
    auto const count  = ::read(status_read, buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      lost();
    }
    text.append(buffer.data(), static_cast<std::size_t>(count));
    for (auto end = text.find('\n'); end != std::string::npos; end = text.find('\n')) {
      auto const line = text.substr(0, end);
      text.erase(0, end + 1);
      auto words = std::istringstream{line};
      auto word  = std::string{};
      words >> word;
      if (word == "vendor") {
        words >> vendor;
        vendor_unique = vendor > 1 ? calls::unique_id(vendor) : std::nullopt;
      } else if (word == "failed") {
        auto step  = std::string{};
        auto error = 0;
        words >> step >> error;
        failed(step, error);
      } else if (word == "exit") {
        auto status = 0;
        words >> status;
        write_all(report_fd, std::format("vendor-exit {}\n", status));
        end_as(status);
      }
    }
  }
}

/// The anchor: starts the program in the call's group, lets go of the terminal, reports the program's end and stays until it is
/// killed, the host ends or the deadline passes.
[[noreturn]] void anchor(std::uint64_t host, std::uint64_t until, int go, int status, pid_t group,
                         std::span<std::string_view const> command) {
  for (auto const number : ignored) {
    struct sigaction action{};
    action.sa_handler = SIG_IGN;
    sigemptyset(&action.sa_mask);
    sigaction(number, &action, nullptr);
  }
  ::fcntl(go, F_SETFD, FD_CLOEXEC);
  ::fcntl(status, F_SETFD, FD_CLOEXEC);
  auto const host_unique = calls::unique_id(static_cast<int>(host));
  auto       start       = std::array<char, 1>{};
  if (!host_unique || ::read(go, start.data(), 1) != 1) {
    ::_exit(0);
  }

  auto words = std::vector<std::string>{};
  for (auto const word : command) {
    words.emplace_back(word);
  }
  auto attributes = posix_spawnattr_t{};
  posix_spawnattr_init(&attributes);
  auto defaults = sigset_t{};
  sigemptyset(&defaults);
  for (auto const number : ignored) {
    sigaddset(&defaults, number);
  }
  auto none = sigset_t{};
  sigemptyset(&none);
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
  posix_spawnattr_setpgroup(&attributes, group);
  posix_spawnattr_setsigdefault(&attributes, &defaults);
  posix_spawnattr_setsigmask(&attributes, &none);
  auto const argv  = pointers(words);
  auto       child = pid_t{0};
  auto const error = ::posix_spawn(&child, words.front().c_str(), nullptr, &attributes, argv.data(), environ);
  posix_spawnattr_destroy(&attributes);
  if (error != 0) {
    write_all(status, std::format("failed spawn-vendor {}\n", error));
    ::_exit(exit_failed);
  }
  write_all(status, std::format("vendor {}\n", child));

  // Let go of the terminal and of everything else the host handed down: the program and its processes keep what they hold.
  if (auto const null = ::open("/dev/null", O_RDWR); null >= 0) {
    for (auto const fd : {0, 1, 2}) {
      ::dup2(null, fd);
    }
    if (null > 2) {
      ::close(null);
    }
  }
  for (auto fd = 3; fd < std::min(::getdtablesize(), 65536); ++fd) {
    if (fd != status) {
      ::close(fd);
    }
  }

  auto wait_status = 0;
  while (::waitpid(child, &wait_status, 0) < 0 && errno == EINTR) {
  }
  write_all(status, std::format("exit {}\n", wait_status));
  ::close(status);

  // Stay: what the program left running is attributed to this process only while it lives.
  auto const queue = ::kqueue();
  if (queue >= 0) {
    struct kevent change{};
    EV_SET(&change, static_cast<std::uintptr_t>(host), EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
    auto const now       = std::chrono::system_clock::now();
    auto const deadline  = std::chrono::system_clock::time_point{std::chrono::seconds{static_cast<std::int64_t>(until)}};
    auto const remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
    if (remaining > std::chrono::nanoseconds::zero() && ::kevent(queue, &change, 1, nullptr, 0, nullptr) == 0 &&
        calls::unique_id(static_cast<int>(host)) == host_unique) {
      auto          limit = timespec{.tv_sec  = static_cast<time_t>(remaining.count() / 1'000'000'000),
                                     .tv_nsec = static_cast<long>(remaining.count() % 1'000'000'000)};
      struct kevent event{};
      while (::kevent(queue, nullptr, 0, &event, 1, &limit) < 0 && errno == EINTR) {
      }
    }
  }
  ::_exit(0);
}

/// Runs the role the arguments name.
[[noreturn]] void start(std::string const& report, std::uint64_t host, std::uint64_t until, std::uint64_t go,
                        std::uint64_t status, std::uint64_t group, std::span<std::string_view const> command) {
  if (group > 1 && go > 2 && status > 2) {
    anchor(host, until, static_cast<int>(go), static_cast<int>(status), static_cast<pid_t>(group), command);
  }
  trampoline(report, host, until, command);
}

#endif

} // namespace

/// Runs the anchor, or answers `--version` and `--help`.
/// @param argc Argument count.
/// @param argv Arguments, including the program name.
/// @return The exit code: the program's own when it ran, 127 when it could not be started, 125 when the anchor ended first, 2
///         for a command line that is not understood.
auto main(int argc, char const* const* argv) -> int {
  if (argc == 2 && std::string_view{argv[1]} == "--version") {
    std::println("centurion-call-anchor {}", CENTURION_VERSION);
    return 0;
  }
  auto const arguments = etcli::borrowed_arguments::from_process(argc, argv);
  auto const state     = etcli::parse<tree, 4, etcli::default_max_occurrences, command_capacity>(arguments);
  if (state.help_requested()) {
    auto             page = std::array<char, 2048>{};
    etcli::text_sink sink{page};
    static_cast<void>(etcli::render_help(tree, state.command_index(), sink));
    std::print("{}", sink.view());
    return 0;
  }
  if (state.failed()) {
    auto             message = std::array<char, 256>{};
    etcli::text_sink sink{message};
    etcli::render_parse_error(tree, state.error(), sink);
    std::println(std::cerr, "centurion-call-anchor: {}", sink.view());
    return exit_usage;
  }
#if defined(__APPLE__)
  auto const number = [&](std::size_t option) {
    return etcli::convert_unsigned_integer(state.option_value(root_command, option));
  };
  auto const host  = number(host_option);
  auto const until = number(until_option);
  if (!host || !until) {
    std::println(std::cerr, "centurion-call-anchor: --host and --until need whole numbers");
    return exit_usage;
  }
  auto const go      = number(go_option).value_or(0);
  auto const status  = number(status_option).value_or(0);
  auto const group   = number(group_option).value_or(0);
  auto       command = std::vector<std::string_view>{};
  for (std::size_t index = 0; index < state.positional_count(command_arg); ++index) {
    command.push_back(state.positional_value(command_arg, index));
  }
  if (command.empty() || !command.front().starts_with('/')) {
    std::println(std::cerr, "centurion-call-anchor: the program must be an absolute path");
    return 1;
  }
  start(std::string{state.option_value(root_command, report_option)}, *host, *until, go, status, group, command);
#else
  std::println(std::cerr, "centurion-call-anchor: this system does not support the anchor");
  return 127;
#endif
}
