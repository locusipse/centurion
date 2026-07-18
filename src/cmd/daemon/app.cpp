module;

#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <unistd.h>

module centurion.daemon;

import centurion.argparse;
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

auto parse_arguments(int argc, char** argv) -> std::expected<configuration, argparse::parse_exit> {
  configuration result{.database_path_ = "centurion.db"};
  result.enable_listener_ = true;

  bool                     once         = false;
  bool                     migrate_only = false;
  bool                     healthcheck  = false;
  bool                     no_listen    = false;
  std::string              model_base_url;
  std::string              model_api_key;
  std::vector<std::string> trusted_hostnames;

  argparse::command root("centuriond", "centurion workflow agent runner daemon");
  root.add_option("--database", result.database_path_, "SQLite database path");
  root.add_option("--migrations", result.migrations_path_, "SQL migration directory (empty selects the build default)");
  root.add_flag("--once", once, "drain ready work, then exit");
  root.add_flag("--migrate-only", migrate_only, "apply migrations, then exit");
  root.add_flag("--healthcheck", healthcheck, "probe the loopback TCP listener, then exit");
  root.add_flag("--no-listen", no_listen, "disable the loopback TCP listener");
  root.add_option("--listen-port", result.listener_port_, "explicit loopback TCP port").positive();
  root.add_flag("--start", result.start_run_, "start the builtin workflow through the embedded service");
  root.add_option("--start-input", result.start_input_json_, "canonical JSON input for --start");
  root.add_option("--start-request-id", result.start_request_id_, "UUIDv7 idempotency key for --start");
  root.add_option("--max-activities", result.max_activity_concurrency_, "logical activity admission bound").positive();
  root.add_option("--max-workflows", result.max_workflow_concurrency_, "workflow evaluation admission bound").positive();
  root.add_option("--model-base-url", model_base_url, "CLIProxyAPI base URL").envname("CENTURION_CLIPROXYAPI_URL");
  root.add_option("--model-api-key", model_api_key, "CLIProxyAPI bearer credential").envname("CENTURION_CLIPROXYAPI_API_KEY");
  root.add_option("--trusted-http-hostname", trusted_hostnames, "DNS names allowed for the model transport")
      .envname("CENTURION_TRUSTED_HTTP_HOSTNAMES")
      .delimiter(',');

  const std::span               argument_values(argv, static_cast<std::size_t>(argc));
  std::vector<std::string_view> arguments;
  arguments.reserve(argument_values.size() > 0 ? argument_values.size() - 1U : 0U);
  for (std::size_t index = 1; index < argument_values.size(); ++index) {
    arguments.emplace_back(argument_values[index]);
  }
  if (auto outcome = root.parse(arguments); !outcome) {
    return std::unexpected(std::move(outcome.error()));
  }

  // Lifecycle flags escalate: a healthcheck outranks migrate-only, which
  // outranks a single drain pass.
  if (once) {
    result.mode_ = run_mode::once;
  }
  if (migrate_only) {
    result.mode_ = run_mode::migrate_only;
  }
  if (healthcheck) {
    result.mode_ = run_mode::healthcheck;
  }
  result.enable_listener_ = !no_listen;
  if (!model_base_url.empty()) {
    result.model_base_url_ = std::move(model_base_url);
  }
  if (!model_api_key.empty()) {
    result.model_api_key_ = std::move(model_api_key);
  }
  for (auto& hostname : trusted_hostnames) {
    if (!hostname.empty()) {
      result.trusted_http_hostnames_.push_back(std::move(hostname));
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
      .model_http_fetch_           = std::move(configuration.model_http_fetch_),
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
    if (configuration.error().help_) {
      std::println("{}", configuration.error().message_);
      return 0;
    }
    spdlog::error("{}", configuration.error().message_);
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
