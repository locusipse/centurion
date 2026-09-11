/**
 * @file
 * @brief Shared fixtures for the consumer-acceptance suite (task 6478).
 *
 * A test-local header rather than a module: it is included by two Catch2 translation units in one target and
 * exists only to keep an owner-only workspace, a migrated database, and a re-creatable owner-only Unix
 * listener from being written twice. The repository's modules-first rule governs library code under
 * `src/lib/`; `tests/` already reaches server-side headers directly (see `tests/client/client_tests.cpp`).
 *
 * **Include order matters, in both directions.** An including translation unit must, in this order:
 *   1. `#include "console_engine.hpp"` and `"unix_listener.hpp"` -- they forward-declare
 *      `centurion::async::executor` and friends in the *global* module, which is ill-formed once
 *      `import centurion.async;` has attached those same names to a module;
 *   2. issue its `import` declarations;
 *   3. include this header, whose body names types from those modules.
 * That is the same ordering `tests/client/client_tests.cpp` uses, and it is why this header deliberately
 * includes neither the server headers nor the modules it depends on.
 * @see consumer_reconnect_tests.cpp
 * @see consumer_recovery_tests.cpp
 */
#pragma once

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <netinet/in.h>
#include <optional>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>

extern char** environ;

namespace consumer_fixture {

namespace cs      = centurion::service;
namespace cstore  = centurion::store;
namespace casync  = centurion::async;
namespace cdaemon = centurion::daemon;

/** @brief The principal the owner-only Unix listener attributes every accepted call to. */
inline constexpr std::string_view host_principal = "acme.consumer-host";

inline auto next_counter() -> unsigned {
  static std::atomic<unsigned> counter{0};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

/**
 * @brief Owner-only runtime directory short enough for `AF_UNIX`'s ~104-byte `sun_path`.
 *
 * Mirrors `tests/client`'s and `tests/grpc_unix`'s rationale: macOS `$TMPDIR` overflows `sun_path` once a
 * socket name is appended. That limit is already a live failure mode against this worktree's own long path
 * (task 6619), so a short `/tmp` root is a correctness requirement here, not tidiness.
 */
class consumer_workspace {
  std::filesystem::path _dir;

public:
  explicit consumer_workspace(std::string_view tag)
      : _dir(std::filesystem::path("/tmp") / std::format("cn-{}-{}-{}", tag, ::getpid(), next_counter())) {
    std::filesystem::remove_all(_dir);
    std::filesystem::create_directories(_dir);
    std::filesystem::permissions(_dir, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
  }

  ~consumer_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_dir, ignored);
  }

  consumer_workspace(const consumer_workspace&)                    = delete;
  auto operator=(const consumer_workspace&) -> consumer_workspace& = delete;
  consumer_workspace(consumer_workspace&&)                         = delete;
  auto operator=(consumer_workspace&&) -> consumer_workspace&      = delete;

  [[nodiscard]] auto directory() const -> const std::filesystem::path& {
    return _dir;
  }

  [[nodiscard]] auto socket_path() const -> std::filesystem::path {
    return _dir / "centuriond-v1.sock";
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _dir / "state.db";
  }

  [[nodiscard]] auto marker_path(std::string_view name) const -> std::filesystem::path {
    return _dir / name;
  }
};

inline auto open_database(const std::filesystem::path& path) -> cstore::database {
  auto connection = cstore::database::open(cstore::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

inline void migrate(const std::filesystem::path& path) {
  auto connection = open_database(path);
  auto migrations = cstore::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

inline auto uuid(std::uint64_t value) -> std::string {
  return std::format("019d2000-0000-7000-8000-{:012x}", value);
}

/**
 * @brief Seed time anchored to the wall clock rather than to a fixed epoch.
 *
 * A run's budget deadline is `created_at + run_deadline_ms`, and the activity claim reserves against it using
 * the real clock. A fixed historical constant therefore seeds a run whose deadline has already passed, and
 * the claim fails as an exhausted shared budget -- which reads exactly like a broken composition rather than
 * like an expired deadline. Task 6724 tracks a shared seeding helper so this cannot spread.
 */
inline auto wall_clock(std::int64_t offset_ms = 0) -> cstore::timestamp {
  return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()) +
         std::chrono::milliseconds(offset_ms);
}

/**
 * @brief One listener generation: its own executors, console engine, and socket binding.
 *
 * Held in an `std::optional` by cases that need to destroy a whole generation -- which is what breaks a live
 * `WatchRun` stream -- and then construct a fresh one on the *same* socket path. Member order fixes safe
 * teardown: the listener is declared last, so it shuts down (joining every gRPC-owned thread) before the
 * executors it borrowed are destroyed.
 *
 * A generation owns its executors rather than borrowing longer-lived ones deliberately. Reusing an executor
 * across a listener shutdown would make a case depend on a quiescence property the listener does not
 * promise, and a flake there would read as a reconnect failure.
 */
class listener_generation {
  casync::io_executor                     _io;
  casync::blocking_executor               _blocking;
  casync::thread_executor                 _writer;
  std::optional<cs::console_engine>       _consoles;
  std::unique_ptr<cdaemon::unix_listener> _listener;

public:
  listener_generation(const std::filesystem::path& socket, const std::filesystem::path& database) {
    _consoles.emplace(database);
    auto created = cdaemon::unix_listener::create({
        .socket_            = socket,
        .principal_         = std::string(host_principal),
        .scopes_            = {"centurion.local.v1"},
        .database_path_     = database,
        .io_executor_       = &_io,
        .blocking_executor_ = &_blocking,
        .writer_executor_   = &_writer,
        .console_engine_    = &*_consoles,
    });
    INFO((created.has_value() ? std::string{} : created.error()));
    REQUIRE(created.has_value());
    _listener = std::move(*created);
  }

  listener_generation(const listener_generation&)                    = delete;
  auto operator=(const listener_generation&) -> listener_generation& = delete;
  listener_generation(listener_generation&&)                         = delete;
  auto operator=(listener_generation&&) -> listener_generation&      = delete;
};

/**
 * @brief An owned child process, killed and reaped by destruction.
 *
 * This exists because a leaked one is not merely untidy, it is *contagious*. The host these cases spawn holds
 * a handler that parks forever, and the extension dispatcher waits for its owned work by spinning
 * (`while (owned_work.active() != 0) co_await sleep_for(zero)`), so a parked handler pegs a core for as long
 * as its process lives. A Catch2 assertion that fails between the spawn and the kill unwinds straight past
 * the kill, and that child then survives the whole executable -- slowing every later case enough to turn a
 * bounded wait into a `deadline_exceeded` somewhere unrelated. One real failure would be reported as several,
 * and the extra ones would look like flakes rather than like its consequences. Destruction is the only
 * placement that survives an unwind.
 *
 * `stop()` is idempotent, so a case that ends its child deliberately -- which is the point of the crash and
 * restart cases -- still gets the wait status it needs, and the destructor then does nothing.
 */
class spawned_child {
  ::pid_t _pid{};
  int     _status{};
  bool    _reaped{};

public:
  explicit spawned_child(::pid_t pid) : _pid(pid) {
  }

  ~spawned_child() {
    stop();
  }

  spawned_child(const spawned_child&)                    = delete;
  auto operator=(const spawned_child&) -> spawned_child& = delete;
  spawned_child(spawned_child&&)                         = delete;
  auto operator=(spawned_child&&) -> spawned_child&      = delete;

  /**
   * @brief Kill and reap the child if it is still running.
   * @return The wait status, or `std::nullopt` when the child was already reaped by an earlier call.
   */
  auto stop() -> std::optional<int> {
    if (_reaped) {
      return std::nullopt;
    }
    _reaped = true;
    if (::kill(_pid, SIGKILL) != 0) {
      return std::nullopt;
    }
    if (::waitpid(_pid, &_status, 0) != _pid) {
      return std::nullopt;
    }
    return _status;
  }
};

/**
 * @brief Spawn `centurion_consumer_host_fixture` as a separate consumer host process.
 *
 * `posix_spawn` rather than `fork`: this process already holds gRPC's own threads and locks by the time the
 * cases that need a host run, and forking copies that state into a child where those threads do not exist.
 * See `consumer_host_main.cpp`'s header for the failure that produced.
 *
 * @param database Migrated database the host attaches to.
 * @param socket Owner-only socket the host serves.
 * @param port Loopback port the runtime's TCP adapter is given; required even for a Unix-only host.
 * @param park_on_first Whether the host's handler parks on the first activity rather than the second.
 * @param marker Path prefix the host's handler writes a per-activity dispatch marker to.
 * @return The owned child.
 */
inline auto spawn_consumer_host(const std::filesystem::path& database, const std::filesystem::path& socket, std::uint16_t port,
                                bool park_on_first, const std::filesystem::path& marker) -> std::unique_ptr<spawned_child> {
  std::string binary(CENTURION_CONSUMER_HOST_BINARY);
  std::string migrations(CENTURION_MIGRATIONS);
  std::string database_argument(database.string());
  std::string socket_argument(socket.string());
  std::string port_argument(std::to_string(port));
  std::string park_argument(park_on_first ? "1" : "0");
  std::string marker_argument(marker.string());

  std::array<char*, 8> arguments{binary.data(),        migrations.data(),    database_argument.data(), socket_argument.data(),
                                 port_argument.data(), park_argument.data(), marker_argument.data(),   nullptr};
  ::pid_t              pid     = 0;
  const int            spawned = ::posix_spawn(&pid, binary.c_str(), nullptr, nullptr, arguments.data(), ::environ);
  INFO(std::format("posix_spawn of {} returned {}", binary, spawned));
  REQUIRE(spawned == 0);
  return std::make_unique<spawned_child>(pid);
}

/**
 * @brief Report whether the owner-only socket exists, is owner-owned, and accepts a connection.
 *
 * Used to wait for a host in another process to become serviceable. Existence alone is not readiness: the
 * path is created before the adapter is listening on some paths, and a stale path can outlive its owner.
 */
inline auto socket_ready(const std::filesystem::path& socket_path) -> bool {
  struct ::stat status{};
  if (::lstat(socket_path.c_str(), &status) != 0 || !S_ISSOCK(status.st_mode) || status.st_uid != ::geteuid() ||
      (status.st_mode & 0077U) != 0U) {
    return false;
  }
  const int socket_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (socket_fd < 0) {
    return false;
  }
  ::sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto native  = socket_path.native();
  if (native.size() + 1U > sizeof(address.sun_path)) {
    ::close(socket_fd);
    return false;
  }
  std::memcpy(address.sun_path, native.c_str(), native.size() + 1U);
  const bool connected = ::connect(socket_fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0;
  ::close(socket_fd);
  return connected;
}

/**
 * @brief Reserve a loopback port the runtime's TCP adapter can bind.
 *
 * Needed even by a composition that wants only the owner-only Unix socket: `runtime_configuration` composes
 * both behind the single `transport_.enabled_` gate. That coupling is a consumer-facing wart
 * `docs/library-consumption.md` records rather than one this suite works around.
 */
inline auto reserve_ephemeral_port() -> std::uint16_t {
  const int socket_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (socket_fd < 0) {
    return 0;
  }
  ::sockaddr_in address{};
  address.sin_family      = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port        = 0;
  std::uint16_t reserved  = 0;
  if (::bind(socket_fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0) {
    ::socklen_t length = sizeof(address);
    if (::getsockname(socket_fd, reinterpret_cast<::sockaddr*>(&address), &length) == 0) {
      reserved = ntohs(address.sin_port);
    }
  }
  ::close(socket_fd);
  return reserved;
}

} // namespace consumer_fixture
