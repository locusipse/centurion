/**
 * @file
 * @brief Defines daemon-specific configuration composition and invocation policy.
 *
 * The module combines shared Centurion paths and service-plane settings with the closed daemon schema, environment,
 * CLI flags, container bind opt-in, store options, and engine configuration consumed by `centuriond` startup.
 * @see centurion.config
 * @see centurion.daemon
 * @see centurion.runtime.policy
 * @see centurion.daemon.workspace_tool_config
 */
export module centurion.daemon.config;

export import centurion.daemon.workspace_tool_config;

import centurion.config;
import centurion.crypto;
import centurion.daemon;
import centurion.runtime.policy;
import centurion.store;
import etc.argpcli;
import etc.config;
import std;

// The daemon's configuration policy: the built-in schema and the assembly of
// one invocation from it. Split out of main.cpp so the entry point holds only
// process concerns (the healthcheck probe, logging, exit codes).
//
// The schema and its validators are deliberately NOT exported. Nothing outside
// this module needs to name them, and keeping them internal means the tiering
// rules cannot be bypassed by reaching for the schema directly — callers get an
// already-assembled `invocation` or a parse error.

namespace centurion::daemon::config_policy {

namespace cfg  = centurion::config; // ~/.centurion layout half
namespace ecfg = etc::config;       // schema/loader half (ADR-0028)
namespace acli = etc::argpcli;

using centurion::daemon::run_mode;
using centurion::daemon::runtime_configuration;

// Validators shared by the schema entries below.
constexpr auto positive = [](const ecfg::value& candidate) -> bool { return std::get<std::int64_t>(candidate) > 0; };

/** @brief The two deployment topologies (tech spec D3). */
constexpr auto deployment_mode = [](const ecfg::value& candidate) -> bool {
  const auto mode = std::get<std::string_view>(candidate);
  return mode == "host_native" || mode == "containerised";
};

auto container_bind_opt_in() -> bool {
  const char* value = std::getenv("CENTURION_CONTAINER_BIND");
  return value != nullptr && std::string_view(value) == "1";
}
constexpr auto tcp_port = [](const ecfg::value& candidate) -> bool {
  const auto port = std::get<std::int64_t>(candidate);
  return port >= 1 && port <= 65535;
};

// The daemon's process and engine keys. They are flat (undotted) so the
// documented `~/.centurion/config` shape (`{"port": ...}`) and the
// `CENTURION_PORT` variable name stay exactly as README.md specifies; the
// other keys extend that same surface additively.
constexpr std::array process_entries{
    ecfg::entry{.key_         = "port",
                .default_     = ecfg::value{std::int64_t{cfg::default_endpoint_port}},
                .description_ = "loopback TCP listener port",
                .validator_   = tcp_port},
    ecfg::entry{
        .key_ = "database", .default_ = ecfg::value{std::string_view{"centurion.db"}}, .description_ = "SQLite database path"},
    ecfg::entry{.key_         = "migrations",
                .default_     = ecfg::value{std::string_view{""}},
                .description_ = "SQL migration directory (empty selects the build default)"},
    // Empty installs nothing and is not an error (ADR-0055): a daemon with no
    // bundle directory keeps exactly its previous behaviour.
    ecfg::entry{.key_         = "bundles_dir",
                .default_     = ecfg::value{std::string_view{""}},
                .description_ = "directory of workflow bundles installed at startup (empty installs none)"},
    // Empty grants no commands and is not an error, for the same reason
    // `bundles_dir` is not: a daemon with no command policy keeps exactly its
    // previous behaviour. A policy that IS configured and malformed fails
    // startup by name (ADR-0055's posture), because a silently smaller
    // allowlist looks like a permission puzzle at the call site.
    ecfg::entry{.key_         = "command_policy",
                .default_     = ecfg::value{std::string_view{""}},
                .description_ = "command policy document validated at startup (empty grants no commands)"},
    // Empty configures no vendor agent CLIs, keeping a daemon without the key
    // exactly as it was. A configured document that is malformed fails
    // startup by name, like `command_policy` (plan 1045 task 6592).
    ecfg::entry{.key_         = "providers",
                .default_     = ecfg::value{std::string_view{""}},
                .description_ = "provider configuration document naming the vendor agent CLIs this host may launch"},
    // Where the daemon runs (tech spec D3, task 6604). `containerised` does
    // not advertise or admit provider activities: a workflow requesting one is
    // a terminal authority violation, never a missing-executable error. The
    // installed image sets it through CENTURION_DEPLOYMENT.
    ecfg::entry{.key_         = "deployment",
                .default_     = ecfg::value{std::string_view{"host_native"}},
                .description_ = "deployment topology: host_native or containerised",
                .validator_   = deployment_mode},
    ecfg::entry{.key_ = "listen", .default_ = ecfg::value{true}, .description_ = "start the loopback TCP listener"},
    ecfg::entry{.key_         = "max_activities",
                .default_     = ecfg::value{std::int64_t{4}},
                .description_ = "logical activity admission bound",
                .validator_   = positive},
    ecfg::entry{.key_         = "max_workflows",
                .default_     = ecfg::value{std::int64_t{1}},
                .description_ = "workflow evaluation admission bound",
                .validator_   = positive},
};

// The runtime-policy keys this edge accepts by name, and the reason there is
// exactly one of them.
//
// `centurion::runtime_policy` owns a *closed* set of eleven lifecycle and
// budget keys, already validated and already fingerprinted. Until now nothing
// in the tree put a value into either of the two tiers
// `runtime_policy::resolve_configuration` reads, so every one of those eleven
// resolved from its compiled default, every provenance read `defaults`, and the
// effective-configuration fingerprint the host identity carries was a constant
// over every stock daemon ever started.
//
// The key is `idle_grace`, not `idle_grace_ms` (Planar decision 1095 amending
// decision 1075): the policy's closed set already spells it that way, and one
// setting must not acquire a second spelling across two closed-key systems.
// `idle_grace_ms` remains the *JSON field name* in the policy snapshot, which
// is a rendering of the resolved value and not a key anything may be set by --
// so `{"idle_grace_ms": ...}` is refused here as an unknown key, deliberately.
//
// The value is text because the policy's own grammar is text: `"2000ms"` or
// `"2s"`, with the unit suffix required. An empty string means "not set", which
// is what leaves the key resolving from its compiled default with `defaults`
// provenance. Nothing here re-validates the duration: `resolve_configuration`
// is the single authority on what a policy value may be, and a second validator
// spelled in this schema would be a second answer to the same question.
constexpr std::array policy_entries{
    ecfg::entry{.key_         = "idle_grace",
                .default_     = ecfg::value{std::string_view{""}},
                .description_ = "host idle-retirement grace with a required unit suffix, e.g. \"60s\" or \"2000ms\""},
};

// Concatenate two declaration groups into one entry array. The schema is a
// single flat set by construction — `builder`/`view` are templated on one
// schema object — so a group declared in another module is layered in here
// rather than resolved through a second, separately tiered loader.
template <std::size_t left_count, std::size_t right_count>
constexpr auto layered(const std::array<ecfg::entry, left_count>& left, const std::array<ecfg::entry, right_count>& right)
    -> std::array<ecfg::entry, left_count + right_count> {
  std::array<ecfg::entry, left_count + right_count> combined{};
  for (std::size_t index = 0; index < left_count; ++index) {
    combined[index] = left[index];
  }
  for (std::size_t index = 0; index < right_count; ++index) {
    combined[left_count + index] = right[index];
  }
  return combined;
}

// The daemon's configuration schema — the built-in tier of the GAP-011
// precedence order — composed from the process keys above and the
// workspace-tool keys owned by `centurion.daemon.workspace_tool_config`.
constexpr auto daemon_entries = layered(layered(process_entries, workspace_tool_entries), policy_entries);
constexpr ecfg::schema<daemon_entries.size()> daemon_schema{daemon_entries};
static_assert(daemon_schema.is_valid());

// Every declared key, and the only text a configuration diagnostic may echo.
constexpr auto declared_keys = [] {
  std::array<std::string_view, daemon_schema.size()> keys{};
  for (std::size_t index = 0; index < keys.size(); ++index) {
    keys[index] = daemon_schema.entries_[index].key_;
  }
  return keys;
}();

// The command-line surface as one consteval argpcli declaration (ADR-0028).
// Environment fallback, list splitting, and integer bounds are declaration
// data — enforced by the parser, not post-parse glue. Option indices below
// follow declaration order.
constexpr acli::capacities daemon_capacities{.max_text_ = 96, .max_options_ = 16};
using dcli = acli::declaration_profile<daemon_capacities>;

constexpr auto daemon_cli = dcli::cmd({
    .name_    = "centuriond",
    .summary_ = "centurion workflow agent runner daemon",
    .options_ = dcli::options(
        dcli::opt({.long_name_ = "--database", .description_ = "SQLite database path", .value_ = acli::value_kind::text}),
        dcli::opt({.long_name_   = "--migrations",
                   .description_ = "SQL migration directory (empty selects the build default)",
                   .value_       = acli::value_kind::text}),
        dcli::opt(
            {.long_name_ = "--once", .description_ = "drain ready work, then exit", .action_ = acli::option_action::set_true}),
        dcli::opt({.long_name_   = "--migrate-only",
                   .description_ = "apply migrations, then exit",
                   .action_      = acli::option_action::set_true}),
        dcli::opt({.long_name_   = "--healthcheck",
                   .description_ = "probe the loopback TCP listener, then exit",
                   .action_      = acli::option_action::set_true}),
        dcli::opt({.long_name_   = "--no-listen",
                   .description_ = "disable the loopback TCP listener",
                   .action_      = acli::option_action::set_true}),
        dcli::opt({.long_name_   = "--listen-port",
                   .description_ = "explicit loopback TCP port",
                   .value_       = acli::value_kind::unsigned_integer,
                   .minimum_     = 1,
                   .maximum_     = 65535}),
        dcli::opt({.long_name_   = "--start",
                   .description_ = "start the builtin workflow through the embedded service",
                   .action_      = acli::option_action::set_true}),
        dcli::opt({.long_name_   = "--start-input",
                   .description_ = "canonical JSON input for --start",
                   .value_       = acli::value_kind::text}),
        dcli::opt({.long_name_   = "--start-request-id",
                   .description_ = "UUIDv7 idempotency key for --start",
                   .value_       = acli::value_kind::text}),
        dcli::opt({.long_name_   = "--max-activities",
                   .description_ = "logical activity admission bound",
                   .value_       = acli::value_kind::unsigned_integer,
                   .minimum_     = 1}),
        dcli::opt({.long_name_   = "--max-workflows",
                   .description_ = "workflow evaluation admission bound",
                   .value_       = acli::value_kind::unsigned_integer,
                   .minimum_     = 1}),
        dcli::opt({.long_name_        = "--model-base-url",
                   .description_      = "CLIProxyAPI base URL",
                   .value_            = acli::value_kind::text,
                   .environment_name_ = "CENTURION_CLIPROXYAPI_URL"}),
        dcli::opt({.long_name_        = "--model-api-key",
                   .description_      = "CLIProxyAPI bearer credential",
                   .value_            = acli::value_kind::text,
                   .environment_name_ = "CENTURION_CLIPROXYAPI_API_KEY"}),
        dcli::opt({.long_name_        = "--trusted-http-hostname",
                   .description_      = "DNS names allowed for the model transport",
                   .value_            = acli::value_kind::text,
                   .action_           = acli::option_action::append,
                   .environment_name_ = "CENTURION_TRUSTED_HTTP_HOSTNAMES",
                   .value_delimiter_  = ','})),
});
static_assert(!acli::overflowed(daemon_cli));

// Option indices in `daemon_cli`, by declaration order.
enum daemon_option : std::size_t {
  opt_database = 0,
  opt_migrations,
  opt_once,
  opt_migrate_only,
  opt_healthcheck,
  opt_no_listen,
  opt_listen_port,
  opt_start,
  opt_start_input,
  opt_start_request_id,
  opt_max_activities,
  opt_max_workflows,
  opt_model_base_url,
  opt_model_api_key,
  opt_trusted_http_hostname,
};

/** @brief Bound on distinct trusted model-transport hostnames one invocation may declare. */
constexpr std::size_t max_trusted_hostnames = 16;

// One parse outcome that is not a valid invocation: either a help request
// (render `message_`, exit 0) or a diagnostic (render `message_`, exit 2).
// Previously exported by the retired centurion.argparse facade; the daemon's
// entry point consumes exactly these two fields.
export struct parse_exit {
  bool        help_{false};
  std::string message_;
};

/**
 * @brief Fully resolved command invocation owned exclusively by the daemon edge.
 *
 * It retains command-policy names while the schema is assembled.  Continuous
 * listener invocations resolve filesystem and credential state before mapping;
 * bounded modes intentionally map without listener credential material because
 * they do not enter the transport phase.
 */
export struct invocation_configuration {
  std::filesystem::path database_path_;     /**< SQLite database path selected by the invocation. */
  std::filesystem::path migrations_path_{}; /**< SQL migration directory; empty selects the build default. */
  std::filesystem::path bundles_path_{};    /**< Workflow-bundle directory installed at startup; empty installs none. */
  /** @brief Command policy document validated and projected at startup; empty grants no commands. */
  std::filesystem::path command_policy_path_{};
  /** @brief Validated provider configuration; absent when the `providers` key is empty. */
  std::optional<cfg::provider_configuration> providers_{};
  bool        containerised_{false}; /**< The `containerised` topology: provider activities are not admitted (tech spec D3). */
  run_mode    mode_{run_mode::continuous};                            /**< Requested daemon lifecycle mode. */
  std::size_t max_activity_concurrency_{4};                           /**< Logical activity admission limit. */
  std::size_t max_workflow_concurrency_{1};                           /**< Workflow evaluation admission limit. */
  std::chrono::milliseconds   activity_poll_interval_{250};           /**< Activity-supervisor polling interval. */
  std::chrono::milliseconds   workflow_poll_interval_{250};           /**< Workflow-supervisor polling interval. */
  std::chrono::milliseconds   console_projection_poll_interval_{250}; /**< Console projection polling interval. */
  std::stop_token             shutdown_token_{};                      /**< Edge-provided cancellation token. */
  bool                        start_run_{false};       /**< Whether to begin the builtin workflow through the embedded service. */
  std::string                 start_input_json_{"{}"}; /**< Canonical JSON input for the embedded start. */
  std::optional<std::string>  start_request_id_{};     /**< Optional UUIDv7 idempotency key for the embedded start. */
  transport_config            transport_{};            /**< Resolved loopback TCP transport policy. */
  cfg::service_plane_snapshot service_plane_{};        /**< Restart-bound authenticated gRPC listener policy. */
  std::optional<std::string>  model_base_url_{};       /**< Optional CLIProxyAPI base URL. */
  std::vector<std::string>    trusted_http_hostnames_{}; /**< Explicit DNS names permitted for model transport. */
  std::optional<std::string>  model_api_key_{};          /**< Optional CLIProxyAPI bearer credential. */
  workspace_tool_settings     workspace_tools_{};        /**< Validated startup workspace-tool configuration. */
  /**
   * @brief Closed runtime-policy values this machine's `~/.centurion/config` selected.
   *
   * The GAP-011 file tier mapped onto `runtime_policy`'s *profile* tier: a value
   * written into the daemon's own configuration file is a standing property of
   * the installation, which is what a profile is.
   */
  std::vector<runtime_policy::configuration_entry> profile_configuration_{};
  /**
   * @brief Closed runtime-policy values this invocation supplied.
   *
   * The GAP-011 environment and flag tiers mapped onto `runtime_policy`'s
   * *invocation* tier, and collapsed into it deliberately: both belong to the
   * one process being started rather than to the installation, and
   * `resolve_configuration` orders them after the profile exactly as the daemon
   * schema already ordered them after the file.
   */
  std::vector<runtime_policy::configuration_entry> invocation_configuration_{};
  std::function<void()> on_supervisor_terminal_{}; /**< Optional edge wake hook for a supervisor terminal outcome. */
};

// One parsed invocation: the daemon configuration plus the healthcheck
// request, which is a process-level probe rather than a runtime mode.
export struct invocation {
  invocation_configuration configuration_;
  bool                     healthcheck_{false};
};

/**
 * @brief The effective-configuration fingerprint a daemon publishes.
 * @param policy_fingerprint `runtime_policy::effective_configuration::fingerprint_`.
 * @param providers The validated provider configuration, when one is configured.
 * @return `policy_fingerprint` unchanged when no providers are configured;
 *   otherwise SHA-256 over it and the provider digest.
 *
 * Runtime policy owns a closed set of lifecycle and budget keys and
 * fingerprints only those. Which vendor CLIs a host may launch is also part of
 * what makes two hosts interchangeable, so it is folded in here rather than
 * widening that closed set. A daemon with no providers keeps exactly the
 * fingerprint it had before, so existing hosts stay compatible. The provider
 * digest carries credential names and never values (task 6592).
 */
export auto effective_fingerprint(std::string_view                                  policy_fingerprint,
                                  const std::optional<cfg::provider_configuration>& providers) -> std::string {
  if (!providers) {
    return std::string(policy_fingerprint);
  }
  return crypto::sha256_hex(std::format("centurion.effective.v1\npolicy:{}\nproviders:{}\n", policy_fingerprint,
                                        cfg::provider_configuration_digest(*providers)));
}

/**
 * @brief Map one resolved edge invocation into the runtime's injected settings.
 * @param configuration Fully resolved daemon-edge invocation to map.
 * @return Runtime settings populated from the resolved invocation.
 *
 * @pre A continuous invocation with `transport_.enabled_` true has concrete
 * listener port and token values. `once` and `migrate_only` intentionally map
 * before token materialization because neither starts transport.
 */
export auto to_runtime_configuration(invocation_configuration configuration) -> runtime_configuration {
  return runtime_configuration{
      .database_path_                    = std::move(configuration.database_path_),
      .migrations_path_                  = std::move(configuration.migrations_path_),
      .bundles_path_                     = std::move(configuration.bundles_path_),
      .command_policy_path_              = std::move(configuration.command_policy_path_),
      .providers_                        = std::move(configuration.providers_),
      .containerised_                    = configuration.containerised_,
      .profile_configuration_            = std::move(configuration.profile_configuration_),
      .invocation_configuration_         = std::move(configuration.invocation_configuration_),
      .mode_                             = configuration.mode_,
      .max_activity_concurrency_         = configuration.max_activity_concurrency_,
      .max_workflow_concurrency_         = configuration.max_workflow_concurrency_,
      .activity_poll_interval_           = configuration.activity_poll_interval_,
      .workflow_poll_interval_           = configuration.workflow_poll_interval_,
      .console_projection_poll_interval_ = configuration.console_projection_poll_interval_,
      .shutdown_token_                   = configuration.shutdown_token_,
      .start_run_                        = configuration.start_run_,
      .start_input_json_                 = std::move(configuration.start_input_json_),
      .start_request_id_                 = std::move(configuration.start_request_id_),
      .transport_                        = std::move(configuration.transport_),
      .service_plane_                    = std::move(configuration.service_plane_),
      .model_base_url_                   = std::move(configuration.model_base_url_),
      .trusted_http_hostnames_           = std::move(configuration.trusted_http_hostnames_),
      .model_api_key_                    = std::move(configuration.model_api_key_),
      .workspace_tools_enabled_          = configuration.workspace_tools_.enabled_,
      .workspace_read_tool_limits_       = configuration.workspace_tools_.read_limits_,
      .on_supervisor_terminal_           = std::move(configuration.on_supervisor_terminal_),
  };
}

// Parse the command line, then assemble the effective configuration by
// layering the GAP-011 override tiers over the schema defaults, each level
// overriding the last: `~/.centurion/config` (JSON) < `CENTURION_*`
// environment variables < explicit flags. Configuration failures surface as
// non-help parse_exit errors: a bad file, variable, or flag value makes the
// invocation invalid either way.
export auto load_invocation(int argc, char** argv) -> std::expected<invocation, parse_exit> {
  invocation result{};
  auto&      configuration = result.configuration_;

  const auto arguments = acli::borrowed_arguments::from_process(argc, argv);
  const auto state     = acli::parse<daemon_cli>(arguments);
  if (state.help_requested()) {
    return std::unexpected(parse_exit{.help_ = true, .message_ = std::string(acli::help_for<daemon_cli>(state.command_index()))});
  }
  if (state.failed()) {
    return std::unexpected(parse_exit{.help_ = false, .message_ = acli::describe<daemon_cli>(state.error())});
  }

  // Typed extraction. Text values borrow `arguments` (argv outlives this
  // function) or the process environment; both are copied into owned storage
  // before returning.
  const auto occurrences = state.options().occurrences();
  const auto extract     = [&occurrences]<std::size_t Option>() {
    return acli::apply_option_action<daemon_cli, 0, Option>(occurrences);
  };

  const auto database         = extract.template operator()<opt_database>();
  const auto migrations       = extract.template operator()<opt_migrations>();
  const auto once             = extract.template operator()<opt_once>();
  const auto migrate_only     = extract.template operator()<opt_migrate_only>();
  const auto healthcheck      = extract.template operator()<opt_healthcheck>();
  const auto no_listen        = extract.template operator()<opt_no_listen>();
  const auto listen_port      = extract.template operator()<opt_listen_port>();
  const auto start            = extract.template operator()<opt_start>();
  const auto start_input      = extract.template operator()<opt_start_input>();
  const auto start_request_id = extract.template operator()<opt_start_request_id>();
  const auto max_activities   = extract.template operator()<opt_max_activities>();
  const auto max_workflows    = extract.template operator()<opt_max_workflows>();
  const auto model_base_url   = extract.template operator()<opt_model_base_url>();
  const auto model_api_key    = extract.template operator()<opt_model_api_key>();

  std::array<std::string_view, max_trusted_hostnames> hostname_storage{};
  const auto                                          trusted_hostnames =
      acli::apply_option_action<daemon_cli, 0, opt_trusted_http_hostname>(occurrences, std::span(hostname_storage));

  const auto first_failure = [&]() -> std::optional<acli::option_action_error> {
    if (!database) {
      return database.error();
    }
    if (!migrations) {
      return migrations.error();
    }
    if (!once) {
      return once.error();
    }
    if (!migrate_only) {
      return migrate_only.error();
    }
    if (!healthcheck) {
      return healthcheck.error();
    }
    if (!no_listen) {
      return no_listen.error();
    }
    if (!listen_port) {
      return listen_port.error();
    }
    if (!start) {
      return start.error();
    }
    if (!start_input) {
      return start_input.error();
    }
    if (!start_request_id) {
      return start_request_id.error();
    }
    if (!max_activities) {
      return max_activities.error();
    }
    if (!max_workflows) {
      return max_workflows.error();
    }
    if (!model_base_url) {
      return model_base_url.error();
    }
    if (!model_api_key) {
      return model_api_key.error();
    }
    if (!trusted_hostnames) {
      return trusted_hostnames.error();
    }
    return std::nullopt;
  }();
  if (first_failure) {
    return std::unexpected(parse_exit{.help_ = false, .message_ = acli::describe<daemon_cli>(*first_failure)});
  }

  result.healthcheck_ = healthcheck->value();

  // Lifecycle flags escalate: migrate-only outranks a single drain pass, and a
  // healthcheck (handled before the runtime ever starts) outranks both.
  if (once->value()) {
    configuration.mode_ = run_mode::once;
  }
  if (migrate_only->value()) {
    configuration.mode_ = run_mode::migrate_only;
  }
  configuration.start_run_ = start->value();
  if (start_input->present()) {
    configuration.start_input_json_ = std::string(start_input->value());
  }
  if (start_request_id->present()) {
    configuration.start_request_id_ = std::string(start_request_id->value());
  }
  if (model_base_url->present() && !model_base_url->value().empty()) {
    configuration.model_base_url_ = std::string(model_base_url->value());
  }
  if (model_api_key->present() && !model_api_key->value().empty()) {
    configuration.model_api_key_ = std::string(model_api_key->value());
  }
  for (const auto hostname : trusted_hostnames->values()) {
    if (!hostname.empty()) {
      configuration.trusted_http_hostnames_.emplace_back(hostname);
    }
  }

  // Tiered configuration assembly over the schema defaults.
  const auto layout = cfg::resolve_paths();
  if (!layout) {
    return std::unexpected(
        parse_exit{.help_ = false, .message_ = std::format("resolve ~/.centurion layout: {}", layout.error().message())});
  }
  const auto service_plane = cfg::load_service_plane_snapshot(layout->service_plane_, layout->runtime_);
  if (!service_plane) {
    return std::unexpected(parse_exit{
        .help_ = false, .message_ = std::format("load service-plane configuration: {}", service_plane.error().message())});
  }
  configuration.service_plane_ = *service_plane;

  // Configuration failures fail closed with a bounded, redacted diagnostic: an
  // invalid file names neither its host path nor the offending value, so a
  // startup error can never disclose configuration contents to a terminal or a
  // log.
  ecfg::builder<daemon_schema> assembling;
  const auto                   apply = [](std::expected<void, ecfg::error> applied) -> std::optional<parse_exit> {
    if (applied) {
      return std::nullopt;
    }
    return parse_exit{.help_ = false, .message_ = redact_configuration_diagnostic(applied.error(), declared_keys)};
  };
  if (auto failed = apply(assembling.apply_json_file(layout->config_))) {
    return std::unexpected(std::move(*failed));
  }
  if (auto failed = apply(assembling.apply_environment("CENTURION_"))) {
    return std::unexpected(std::move(*failed));
  }
  if (database->present()) {
    if (auto failed = apply(assembling.set("database", std::string(database->value())))) {
      return std::unexpected(std::move(*failed));
    }
  }
  if (migrations->present()) {
    if (auto failed = apply(assembling.set("migrations", std::string(migrations->value())))) {
      return std::unexpected(std::move(*failed));
    }
  }
  if (listen_port->present()) {
    if (auto failed = apply(assembling.set("port", static_cast<std::int64_t>(listen_port->value())))) {
      return std::unexpected(std::move(*failed));
    }
  }
  if (no_listen->value()) {
    if (auto failed = apply(assembling.set("listen", false))) {
      return std::unexpected(std::move(*failed));
    }
  }
  if (max_activities->present()) {
    if (auto failed = apply(assembling.set("max_activities", static_cast<std::int64_t>(max_activities->value())))) {
      return std::unexpected(std::move(*failed));
    }
  }
  if (max_workflows->present()) {
    if (auto failed = apply(assembling.set("max_workflows", static_cast<std::int64_t>(max_workflows->value())))) {
      return std::unexpected(std::move(*failed));
    }
  }

  const auto effective               = std::move(assembling).freeze();
  configuration.database_path_       = std::string(effective.get<"database">());
  configuration.migrations_path_     = std::string(effective.get<"migrations">());
  configuration.bundles_path_        = std::string(effective.get<"bundles_dir">());
  configuration.command_policy_path_ = std::string(effective.get<"command_policy">());
  // Loaded and validated here, with every other configuration refusal, so a
  // malformed document exits 2 in every mode, `--migrate-only` included. The
  // document holds credential REFERENCES; nothing here reads a secret.
  if (const auto providers_path = effective.get<"providers">(); !providers_path.empty()) {
    auto providers = cfg::load_provider_configuration(std::filesystem::path(std::string(providers_path)));
    if (!providers) {
      auto diagnostic = std::format("configuration is invalid: {}", providers.error().message());
      if (diagnostic.size() > maximum_configuration_diagnostic_bytes) {
        diagnostic.resize(maximum_configuration_diagnostic_bytes);
      }
      return std::unexpected(parse_exit{.help_ = false, .message_ = std::move(diagnostic)});
    }
    configuration.providers_ = std::move(*providers);
  }
  configuration.containerised_                  = effective.get<"deployment">() == "containerised";
  configuration.transport_.enabled_             = effective.get<"listen">();
  configuration.transport_.port_                = static_cast<std::uint16_t>(effective.get<"port">());
  configuration.transport_.bind_all_interfaces_ = container_bind_opt_in();
  configuration.max_activity_concurrency_       = static_cast<std::size_t>(effective.get<"max_activities">());
  configuration.max_workflow_concurrency_       = static_cast<std::size_t>(effective.get<"max_workflows">());
  // The workspace-tool parse site GAP-011 records as missing: the ceilings
  // threaded into the engine are now the resolved configuration rather than
  // the struct defaults. `enabled_` is resolved and frozen here and consumed by
  // the capability seam, which withholds both model-facing workspace tool keys
  // unless it is set — it gates advertisement only, so its `false` default
  // still disables nothing the read-tool runtime already does.
  configuration.workspace_tools_ = workspace_tool_settings_from(effective);

  // The two tiers `runtime_policy::resolve_configuration` reads, populated. Both
  // were empty in every composition in the tree until now, which is why every
  // stock daemon resolved the same eleven defaults and published the same
  // effective-configuration fingerprint in its host identity.
  //
  // `built_in` emits nothing on purpose: an entry carrying the compiled default
  // back into the resolver would report `profile` provenance for a value nobody
  // selected, and "unset" would become indistinguishable from "set to the
  // default" -- the same conflation task 6740 had to undo in
  // `host_launch::idle_retirement_ms_`.
  if (const auto grace = effective.get<"idle_grace">(); !grace.empty()) {
    auto entry = runtime_policy::configuration_entry{.key_ = "idle_grace", .value_ = std::string(grace)};
    if (effective.origin<"idle_grace">() == ecfg::source::file) {
      configuration.profile_configuration_.push_back(std::move(entry));
    } else {
      configuration.invocation_configuration_.push_back(std::move(entry));
    }
  }

  // Validated here rather than at first use, for two reasons. A daemon must not
  // start on a policy value it cannot honour -- and `--migrate-only` reaches no
  // other resolution site at all, so a value checked only in the continuous path
  // would be silently accepted there. And every other configuration refusal in
  // this function exits 2; a policy refusal raised later would be the one
  // configuration error that exits differently.
  //
  // The resolver's diagnostics name the offending key and never echo its value,
  // which is the same contract `redact_configuration_diagnostic` enforces for
  // the schema tier; the cap is applied again here so one policy is in force for
  // the size of a startup diagnostic whichever tier refused.
  if (const auto resolved =
          runtime_policy::resolve_configuration(configuration.profile_configuration_, configuration.invocation_configuration_);
      !resolved) {
    auto diagnostic = std::format("configuration is invalid: {}", resolved.error());
    if (diagnostic.size() > maximum_configuration_diagnostic_bytes) {
      diagnostic.resize(maximum_configuration_diagnostic_bytes);
    }
    return std::unexpected(parse_exit{.help_ = false, .message_ = std::move(diagnostic)});
  }

  // Only a continuous invocation can reach the engine's transport phase.
  // Probes and bounded modes still resolve their read-only effective settings,
  // but neither create nor require the listener credential.
  if (!result.healthcheck_ && configuration.mode_ == run_mode::continuous && configuration.transport_.enabled_) {
    if (auto ensured = cfg::ensure_directory(*layout); !ensured) {
      return std::unexpected(
          parse_exit{.help_ = false, .message_ = std::format("ensure ~/.centurion directory: {}", ensured.error().message())});
    }
    auto token = cfg::ensure_bearer_token(*layout);
    if (!token) {
      return std::unexpected(
          parse_exit{.help_ = false, .message_ = std::format("resolve loopback bearer token: {}", token.error().message())});
    }
    configuration.transport_.token_ = std::move(*token);
  }
  return result;
}

} // namespace centurion::daemon::config_policy
