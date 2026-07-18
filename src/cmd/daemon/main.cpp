// centuriond composition root. The whole command-line surface and every
// process-level concern (argument parsing, the healthcheck probe, startup
// logging, exit codes) live here; the centurion.daemon module exposes only the
// embeddable runtime lifecycle consumed by this binary and the tests.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

import centurion.argparse;
import centurion.config;
import centurion.daemon;
import centurion.log;
import centurion.protocol;
import std;

namespace {

using centurion::daemon::configuration;
using centurion::daemon::run_mode;

// One parsed invocation: the daemon configuration plus the healthcheck
// request, which is a process-level probe rather than a runtime mode.
struct invocation {
  configuration configuration_;
  bool          healthcheck_{false};
};

auto parse_arguments(int argc, char** argv) -> std::expected<invocation, centurion::argparse::parse_exit> {
  invocation result{.configuration_ = {.database_path_ = "centurion.db"}};
  auto&      configuration    = result.configuration_;
  configuration.enable_listener_ = true;

  bool                     once         = false;
  bool                     migrate_only = false;
  bool                     no_listen    = false;
  std::string              model_base_url;
  std::string              model_api_key;
  std::vector<std::string> trusted_hostnames;

  centurion::argparse::command root("centuriond", "centurion workflow agent runner daemon");
  root.add_option("--database", configuration.database_path_, "SQLite database path");
  root.add_option("--migrations", configuration.migrations_path_, "SQL migration directory (empty selects the build default)");
  root.add_flag("--once", once, "drain ready work, then exit");
  root.add_flag("--migrate-only", migrate_only, "apply migrations, then exit");
  root.add_flag("--healthcheck", result.healthcheck_, "probe the loopback TCP listener, then exit");
  root.add_flag("--no-listen", no_listen, "disable the loopback TCP listener");
  root.add_option("--listen-port", configuration.listener_port_, "explicit loopback TCP port").positive();
  root.add_flag("--start", configuration.start_run_, "start the builtin workflow through the embedded service");
  root.add_option("--start-input", configuration.start_input_json_, "canonical JSON input for --start");
  root.add_option("--start-request-id", configuration.start_request_id_, "UUIDv7 idempotency key for --start");
  root.add_option("--max-activities", configuration.max_activity_concurrency_, "logical activity admission bound").positive();
  root.add_option("--max-workflows", configuration.max_workflow_concurrency_, "workflow evaluation admission bound").positive();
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

  // Lifecycle flags escalate: migrate-only outranks a single drain pass, and a
  // healthcheck (handled before the runtime ever starts) outranks both.
  if (once) {
    configuration.mode_ = run_mode::once;
  }
  if (migrate_only) {
    configuration.mode_ = run_mode::migrate_only;
  }
  configuration.enable_listener_ = !no_listen;
  if (!model_base_url.empty()) {
    configuration.model_base_url_ = std::move(model_base_url);
  }
  if (!model_api_key.empty()) {
    configuration.model_api_key_ = std::move(model_api_key);
  }
  for (auto& hostname : trusted_hostnames) {
    if (!hostname.empty()) {
      configuration.trusted_http_hostnames_.push_back(std::move(hostname));
    }
  }
  return result;
}

auto resolve_listener_port(const configuration& configuration) -> std::expected<std::uint16_t, std::string> {
  if (configuration.listener_port_) {
    return *configuration.listener_port_;
  }
  auto layout = centurion::config::resolve_paths(configuration.config_directory_override_);
  if (!layout) {
    return std::unexpected(std::format("resolve ~/.centurion layout: {}", layout.error().message()));
  }
  if (auto ensured = centurion::config::ensure_directory(*layout); !ensured) {
    return std::unexpected(std::format("ensure ~/.centurion directory: {}", ensured.error().message()));
  }
  auto port = centurion::config::resolve_endpoint_port(*layout);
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

// Socket-accept probe against an already-running daemon's listener (task
// daemon-healthcheck): the compose healthcheck depends on this exit code.
auto run_healthcheck(const configuration& configuration) -> int {
  auto port = resolve_listener_port(configuration);
  if (!port) {
    centurion::log::error("centuriond failed: {}", port.error());
    return 1;
  }
  if (!probe_listener(*port)) {
    centurion::log::error("centuriond failed: loopback TCP listener on 127.0.0.1:{} did not accept a connection", *port);
    return 1;
  }
  centurion::log::info("healthcheck: loopback TCP listener on 127.0.0.1:{} is accepting", *port);
  return 0;
}

} // namespace

auto main(int argc, char** argv) -> int {
  auto invocation = parse_arguments(argc, argv);
  if (!invocation) {
    if (invocation.error().help_) {
      std::println("{}", invocation.error().message_);
      return 0;
    }
    centurion::log::error("{}", invocation.error().message_);
    return 2;
  }
  if (invocation->healthcheck_) {
    return run_healthcheck(invocation->configuration_);
  }
  centurion::log::info("centuriond starting (API {})", centurion::protocol::api_package());
  auto result = centurion::daemon::run(std::move(invocation->configuration_));
  if (!result) {
    centurion::log::error("centuriond failed: {}", result.error());
    return 1;
  }
  centurion::log::info("centuriond stopped cleanly");
  return 0;
}
