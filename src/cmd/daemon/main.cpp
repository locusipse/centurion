/**
 * @file
 * @brief Provides the `centuriond` process entry point and lifecycle boundary.
 *
 * Startup resolves configuration, logging, protocol linkage, healthcheck mode, migrations, and engine execution; all
 * durable runtime policy remains delegated to `centurion.daemon` and its service composition.
 * @see centurion.daemon
 * @see centurion.daemon.config
 */

// Process-level concerns only: the healthcheck probe,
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
#include <cstring>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

import centurion.config;
import centurion.daemon;
import centurion.daemon.config;
import centurion.daemon.healthcheck;
import etc.log;
import centurion.protocol;
import std;

namespace {

namespace cfg = centurion::config;

using centurion::daemon::config_policy::invocation_configuration;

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

auto probe_listener(std::string_view host, std::uint16_t port) -> bool {
  ::addrinfo hints{};
  hints.ai_family   = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  std::string host_text(host);
  std::string port_text = std::to_string(port);
  ::addrinfo* resolved  = nullptr;
  if (::getaddrinfo(host_text.c_str(), port_text.c_str(), &hints, &resolved) != 0) {
    return false;
  }

  bool connected = false;
  for (auto* candidate = resolved; candidate != nullptr && !connected; candidate = candidate->ai_next) {
    const int fd = ::socket(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol);
    if (fd < 0) {
      continue;
    }
    connected = ::connect(fd, candidate->ai_addr, candidate->ai_addrlen) == 0;
    ::close(fd);
  }
  ::freeaddrinfo(resolved);
  return connected;
}

auto probe_unix(const std::filesystem::path& socket) -> bool {
  const auto&   native = socket.native();
  ::sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (native.empty() || native.size() >= sizeof(address.sun_path)) {
    return false;
  }
  std::memcpy(address.sun_path, native.c_str(), native.size());
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return false;
  }
  const auto connected = ::connect(fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0;
  ::close(fd);
  return connected;
}

// Readiness requires every listener admitted by the frozen invocation snapshot.
auto run_healthcheck(const invocation_configuration& configuration) -> int {
  const std::uint16_t port = configuration.transport_.port_;
  if (!probe_listener("127.0.0.1", port)) {
    etc::log::error("centuriond failed: loopback TCP listener on 127.0.0.1:{} did not accept a connection", port);
    return 1;
  }

  const auto& service_plane = configuration.service_plane_;
  const bool  compose       = configuration.transport_.enabled_ && !service_plane.local_.socket_.empty();
  if (compose && service_plane.local_.enabled_) {
    if (!probe_unix(service_plane.local_.socket_)) {
      etc::log::error("centuriond failed: owner-only Unix listener at {} did not accept a connection",
                      service_plane.local_.socket_.string());
      return 1;
    }
    etc::log::info("healthcheck: owner-only Unix listener at {} is accepting", service_plane.local_.socket_.string());
  }
  if (compose && service_plane.remote_.enabled_) {
    const auto remote = centurion::daemon::remote_probe_endpoint(service_plane.remote_.bind_);
    if (!remote) {
      etc::log::error("centuriond failed: remote TLS listener bind {} cannot be converted to a healthcheck probe endpoint",
                      service_plane.remote_.bind_);
      return 1;
    }
    if (!probe_listener(remote->host_, remote->port_)) {
      etc::log::error("centuriond failed: remote TLS listener on {} did not accept a connection", service_plane.remote_.bind_);
      return 1;
    }
    etc::log::info("healthcheck: remote TLS listener on {} is accepting", service_plane.remote_.bind_);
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

  if (mode == daemon::run_mode::migrate_only) {
    auto runtime_configuration = daemon::config_policy::to_runtime_configuration(std::move(invocation->configuration_));
    if (auto migrated = daemon::migrate_database(std::move(runtime_configuration.database_path_),
                                                 std::move(runtime_configuration.migrations_path_));
        !migrated) {
      etc::log::error("centuriond failed: {}", migrated.error());
      return 1;
    }
    etc::log::info("centuriond stopped cleanly");
    return 0;
  }

  std::stop_source stop_source;

  // Lifetime condition variable (task condvar-shutdown-wake, tech-spec 524
  // §1): replaces the former 100ms poll with an immediate wake. Both wake
  // sources below — the stop path (SIGINT/SIGTERM via `bridge`'s watcher
  // thread, or an embedded caller's own stop request) and the
  // supervisor-terminal path (either continuous supervisor committing a
  // terminal outcome) — go through this single closure, which takes
  // `lifecycle_mutex` and notifies. The mutex guards no data of its own here:
  // `stop_source`'s flag and the engine's outcome state each have their own
  // synchronization already. What the shared mutex buys is ordering against
  // the loop's `wait(lock, predicate)` below: because both signalling paths
  // acquire the *same* mutex the wait blocks on before notifying, a signal
  // that lands while the loop is mid-way through deciding "predicate false,
  // about to start waiting" cannot be delivered in that gap — the signaller
  // either runs its critical section before the loop takes the lock (so the
  // loop's very first predicate check already observes the update) or after
  // the loop has atomically released the lock and registered as a waiter (so
  // the notify reaches it). Either way the wake is never lost.
  std::mutex              lifecycle_mutex;
  std::condition_variable lifecycle_condition;
  const auto              wake_lifecycle_loop = [&] {
    {
      std::lock_guard<std::mutex> fence(lifecycle_mutex);
    }
    lifecycle_condition.notify_all();
  };
  // Registers on the token unconditionally: in `once`/`migrate_only` mode
  // `stop_source` is never handed to anything (no signal bridge, no
  // `shutdown_token_`), so the token is never requested and this callback
  // never fires. `request_stop()` invokes stop-callbacks synchronously in the
  // calling thread — here that is `bridge`'s watcher thread (normal context),
  // not the async-signal-safe handler itself, so locking/notifying here is
  // safe exactly as the existing signal_bridge design already relies on.
  const std::stop_callback stop_wake(stop_source.get_token(), wake_lifecycle_loop);

  std::optional<signal_bridge> bridge;
  if (mode == daemon::run_mode::continuous) {
    bridge.emplace(stop_source);
    invocation->configuration_.shutdown_token_         = stop_source.get_token();
    invocation->configuration_.on_supervisor_terminal_ = wake_lifecycle_loop;
  }

  // Map only after the continuous-mode hooks are installed. The mapper moves
  // the invocation's strings and callback, so mutating it afterwards would
  // leave the runtime with its original, unhooked values.
  auto runtime_configuration = daemon::config_policy::to_runtime_configuration(std::move(invocation->configuration_));

  // main.cpp owns the daemon's lifetime loop (tech-spec 524 §1): construct
  // and initialize the engine through the exposed lifecycle facade, block on
  // the condition variable above instead of polling, then shut down. No
  // library free function owns a blocking loop.
  daemon::runtime runtime(std::move(runtime_configuration));
  if (auto initialized = runtime.initialize(); !initialized) {
    etc::log::error("centuriond failed: {}", initialized.error());
    return 1;
  }
  if (mode == daemon::run_mode::continuous) {
    std::unique_lock<std::mutex> lock(lifecycle_mutex);
    lifecycle_condition.wait(lock, [&] { return stop_source.stop_requested() || !runtime.running(); });
  }
  if (auto stopped = runtime.shutdown(); !stopped) {
    etc::log::error("centuriond failed: {}", stopped.error());
    return 1;
  }
  etc::log::info("centuriond stopped cleanly");
  return 0;
}
