// centuriond composition root. The whole command-line surface and every
// process-level concern (argument parsing, effective-configuration assembly,
// the healthcheck probe, startup logging, exit codes) live here; the
// centurion.daemon module exposes only the embeddable runtime lifecycle
// consumed by this binary and the tests.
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

namespace cfg = centurion::config;

using centurion::daemon::configuration;
using centurion::daemon::run_mode;

// Validators shared by the schema entries below.
constexpr auto positive = [](const cfg::value& candidate) -> bool { return std::get<std::int64_t>(candidate) > 0; };
constexpr auto tcp_port = [](const cfg::value& candidate) -> bool {
  const auto port = std::get<std::int64_t>(candidate);
  return port >= 1 && port <= 65535;
};

// The daemon's configuration schema — the built-in tier of the GAP-011
// precedence order. Keys are flat (undotted) so the documented
// `~/.centurion/config` shape (`{"port": ...}`) and the `CENTURION_PORT`
// variable name stay exactly as README.md specifies; the other keys extend
// that same surface additively.
constexpr auto daemon_schema = cfg::schema{
    cfg::entry{.key_         = "port",
               .default_     = cfg::value{std::int64_t{cfg::default_endpoint_port}},
               .description_ = "loopback TCP listener port",
               .validator_   = tcp_port},
    cfg::entry{
        .key_ = "database", .default_ = cfg::value{std::string_view{"centurion.db"}}, .description_ = "SQLite database path"},
    cfg::entry{.key_         = "migrations",
               .default_     = cfg::value{std::string_view{""}},
               .description_ = "SQL migration directory (empty selects the build default)"},
    cfg::entry{.key_ = "listen", .default_ = cfg::value{true}, .description_ = "start the loopback TCP listener"},
    cfg::entry{.key_         = "max_activities",
               .default_     = cfg::value{std::int64_t{4}},
               .description_ = "logical activity admission bound",
               .validator_   = positive},
    cfg::entry{.key_         = "max_workflows",
               .default_     = cfg::value{std::int64_t{1}},
               .description_ = "workflow evaluation admission bound",
               .validator_   = positive},
};
static_assert(daemon_schema.is_valid());

// One parsed invocation: the daemon configuration plus the healthcheck
// request, which is a process-level probe rather than a runtime mode.
struct invocation {
  configuration configuration_;
  bool          healthcheck_{false};
};

// Parse the command line, then assemble the effective configuration by
// layering the GAP-011 override tiers over the schema defaults, each level
// overriding the last: `~/.centurion/config` (JSON) < `CENTURION_*`
// environment variables < explicit flags. Configuration failures surface as
// non-help parse_exit errors: a bad file, variable, or flag value makes the
// invocation invalid either way.
auto load_invocation(int argc, char** argv) -> std::expected<invocation, centurion::argparse::parse_exit> {
  invocation result{};
  auto&      configuration = result.configuration_;

  bool                              once         = false;
  bool                              migrate_only = false;
  bool                              no_listen    = false;
  std::optional<std::string>        database;
  std::optional<std::string>        migrations;
  std::optional<unsigned short>     listen_port;
  std::optional<unsigned long long> max_activities;
  std::optional<unsigned long long> max_workflows;
  std::string                       model_base_url;
  std::string                       model_api_key;
  std::vector<std::string>          trusted_hostnames;

  centurion::argparse::command root("centuriond", "centurion workflow agent runner daemon");
  root.add_option("--database", database, "SQLite database path");
  root.add_option("--migrations", migrations, "SQL migration directory (empty selects the build default)");
  root.add_flag("--once", once, "drain ready work, then exit");
  root.add_flag("--migrate-only", migrate_only, "apply migrations, then exit");
  root.add_flag("--healthcheck", result.healthcheck_, "probe the loopback TCP listener, then exit");
  root.add_flag("--no-listen", no_listen, "disable the loopback TCP listener");
  root.add_option("--listen-port", listen_port, "explicit loopback TCP port").positive();
  root.add_flag("--start", configuration.start_run_, "start the builtin workflow through the embedded service");
  root.add_option("--start-input", configuration.start_input_json_, "canonical JSON input for --start");
  root.add_option("--start-request-id", configuration.start_request_id_, "UUIDv7 idempotency key for --start");
  root.add_option("--max-activities", max_activities, "logical activity admission bound").positive();
  root.add_option("--max-workflows", max_workflows, "workflow evaluation admission bound").positive();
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

  // Tiered configuration assembly over the schema defaults.
  const auto layout = cfg::resolve_paths(configuration.config_directory_override_);
  if (!layout) {
    return std::unexpected(centurion::argparse::parse_exit{
        .help_ = false, .message_ = std::format("resolve ~/.centurion layout: {}", layout.error().message())});
  }

  cfg::builder<daemon_schema> assembling;
  const auto apply = [](std::expected<void, cfg::error> applied) -> std::optional<centurion::argparse::parse_exit> {
    if (applied) {
      return std::nullopt;
    }
    return centurion::argparse::parse_exit{.help_ = false, .message_ = std::string(applied.error().message())};
  };
  if (auto failed = apply(assembling.apply_json_file(layout->config_))) {
    return std::unexpected(std::move(*failed));
  }
  if (auto failed = apply(assembling.apply_environment("CENTURION_"))) {
    return std::unexpected(std::move(*failed));
  }
  if (database) {
    if (auto failed = apply(assembling.set("database", std::move(*database)))) {
      return std::unexpected(std::move(*failed));
    }
  }
  if (migrations) {
    if (auto failed = apply(assembling.set("migrations", std::move(*migrations)))) {
      return std::unexpected(std::move(*failed));
    }
  }
  if (listen_port) {
    if (auto failed = apply(assembling.set("port", std::int64_t{*listen_port}))) {
      return std::unexpected(std::move(*failed));
    }
  }
  if (no_listen) {
    if (auto failed = apply(assembling.set("listen", false))) {
      return std::unexpected(std::move(*failed));
    }
  }
  if (max_activities) {
    if (auto failed = apply(assembling.set("max_activities", static_cast<std::int64_t>(*max_activities)))) {
      return std::unexpected(std::move(*failed));
    }
  }
  if (max_workflows) {
    if (auto failed = apply(assembling.set("max_workflows", static_cast<std::int64_t>(*max_workflows)))) {
      return std::unexpected(std::move(*failed));
    }
  }

  const auto effective                    = std::move(assembling).freeze();
  configuration.database_path_            = std::string(effective.get<"database">());
  configuration.migrations_path_          = std::string(effective.get<"migrations">());
  configuration.enable_listener_          = effective.get<"listen">();
  configuration.listener_port_            = static_cast<std::uint16_t>(effective.get<"port">());
  configuration.max_activity_concurrency_ = static_cast<std::size_t>(effective.get<"max_activities">());
  configuration.max_workflow_concurrency_ = static_cast<std::size_t>(effective.get<"max_workflows">());
  return result;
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
// `load_invocation` resolves the port through the same tiers the daemon
// itself uses, so the probe targets the port the daemon actually bound.
auto run_healthcheck(const configuration& configuration) -> int {
  const std::uint16_t port = configuration.listener_port_.value_or(cfg::default_endpoint_port);
  if (!probe_listener(port)) {
    centurion::log::error("centuriond failed: loopback TCP listener on 127.0.0.1:{} did not accept a connection", port);
    return 1;
  }
  centurion::log::info("healthcheck: loopback TCP listener on 127.0.0.1:{} is accepting", port);
  return 0;
}

} // namespace

auto main(int argc, char** argv) -> int {
  auto invocation = load_invocation(argc, argv);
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
