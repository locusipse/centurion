/**
 * @file
 * @brief Healthcheck probe endpoint policy for daemon-owned listeners.
 */
export module centurion.daemon.healthcheck;

import std;

namespace centurion::daemon {

/** @brief A parsed TCP endpoint used by the healthcheck socket-accept probe. */
export struct healthcheck_endpoint {
  std::string   host_;   /**< @brief Connectable hostname or loopback address. */
  std::uint16_t port_{}; /**< @brief TCP port for the healthcheck probe. */
};

/**
 * @brief Convert a remote listener bind into a connectable healthcheck endpoint.
 * @param bind Configured `host:port` or `[ipv6]:port` remote listener bind.
 * @return The loopback-normalized probe endpoint, or `std::nullopt` when the
 *         bind cannot be safely probed.
 */
export auto remote_probe_endpoint(std::string_view bind) -> std::optional<healthcheck_endpoint> {
  const auto colon = bind.rfind(':');
  if (colon == std::string_view::npos || colon + 1 >= bind.size()) {
    return std::nullopt;
  }
  auto host = bind.substr(0, colon);
  if (host.empty()) {
    return std::nullopt;
  }
  if (host.front() == '[') {
    if (host.size() < 3U || host.back() != ']') {
      return std::nullopt;
    }
    host.remove_prefix(1U);
    host.remove_suffix(1U);
  } else if (host.find(':') != std::string_view::npos) {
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
  // A wildcard is bind-only: its loopback equivalent is the only local
  // destination that preserves the healthcheck's socket-accept contract.
  if (host == "0.0.0.0") {
    host = "127.0.0.1";
  } else if (host == "::") {
    host = "::1";
  }
  return healthcheck_endpoint{.host_ = std::string(host), .port_ = static_cast<std::uint16_t>(value)};
}

} // namespace centurion::daemon
