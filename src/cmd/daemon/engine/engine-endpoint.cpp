module centurion.daemon;

import :core;
import :endpoint;
import :error;

import centurion.config;
import std;

namespace centurion::daemon {

auto resolve_listener_port(const engine_configuration& configuration) -> std::expected<std::uint16_t, error> {
  if (configuration.listener_port_) {
    return *configuration.listener_port_;
  }
  auto layout = config::resolve_paths(configuration.config_directory_override_);
  if (!layout) {
    return std::unexpected(error(error_code::endpoint, std::format("resolve ~/.centurion layout: {}", layout.error().message())));
  }
  if (auto ensured = config::ensure_directory(*layout); !ensured) {
    return std::unexpected(
        error(error_code::endpoint, std::format("ensure ~/.centurion directory: {}", ensured.error().message())));
  }
  auto port = config::resolve_endpoint_port(*layout);
  if (!port) {
    return std::unexpected(
        error(error_code::endpoint, std::format("resolve loopback endpoint port: {}", port.error().message())));
  }
  return *port;
}

auto resolve_listener_token(const engine_configuration& configuration) -> std::expected<std::string, error> {
  if (configuration.listener_token_) {
    return *configuration.listener_token_;
  }
  auto layout = config::resolve_paths(configuration.config_directory_override_);
  if (!layout) {
    return std::unexpected(error(error_code::endpoint, std::format("resolve ~/.centurion layout: {}", layout.error().message())));
  }
  if (auto ensured = config::ensure_directory(*layout); !ensured) {
    return std::unexpected(
        error(error_code::endpoint, std::format("ensure ~/.centurion directory: {}", ensured.error().message())));
  }
  auto token = config::ensure_bearer_token(*layout);
  if (!token) {
    return std::unexpected(
        error(error_code::endpoint, std::format("resolve loopback bearer token: {}", token.error().message())));
  }
  return std::move(*token);
}

auto container_bind_opt_in() -> bool {
  const char* value = std::getenv("CENTURION_CONTAINER_BIND");
  return value != nullptr && std::string_view(value) == "1";
}

} // namespace centurion::daemon
