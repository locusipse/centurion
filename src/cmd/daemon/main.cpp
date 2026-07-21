// centuriond entry point. Process-level concerns only: the healthcheck probe,
// startup logging, exit codes, process signal handling, and the daemon's
// lifetime loop. The command-line surface and effective-configuration
// assembly live in centurion.daemon.config; the centurion.daemon module
// exposes only the embeddable `runtime` lifecycle facade
// (`initialize()`/`running()`/`shutdown()`) consumed by this binary and the
// tests, owns no blocking loop of its own, and installs no signal handler of
// its own (tech-spec 524 §1 "Edge-owned lifecycle").
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

import centurion.config;
import centurion.daemon;
import centurion.daemon.config;
import etc.log;
import centurion.protocol;
import std;

namespace {

namespace cfg = centurion::config;

using centurion::daemon::configuration;

// SIGINT/SIGTERM -> std::stop_token bridge (task signals-to-edge). The
// signal handler itself performs only async-signal-safe work: writing one
// byte to a self-pipe. `std::stop_source::request_stop()` is NOT called from
// handler context because it runs stop-callbacks synchronously and those
// callbacks (the supervisors' shutdown work) are not async-signal-safe. A
// dedicated watcher thread blocks reading the pipe in normal (non-handler)
// context and translates the wakeup into `request_stop()`, which the
// engine observes only through `configuration.shutdown_token_` — the engine
// itself never touches signals.
volatile std::sig_atomic_t signal_pipe_write_fd = -1;

extern "C" auto handle_shutdown_signal(int) -> void {
  const int fd = signal_pipe_write_fd;
  if (fd >= 0) {
    const char byte = 0;
    // write(2) is on POSIX's async-signal-safe list. A short write or a
    // transient failure is not retried here: the watcher thread only needs
    // to observe that a wakeup arrived, and a second signal (or a spurious
    // wakeup) is harmless because `request_stop()` is idempotent.
    static_cast<void>(::write(fd, &byte, 1));
  }
}

/**
 * @brief Async-signal-safe bridge from `SIGINT`/`SIGTERM` to a `std::stop_source`.
 *
 * Installs handlers that only write to a self-pipe, and runs a watcher thread
 * that blocks reading the pipe and calls `request_stop()` in normal context
 * once a signal arrives. Restores the previous handlers and joins the watcher
 * on destruction.
 */
class signal_bridge {
  int         _read_fd{-1};
  int         _write_fd{-1};
  std::thread _watcher;
  void (*_previous_interrupt)(int) = nullptr;
  void (*_previous_terminate)(int) = nullptr;

public:
  /**
   * @brief Install the self-pipe, the signal handlers, and start the watcher thread.
   * @param stop_source Stop source that `request_stop()` is called on once a signal arrives.
   */
  explicit signal_bridge(std::stop_source& stop_source) {
    std::array<int, 2> pipe_fds{};
    if (::pipe(pipe_fds.data()) != 0) {
      throw std::system_error(errno, std::generic_category(), "signal_bridge: pipe() failed");
    }
    _read_fd  = pipe_fds[0];
    _write_fd = pipe_fds[1];

    signal_pipe_write_fd = _write_fd;
    _previous_interrupt  = std::signal(SIGINT, handle_shutdown_signal);
    _previous_terminate  = std::signal(SIGTERM, handle_shutdown_signal);

    _watcher = std::thread([read_fd = _read_fd, &stop_source] {
      char byte{};
      for (;;) {
        const auto count = ::read(read_fd, &byte, 1);
        if (count > 0) {
          stop_source.request_stop();
          return;
        }
        if (count < 0 && errno == EINTR) {
          continue; // Interrupted by an unrelated signal; retry the blocking read.
        }
        return; // EOF (write end closed during teardown) or an unexpected read error.
      }
    });
  }

  signal_bridge(const signal_bridge&)                    = delete;
  auto operator=(const signal_bridge&) -> signal_bridge& = delete;
  signal_bridge(signal_bridge&&)                         = delete;
  auto operator=(signal_bridge&&) -> signal_bridge&      = delete;

  /** @brief Restore the previous handlers and unblock/join the watcher thread. */
  ~signal_bridge() {
    std::signal(SIGINT, _previous_interrupt);
    std::signal(SIGTERM, _previous_terminate);
    signal_pipe_write_fd = -1;
    ::close(_write_fd); // Unblocks the watcher's read() with EOF if no signal fired.
    if (_watcher.joinable()) {
      _watcher.join();
    }
    ::close(_read_fd);
  }
};

auto probe_listener(std::uint16_t port) -> bool {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return false;
  }
  ::sockaddr_in address{};
  address.sin_family      = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port        = htons(port);
  const auto connected    = ::connect(fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0;
  ::close(fd);
  return connected;
}

// Socket-accept probe against an already-running daemon's listener (task
// daemon-healthcheck): the compose healthcheck depends on this exit code.
// `load_invocation` resolves the port through the same tiers the daemon
// itself uses, so the probe targets the port the daemon actually bound.
auto run_healthcheck(const configuration& configuration) -> int {
  const std::uint16_t port = configuration.listener_port_.value_or(cfg::default_endpoint_port);
  if (!probe_listener(port)) {
    etc::log::error("centuriond failed: loopback TCP listener on 127.0.0.1:{} did not accept a connection", port);
    return 1;
  }
  etc::log::info("healthcheck: loopback TCP listener on 127.0.0.1:{} is accepting", port);
  return 0;
}

} // namespace

auto main(int argc, char** argv) -> int {
  using namespace centurion;

  auto invocation = daemon::config_policy::load_invocation(argc, argv);
  if (!invocation) {
    if (invocation.error().help_) {
      std::println("{}", invocation.error().message_);
      return 0;
    }
    etc::log::error("{}", invocation.error().message_);
    return 2;
  }
  if (invocation->healthcheck_) {
    return run_healthcheck(invocation->configuration_);
  }
  etc::log::info("centuriond starting (API {})", centurion::protocol::api_package());

  // The edge owns process-lifetime cancellation (tech-spec 524 §1): only
  // continuous mode runs a lifetime loop that consumes the resulting
  // `std::stop_token`, so the signal bridge is installed only for that mode,
  // exactly mirroring where the library previously installed its own
  // handlers.
  const auto mode = invocation->configuration_.mode_;

  std::stop_source             stop_source;
  std::optional<signal_bridge> bridge;
  if (mode == daemon::run_mode::continuous) {
    bridge.emplace(stop_source);
    invocation->configuration_.shutdown_token_ = stop_source.get_token();
  }

  // main.cpp owns the daemon's lifetime loop (tech-spec 524 §1): construct
  // and initialize the engine through the exposed lifecycle facade, drive the
  // existing 100ms poll here instead of inside library code, then shut down.
  // No library free function owns a blocking loop.
  daemon::runtime runtime(std::move(invocation->configuration_));
  if (auto initialized = runtime.initialize(); !initialized) {
    etc::log::error("centuriond failed: {}", initialized.error());
    return 1;
  }
  if (mode == daemon::run_mode::continuous) {
    while (!stop_source.stop_requested() && runtime.running()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
  if (auto stopped = runtime.shutdown(); !stopped) {
    etc::log::error("centuriond failed: {}", stopped.error());
    return 1;
  }
  etc::log::info("centuriond stopped cleanly");
  return 0;
}
