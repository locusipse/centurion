// centuriond entry point. Process-level concerns only: the healthcheck probe,
// startup logging, and exit codes. The command-line surface and
// effective-configuration assembly live in centurion.daemon.config; the
// centurion.daemon module exposes only the embeddable runtime lifecycle
// consumed by this binary and the tests.
#include <arpa/inet.h>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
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

// Owner-only Unix socket-accept probe. A successful connect() proves the
// composed local gRPC listener is bound and accepting; no gRPC handshake is
// attempted — this mirrors the loopback socket-accept readiness probe.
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

// Parse the port of a `host:port` / `[ipv6]:port` bind. Returns nullopt for an
// unparseable bind or an ephemeral `:0`, whose real port a separate healthcheck
// process cannot know and therefore does not probe.
auto bind_port(std::string_view bind) -> std::optional<std::uint16_t> {
  const auto colon = bind.rfind(':');
  if (colon == std::string_view::npos || colon + 1 >= bind.size()) {
    return std::nullopt;
  }
  std::uint32_t value = 0;
  for (const char digit : bind.substr(colon + 1)) {
    if (digit < '0' || digit > '9') {
      return std::nullopt;
    }
    value = value * 10 + static_cast<std::uint32_t>(digit - '0');
    if (value > 65535U) {
      return std::nullopt;
    }
  }
  if (value == 0) {
    return std::nullopt;
  }
  return static_cast<std::uint16_t>(value);
}

// Socket-accept probe against an already-running daemon's composed listener set
// (task daemon-healthcheck / ADR-0032): the compose healthcheck depends on this
// exit code. The daemon is ready only when every admitted listener — loopback
// TCP plus the composed owner-only Unix listener and, when enabled, the remote
// TLS bind — is accepting. `load_invocation` resolves each endpoint through the
// same tiers and frozen snapshot the daemon itself uses, so the probes target
// exactly what the daemon bound.
auto run_healthcheck(const configuration& configuration) -> int {
  const std::uint16_t port = configuration.listener_port_.value_or(cfg::default_endpoint_port);
  if (!probe_listener(port)) {
    etc::log::error("centuriond failed: loopback TCP listener on 127.0.0.1:{} did not accept a connection", port);
    return 1;
  }

  const auto& service_plane = configuration.service_plane_;
  const bool  compose       = configuration.enable_listener_ && !service_plane.local_.socket_.empty();

  if (compose && service_plane.local_.enabled_) {
    if (!probe_unix(service_plane.local_.socket_)) {
      etc::log::error("centuriond failed: owner-only Unix listener at {} did not accept a connection",
                      service_plane.local_.socket_.string());
      return 1;
    }
    etc::log::info("healthcheck: owner-only Unix listener at {} is accepting", service_plane.local_.socket_.string());
  }

  if (compose && service_plane.remote_.enabled_) {
    if (const auto remote_port = bind_port(service_plane.remote_.bind_)) {
      if (!probe_listener(*remote_port)) {
        etc::log::error("centuriond failed: remote TLS listener on {} did not accept a connection", service_plane.remote_.bind_);
        return 1;
      }
      etc::log::info("healthcheck: remote TLS listener on {} is accepting", service_plane.remote_.bind_);
    }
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
  auto result = centurion::daemon::run(std::move(invocation->configuration_));
  if (!result) {
    etc::log::error("centuriond failed: {}", result.error());
    return 1;
  }
  etc::log::info("centuriond stopped cleanly");
  return 0;
}
