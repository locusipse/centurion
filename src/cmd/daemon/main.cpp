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
#include <time.h>
#include <unistd.h>

import centurion.config;
import centurion.daemon;
import centurion.daemon.bundles;
import centurion.extension;
import centurion.daemon.config;
import centurion.daemon.healthcheck;
import centurion.daemon.lifecycle;
import centurion.host;
import centurion.runtime.policy;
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

  // libuv writes responses with write()/writev() and, outside Apple's
  // SO_NOSIGPIPE, leaves SIGPIPE to the application. Without this, a client
  // that closes its connection before reading a response kills the daemon on
  // Linux. Ignoring it turns that into an EPIPE on one connection. Process
  // signals belong to the executable, not to a library, so this lives here;
  // the supervisor restores the default in every child it spawns.
  ::signal(SIGPIPE, SIG_IGN);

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

  // The effective policy is resolved once, here, above every mode branch,
  // because four different consumers need pieces of it and one of them --
  // the startup line below -- must answer for `--migrate-only` too. The host
  // identity needs the fingerprint, the retirement decision needs the idle
  // grace, and the bounded shutdown needs both deadlines. `runtime::initialize`
  // resolves the same two tiers again for its own snapshots; resolution is a
  // pure function of those spans, so the two answers are the same answer.
  //
  // A failure here is not reachable through `load_invocation`, which resolves
  // the same two spans and refuses an invalid policy with exit 2. It is checked
  // rather than asserted because the spans are data: an embedded composition
  // root that assembles them itself reaches this line without passing through
  // that edge.
  const auto policy = runtime_policy::resolve_configuration(invocation->configuration_.profile_configuration_,
                                                            invocation->configuration_.invocation_configuration_);
  if (!policy) {
    etc::log::error("centuriond failed: runtime configuration is invalid: {}", policy.error());
    return 1;
  }

  // Observable before any run exists (scenario 2918, US8). The fingerprint is
  // the identity component `verify_compatibility` refuses a mismatched joiner
  // on, and the provenance is what distinguishes "this operator chose 60s" from
  // "nobody chose anything". Neither can disclose a secret: `api_key` and
  // `credential` are excluded from both the provenance list and the canonical
  // string the fingerprint digests.
  // Runtime policy fingerprints its own closed keys; the providers a host may
  // launch are folded in on top (task 6592). With none configured this is
  // exactly `policy->fingerprint_`, so existing hosts keep their identity.
  const auto fingerprint =
      daemon::config_policy::effective_fingerprint(policy->fingerprint_, invocation->configuration_.providers_);
  etc::log::info("centuriond effective configuration: fingerprint {}, idle_grace {}ms (provenance {})", fingerprint,
                 policy->idle_grace_.count(),
                 runtime_policy::configuration_source_name(runtime_policy::configuration_provenance_of(*policy, "idle_grace")));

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

  // The host lifecycle is composed here (ADR-0053) and only for a process that
  // is actually acting as a host: a continuous invocation serving the
  // owner-only local socket, which is the socket the endpoint record names.
  // `once` and `migrate_only` own no identity to lock and publish nothing, and
  // gating them would refuse work for a transition that cannot occur.
  const auto socket_path  = runtime_configuration.service_plane_.local_.socket_;
  const bool compose_host = mode == daemon::run_mode::continuous && runtime_configuration.transport_.enabled_ &&
                            !socket_path.empty() && runtime_configuration.service_plane_.local_.enabled_;
  std::unique_ptr<daemon::host_lifecycle> lifecycle;
  if (compose_host) {
    const auto layout = cfg::resolve_paths();
    if (!layout) {
      etc::log::error("centuriond failed: resolve ~/.centurion layout: {}", layout.error().message());
      return 1;
    }
    auto composed = daemon::host_lifecycle::create(daemon::lifecycle_options{
        .layout_              = *layout,
        .database_path_       = runtime_configuration.database_path_,
        .socket_path_         = socket_path,
        .profile_fingerprint_ = fingerprint,
        .required_holds_      = {},
        .idle_grace_          = policy->idle_grace_,
        .graceful_            = policy->graceful_shutdown_,
        .force_grace_         = policy->force_stop_grace_,
    });
    if (!composed) {
      etc::log::error("centuriond failed: compose host lifecycle: {}", composed.error());
      return 1;
    }
    lifecycle = std::move(*composed);
    // The runtime consumes shares of what this process owns (ADR-0052's shape,
    // Planar decision 1094). Set before the configuration is moved into the
    // runtime, or the runtime receives a moved-from husk.
    runtime_configuration.liveness_holds_   = lifecycle->holds();
    runtime_configuration.admission_probe_  = lifecycle->admission();
    runtime_configuration.quiescence_probe_ = lifecycle->quiescence();
  }

  // A bundle is Lua, and Lua only evaluates when the runtime was given an
  // extension registry: `register_activities` gates the whole
  // contract-resolving composition -- including the `lua-5.5-v3`/`v4`
  // evaluators -- on `runtime_configuration::extensions_` being set
  // (ADR-0052). A daemon that installs bundles and composes no registry
  // therefore ADMITS a bundle run and never evaluates it: the run sits
  // runnable while the host retires on idle (ADR-0056).
  //
  // The registry is EMPTY because this daemon implements no extension
  // contract of its own; that is enough, since the gate turns on the
  // evaluators whatever the registry holds. A workflow that schedules a
  // contract nobody implements then fails to resolve it -- a visible,
  // diagnosable refusal -- instead of never running at all.
  //
  // Gated on `bundles_dir` so a daemon that serves no bundles keeps exactly
  // its previous composition, which is what ADR-0052's "do not advertise a
  // version you can dispatch nothing through" argument protects.
  if (!runtime_configuration.bundles_path_.empty() && !runtime_configuration.extensions_) {
    runtime_configuration.extensions_ = std::make_shared<extension::registry>();
  }

  // Bundle installation is a HOST-process step (ADR-0047) and the stock daemon
  // is the host (ADR-0055). Both paths below run it immediately after
  // `initialize()` — which is what applies the migrations these rows need — and
  // before anything serves: in the lifecycle path that is inside the launcher,
  // so `acquire_host` publishes readiness only after the catalog exists and no
  // waiter can join a host whose bundles are still being installed.
  const auto bundles_path               = runtime_configuration.bundles_path_;
  const auto bundles_store              = runtime_configuration.database_path_;
  const auto install_configured_bundles = [&bundles_path, &bundles_store]() -> std::expected<void, std::string> {
    auto installed = daemon::install_bundles(
        bundles_path, bundles_store, std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()));
    if (!installed) {
      return std::unexpected(installed.error().text());
    }
    for (const auto& report : *installed) {
      etc::log::info("Workflow bundle {} installed from {} (source {}{})", report.qualified_name_, bundles_path.string(),
                     report.source_sha256_, report.reinstalled_ ? ", already present" : "");
    }
    if (!bundles_path.empty()) {
      etc::log::info("Workflow bundles installed before service readiness: {} from {}", installed->size(), bundles_path.string());
    }
    return {};
  };

  // main.cpp owns the daemon's lifetime loop (tech-spec 524 §1): construct
  // and initialize the engine through the exposed lifecycle facade, block on
  // the condition variable above instead of polling, then shut down. No
  // library free function owns a blocking loop.
  daemon::runtime runtime(std::move(runtime_configuration));

  if (!lifecycle) {
    if (auto initialized = runtime.initialize(); !initialized) {
      etc::log::error("centuriond failed: {}", initialized.error());
      return 1;
    }
    if (auto installed = install_configured_bundles(); !installed) {
      etc::log::error("centuriond failed: {}", installed.error());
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

  // Exactly one caller among any number racing on this identity becomes the
  // owner; the launcher runs only in that role. Initialization is *inside* the
  // launcher on purpose: `acquire_host` publishes the readiness record only
  // after the launcher returns, so no waiter can join a host whose transport is
  // still coming up (ADR-0049).
  if (auto acquired = lifecycle->acquire([&](std::chrono::milliseconds) -> std::expected<host::host_launch, std::string> {
        if (auto initialized = runtime.initialize(); !initialized) {
          return std::unexpected(initialized.error());
        }
        if (auto installed = install_configured_bundles(); !installed) {
          return std::unexpected(installed.error());
        }
        return host::host_launch{
            // Composed by the lifecycle from the socket path it was configured
            // with, not here: the record's target and the composition's socket
            // option cannot then name two different sockets.
            .socket_target_  = lifecycle->socket_target(),
            .catalog_digest_ = host::catalog_digest({}),
            // Deliberately empty: this launcher applies exactly the policy it
            // was asked for, so it reports no override and `acquire_host`
            // publishes `bootstrap_options::idle_retirement_ms_`. Reporting a
            // number here would republish a default as though it were a
            // decision, which is the trap task 6740 exists to close.
            .idle_retirement_ms_ = std::nullopt,
        };
      });
      !acquired) {
    etc::log::error("centuriond failed: acquire host: {}", acquired.error().detail_);
    return 1;
  }
  if (lifecycle->role() == host::bootstrap_role::joined) {
    etc::log::info("centuriond: a compatible host already serves this identity at {}; nothing to do",
                   lifecycle->record().socket_target_);
    return 0;
  }

  // Admission opens last, and refuses while any required hold is still missing
  // (ADR-0050). Until it does, the listeners are up and every submission is
  // refused transiently, which is what makes the ordering observable rather
  // than merely asserted.
  if (auto opened = lifecycle->open_admission(runtime); !opened) {
    etc::log::error("centuriond failed: admission refused to open: {}", opened.error());
    return 1;
  }
  const auto applied_grace = lifecycle->applied_idle_grace();
  etc::log::info("centuriond accepting on {} (idle retirement {}ms, published and applied)", lifecycle->record().socket_target_,
                 applied_grace.count());

  auto exit_reason = daemon::lifecycle_exit::stop_requested;
  {
    std::unique_lock<std::mutex> lock(lifecycle_mutex);
    for (;;) {
      // The configured cadence, not a literal. Every wake past this timeout
      // costs two durable queries, so the interval is a real operator-visible
      // cost rather than a tuning knob nobody feels. A stop is *not* bounded by
      // it: `request_stop` runs the stop-callback that notifies this same
      // condition variable, so a signal wakes the loop immediately.
      lifecycle_condition.wait_for(lock, lifecycle->poll_interval(),
                                   [&] { return stop_source.stop_requested() || !runtime.running(); });
      if (stop_source.stop_requested()) {
        exit_reason = daemon::lifecycle_exit::stop_requested;
        break;
      }
      if (!runtime.running()) {
        exit_reason = daemon::lifecycle_exit::supervisors_terminal;
        break;
      }
      // Taken without the lifetime mutex held: the decision reads durable state
      // and must not block a signal-driven wake behind a database query.
      lock.unlock();
      const auto decision = lifecycle->classify(runtime, std::chrono::steady_clock::now());
      lock.lock();
      if (!decision) {
        etc::log::warn("centuriond: retirement evidence unavailable, staying alive: {}", decision.error());
        continue;
      }
      if (*decision == host::retirement_decision::retire) {
        exit_reason = daemon::lifecycle_exit::idle_retirement;
        break;
      }
    }
  }
  etc::log::info("centuriond stopping: {}", daemon::lifecycle_exit_name(exit_reason));

  bool       stopped_serving = false;
  const auto report          = lifecycle->shutdown(host::shutdown_hooks{
      .request_stop_ = [&] { stop_source.request_stop(); },
      .stop_serving_ =
          [&] {
            if (auto stopped = runtime.shutdown(); !stopped) {
              etc::log::error("centuriond failed: {}", stopped.error());
            }
            stopped_serving = true;
          },
      .terminate_          = [] { /* the process ends by returning from main; see below. */ },
      .force_terminate_    = [] { ::_exit(70); },
      .observe_unresolved_ = [&] { return daemon::host_lifecycle::observe_unresolved(runtime); },
  });

  if (report.outcome_ == host::shutdown_outcome::forced) {
    etc::log::error("centuriond did not drain within {}ms; the force deadline owns the ending: {}",
                    policy->graceful_shutdown_.count(), report.detail_);
    // Returning here would unwind the runtime a handler is still executing
    // inside, which is the use-after-free ADR-0051's forced path exists to
    // avoid. The armed watchdog ends this process; this loop only declines to
    // beat it to it.
    for (;;) {
      struct ::timespec pause{.tv_sec = 3600, .tv_nsec = 0};
      ::nanosleep(&pause, nullptr);
    }
  }

  if (!stopped_serving) {
    if (auto stopped = runtime.shutdown(); !stopped) {
      etc::log::error("centuriond failed: {}", stopped.error());
      return 1;
    }
  }
  if (!report.detail_.empty()) {
    etc::log::warn("centuriond shutdown detail: {}", report.detail_);
  }
  etc::log::info("centuriond stopped cleanly ({})", host::shutdown_outcome_name(report.outcome_));
  return 0;
}
