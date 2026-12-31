/// @file
/// @brief A scriptable program for the supervisor's tests.
///
/// It does what its flags say, left to right, writes unbuffered, and exits with the status `--exit` last set (0 by
/// default). It needs no shell, no network and no vendor binary.
///
///   --exit N                   the exit status
///   --out TEXT, --err TEXT     write TEXT to stdout or stderr
///   --bytes N                  write N bytes of 'a' to stdout
///   --invalid-utf8             write `a`, 0xFF, `b`, 0xC3, `(`, `c` to stdout
///   --sleep MS                 sleep
///   --ignore-term              ignore SIGTERM from here on
///   --child-outlives           fork a member of this group that sleeps 30 s; print `child=PID`
///   --setsid-child-holding-stdout  fork a child that leaves the group, holds stdout and stderr and sleeps 3 s; print
///                              `child=PID`
///   --print-env                write NAME=VALUE for each variable, one per line
///   --print-cwd                write the working directory
///   --write-home NAME TEXT     write TEXT to the file NAME in the directory $HOME names
///   --read-home NAME           write the contents of the file NAME in $HOME to stdout, or nothing when it is not there
///   --print-signals            write the ignored signals and the blocked signals
///   --read-stdin               copy stdin to stdout until end of file
///   --exit-before-stdin        close stdin without reading it, wait 100 ms
///   --kill-self N              end the program with signal N
///   --try-lock DIR             ask for an exclusive lock on the folder DIR, print `lock=free` or `lock=held`, let it go
///   --close-all                close every descriptor above stderr, as a program that does not pass its files on
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/types.h>
#include <unistd.h>

import std;

/// The process environment.
extern char** environ;

namespace {

void put(int fd, std::string_view text) {
  while (!text.empty()) {
    const auto count = ::write(fd, text.data(), text.size());
    if (count <= 0) {
      return;
    }
    text.remove_prefix(static_cast<std::size_t>(count));
  }
}

void nap(long milliseconds) {
  std::this_thread::sleep_for(std::chrono::milliseconds{milliseconds});
}

void print_signals() {
  auto ignored = std::string{};
  auto blocked = std::string{};
  auto mask    = sigset_t{};
  ::pthread_sigmask(SIG_SETMASK, nullptr, &mask);
  for (int number = 1; number < NSIG; ++number) {
    struct sigaction current = {};
    if (::sigaction(number, nullptr, &current) == 0 && current.sa_handler == SIG_IGN) {
      ignored += std::format(" {}", number);
    }
    if (sigismember(&mask, number) == 1) {
      blocked += std::format(" {}", number);
    }
  }
  put(STDOUT_FILENO, std::format("ignored:{}\nblocked:{}\n", ignored, blocked));
}

} // namespace

/// Runs the flags in `argv` in order.
/// @param argc Argument count.
/// @param argv Arguments, including the program name.
/// @return The status `--exit` set, or 64 for a flag it does not know.
int main(int argc, char** argv) {
  auto status = 0;
  auto args   = std::vector<std::string_view>(argv + 1, argv + argc);
  auto next   = [&](std::size_t& index) -> std::string_view {
    return index + 1U < args.size() ? args[++index] : std::string_view{};
  };
  for (std::size_t index = 0U; index < args.size(); ++index) {
    const auto flag = args[index];
    if (flag == "--exit") {
      status = std::stoi(std::string{next(index)});
    } else if (flag == "--out") {
      put(STDOUT_FILENO, next(index));
    } else if (flag == "--err") {
      put(STDERR_FILENO, next(index));
    } else if (flag == "--bytes") {
      auto       remaining = std::stoul(std::string{next(index)});
      const auto block     = std::string(std::min<std::size_t>(remaining, 65536U), 'a');
      while (remaining > 0U) {
        const auto piece = std::min<std::size_t>(remaining, block.size());
        put(STDOUT_FILENO, std::string_view{block}.substr(0U, piece));
        remaining -= piece;
      }
    } else if (flag == "--invalid-utf8") {
      put(STDOUT_FILENO, std::string_view{"a\xFF"
                                          "b\xC3(c"});
    } else if (flag == "--sleep") {
      nap(std::stol(std::string{next(index)}));
    } else if (flag == "--ignore-term") {
      ::signal(SIGTERM, SIG_IGN);
    } else if (flag == "--child-outlives" || flag == "--setsid-child-holding-stdout") {
      const auto leaves = flag == "--setsid-child-holding-stdout";
      const auto pid    = ::fork();
      if (pid == 0) {
        if (leaves) {
          ::setsid();
        }
        nap(leaves ? 3000 : 30000);
        ::_exit(0);
      }
      // The one that leaves has left before this one can end, so ending the group never reaches it.
      while (leaves && pid > 0 && ::getpgid(pid) == ::getpgrp()) {
        nap(1);
      }
      put(STDOUT_FILENO, std::format("child={}\n", static_cast<long>(pid)));
    } else if (flag == "--print-env") {
      for (char** entry = environ; *entry != nullptr; ++entry) {
        put(STDOUT_FILENO, std::string{*entry} + "\n");
      }
    } else if (flag == "--print-cwd") {
      auto path = std::string(4096U, '\0');
      if (::getcwd(path.data(), path.size()) != nullptr) {
        put(STDOUT_FILENO, std::string{path.c_str()} + "\n");
      }
    } else if (flag == "--write-home" || flag == "--read-home") {
      const auto* home = std::getenv("HOME");
      const auto  name = std::string{next(index)};
      if (home == nullptr) {
        put(STDERR_FILENO, "HOME is not set\n");
        return 65;
      }
      const auto path = std::filesystem::path{home} / name;
      if (flag == "--write-home") {
        std::ofstream{path} << next(index);
      } else if (std::ifstream file{path}; file) {
        put(STDOUT_FILENO, std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}});
      }
    } else if (flag == "--print-signals") {
      print_signals();
    } else if (flag == "--read-stdin") {
      auto block = std::array<char, 4096>{};
      for (;;) {
        const auto count = ::read(STDIN_FILENO, block.data(), block.size());
        if (count <= 0) {
          break;
        }
        put(STDOUT_FILENO, std::string_view{block.data(), static_cast<std::size_t>(count)});
      }
    } else if (flag == "--exit-before-stdin") {
      ::close(STDIN_FILENO);
      nap(100);
    } else if (flag == "--try-lock") {
      const auto folder = ::open(std::string{next(index)}.c_str(), O_RDONLY | O_CLOEXEC);
      if (folder < 0) {
        return 66;
      }
      put(STDOUT_FILENO, ::flock(folder, LOCK_EX | LOCK_NB) == 0 ? "lock=free\n" : "lock=held\n");
      ::close(folder);
    } else if (flag == "--close-all") {
      for (int descriptor = STDERR_FILENO + 1; descriptor < 1024; ++descriptor) {
        ::close(descriptor);
      }
    } else if (flag == "--kill-self") {
      const auto number = std::stoi(std::string{next(index)});
      ::signal(number, SIG_DFL);
      ::raise(number);
    } else {
      put(STDERR_FILENO, std::format("unknown flag {}\n", flag));
      return 64;
    }
  }
  return status;
}
