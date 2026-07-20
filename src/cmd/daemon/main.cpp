// centuriond entry point. Process-level concerns only: the healthcheck probe,
// startup logging, and exit codes. The command-line surface and
// effective-configuration assembly live in centurion.daemon.config; the
// centurion.daemon module exposes only the embeddable runtime lifecycle
// consumed by this binary and the tests.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

import centurion.argparse;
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
  auto result = centurion::daemon::run(std::move(invocation->configuration_));
  if (!result) {
    etc::log::error("centuriond failed: {}", result.error());
    return 1;
  }
  etc::log::info("centuriond stopped cleanly");
  return 0;
}
