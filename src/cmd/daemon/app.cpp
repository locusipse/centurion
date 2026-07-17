module;

#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <unistd.h>

module centurion.daemon;

import centurion.config;
import centurion.daemon.engine;
import centurion.protocol;
import std;

namespace centurion::daemon {
namespace {

volatile std::sig_atomic_t shutdown_requested = 0;

extern "C" auto handle_shutdown_signal(int) -> void {
  shutdown_requested = 1;
}

auto resolve_listener_port(const configuration& configuration) -> std::expected<std::uint16_t, std::string> {
  if (configuration.listener_port_) {
    return *configuration.listener_port_;
  }
  auto layout = config::resolve_paths(configuration.config_directory_override_);
  if (!layout) {
    return std::unexpected(std::format("resolve ~/.centurion layout: {}", layout.error().message()));
  }
  if (auto ensured = config::ensure_directory(*layout); !ensured) {
    return std::unexpected(std::format("ensure ~/.centurion directory: {}", ensured.error().message()));
  }
  auto port = config::resolve_endpoint_port(*layout);
  if (!port) {
    return std::unexpected(std::format("resolve loopback endpoint port: {}", port.error().message()));
  }
  return *port;
}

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

auto parse_arguments(int argc, char** argv) -> std::expected<configuration, std::string> {
  configuration result{.database_path_ = "centurion.db"};
  result.enable_listener_ = true;
  if (const char* value = std::getenv("CENTURION_CLIPROXYAPI_URL"); value != nullptr && std::string_view(value).size() > 0U) {
    result.model_base_url_ = value;
  }
  if (const char* value = std::getenv("CENTURION_CLIPROXYAPI_API_KEY"); value != nullptr && std::string_view(value).size() > 0U) {
    result.model_api_key_ = value;
  }
  if (const char* value = std::getenv("CENTURION_TRUSTED_HTTP_HOSTNAMES"); value != nullptr) {
    for (const auto hostname : std::string_view(value) | std::views::split(',')) {
      auto text = hostname | std::ranges::to<std::string>();
      if (!text.empty()) {
        result.trusted_http_hostnames_.push_back(std::move(text));
      }
    }
  }
  const std::span arguments(argv, static_cast<std::size_t>(argc));
  for (std::size_t index = 1; index < arguments.size(); ++index) {
    const std::string_view argument(arguments[index]);
    if (argument == "--database") {
      if (++index >= arguments.size()) {
        return std::unexpected("--database requires a path");
      }
      result.database_path_ = arguments[index];
    } else if (argument == "--migrations") {
      if (++index >= arguments.size()) {
        return std::unexpected("--migrations requires a path");
      }
      result.migrations_path_ = arguments[index];
    } else if (argument == "--once") {
      result.mode_ = run_mode::once;
    } else if (argument == "--migrate-only") {
      result.mode_ = run_mode::migrate_only;
    } else if (argument == "--healthcheck") {
      result.mode_ = run_mode::healthcheck;
    } else if (argument == "--no-listen") {
      result.enable_listener_ = false;
    } else if (argument == "--listen-port") {
      if (++index >= arguments.size()) {
        return std::unexpected("--listen-port requires a TCP port");
      }
      std::uint16_t parsed{};
      const auto    text                 = std::string_view(arguments[index]);
      const auto [end, conversion_error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
      if (conversion_error != std::errc{} || end != text.data() + text.size()) {
        return std::unexpected("--listen-port requires a TCP port");
      }
      result.listener_port_ = parsed;
    } else if (argument == "--start") {
      result.start_run_ = true;
    } else if (argument == "--start-input") {
      if (++index >= arguments.size()) {
        return std::unexpected("--start-input requires a JSON string");
      }
      result.start_input_json_ = arguments[index];
    } else if (argument == "--start-request-id") {
      if (++index >= arguments.size()) {
        return std::unexpected("--start-request-id requires a UUIDv7");
      }
      result.start_request_id_ = std::string(arguments[index]);
    } else if (argument == "--max-activities") {
      if (++index >= arguments.size()) {
        return std::unexpected("--max-activities requires a positive integer");
      }
      std::size_t parsed{};
      const auto  text                   = std::string_view(arguments[index]);
      const auto [end, conversion_error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
      if (conversion_error != std::errc{} || end != text.data() + text.size() || parsed == 0) {
        return std::unexpected("--max-activities requires a positive integer");
      }
      result.max_activity_concurrency_ = parsed;
    } else if (argument == "--max-workflows") {
      if (++index >= arguments.size()) {
        return std::unexpected("--max-workflows requires a positive integer");
      }
      std::size_t parsed{};
      const auto  text                   = std::string_view(arguments[index]);
      const auto [end, conversion_error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
      if (conversion_error != std::errc{} || end != text.data() + text.size() || parsed == 0) {
        return std::unexpected("--max-workflows requires a positive integer");
      }
      result.max_workflow_concurrency_ = parsed;
    } else {
      return std::unexpected(std::format("unknown argument {}", argument));
    }
  }
  return result;
}

auto to_engine_mode(run_mode mode) -> engine_mode {
  switch (mode) {
  case run_mode::continuous:
    return engine_mode::continuous;
  case run_mode::once:
    return engine_mode::once;
  case run_mode::migrate_only:
    return engine_mode::migrate_only;
  case run_mode::healthcheck:
    break;
  }
  std::unreachable();
}

auto to_engine_model_child_fault(model_child_fault fault) -> engine_model_child_fault {
  switch (fault) {
  case model_child_fault::none:
    return engine_model_child_fault::none;
  case model_child_fault::rejected:
    return engine_model_child_fault::rejected;
  case model_child_fault::exception:
    return engine_model_child_fault::exception;
  case model_child_fault::no_outcome:
    return engine_model_child_fault::no_outcome;
  }
  std::unreachable();
}

} // namespace

auto run(configuration configuration) -> std::expected<void, std::string> {
  if (configuration.mode_ == run_mode::healthcheck) {
    auto port = resolve_listener_port(configuration);
    if (!port) {
      return std::unexpected(std::move(port.error()));
    }
    if (!probe_listener(*port)) {
      return std::unexpected(std::format("loopback TCP listener on 127.0.0.1:{} did not accept a connection", *port));
    }
    spdlog::info("healthcheck: loopback TCP listener on 127.0.0.1:{} is accepting", *port);
    return {};
  }

  const auto migrations_path =
      configuration.migrations_path_.empty() ? std::filesystem::path(CENTURION_MIGRATIONS) : configuration.migrations_path_;
  engine runtime(engine_configuration{
      .database_path_              = configuration.database_path_,
      .migrations_path_            = migrations_path,
      .mode_                       = to_engine_mode(configuration.mode_),
      .max_activity_concurrency_   = configuration.max_activity_concurrency_,
      .max_workflow_concurrency_   = configuration.max_workflow_concurrency_,
      .poll_interval_              = configuration.activity_poll_interval_,
      .start_run_                  = configuration.start_run_,
      .start_input_json_           = std::move(configuration.start_input_json_),
      .start_request_id_           = std::move(configuration.start_request_id_),
      .enable_listener_            = configuration.enable_listener_,
      .listener_port_              = configuration.listener_port_,
      .config_directory_override_  = std::move(configuration.config_directory_override_),
      .listener_token_             = std::move(configuration.listener_token_),
      .model_base_url_             = std::move(configuration.model_base_url_),
      .trusted_http_hostnames_     = std::move(configuration.trusted_http_hostnames_),
      .model_api_key_              = std::move(configuration.model_api_key_),
      .model_child_fault_          = to_engine_model_child_fault(configuration.model_child_fault_),
      .tool_turn_fault_hook_       = std::move(configuration.tool_turn_fault_hook_),
      .agent_turn_clock_           = std::move(configuration.agent_turn_clock_),
      .workspace_read_tool_limits_ = configuration.workspace_read_tool_limits_,
  });
  if (auto initialized = runtime.initialize(); !initialized) {
    return std::unexpected(std::string(initialized.error().message()));
  }

  if (configuration.mode_ == run_mode::continuous) {
    shutdown_requested            = 0;
    const auto previous_interrupt = std::signal(SIGINT, handle_shutdown_signal);
    const auto previous_terminate = std::signal(SIGTERM, handle_shutdown_signal);
    while (shutdown_requested == 0 && !configuration.shutdown_token_.stop_requested() && runtime.running()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::signal(SIGINT, previous_interrupt);
    std::signal(SIGTERM, previous_terminate);
  }
  if (auto stopped = runtime.shutdown(); !stopped) {
    return std::unexpected(std::string(stopped.error().message()));
  }
  return {};
}

auto run(int argc, char** argv) -> int {
  auto configuration = parse_arguments(argc, argv);
  if (!configuration) {
    spdlog::error("{}", configuration.error());
    return 2;
  }
  spdlog::info("centuriond starting (API {})", centurion::protocol::api_package());
  auto result = run(std::move(*configuration));
  if (!result) {
    spdlog::error("centuriond failed: {}", result.error());
    return 1;
  }
  spdlog::info("centuriond stopped cleanly");
  return 0;
}

} // namespace centurion::daemon
