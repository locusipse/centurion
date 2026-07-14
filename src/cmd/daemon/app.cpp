module;

#include "ingress.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <netinet/in.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <tcp_listener.hpp>
#include <unistd.h>

module centurion.daemon;

import centurion.activity;
import centurion.async;
import centurion.config;
import centurion.http;
import centurion.lua;
import centurion.notify;
import centurion.protocol;
import centurion.store;
import centurion.workflow;
import std;

namespace centurion::daemon {
namespace {

volatile std::sig_atomic_t shutdown_requested = 0;

extern "C" auto handle_shutdown_signal(int) -> void {
  shutdown_requested = 1;
}

// The UUIDv7 generator and the builtin `fake.echo` workflow definition's
// identity are shared with `src/cmd/cli/ingress.cpp` (and both modules' test
// fixtures) via `centurion::store::uuid_v7_source` and
// `centurion::store::ensure_builtin_workflow_definition` — see task 5002.

auto utc_now() -> store::timestamp {
  return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
}

auto fake_echo(activity::activity_context context) -> async::task<activity::execution_result> {
  co_await async::reschedule();
  co_return activity::execution_result{
      .status_        = activity::execution_status::succeeded,
      .result_json_   = context.claim_.activity_.input_json_,
      .error_class_   = {},
      .error_message_ = {},
      .error_json_    = std::nullopt,
      .retry_after_   = std::nullopt,
  };
}

auto fake_workflow(workflow::evaluation_context context) -> async::task<workflow::evaluation_result> {
  co_await async::reschedule();
  std::vector<workflow::activity_command> replayed_commands;
  if (context.definition_.source_ == "fake.echo(input)") {
    auto command = workflow::activity_command{
        .command_key_                = "fake.echo",
        .activity_type_              = "fake.echo",
        .effect_                     = store::activity_effect::pure,
        .idempotency_key_            = std::nullopt,
        .reconciliation_policy_json_ = "{}",
        .late_result_policy_json_    = "{}",
        .input_json_                 = context.run_.input_json_,
        .input_sha256_               = std::string(64, 'f'),
        .retry_policy_json_          = R"json({"max_attempts":1})json",
        .timeout_at_                 = std::nullopt,
    };
    const auto completed = std::ranges::find_if(context.history_, [](const store::workflow_event& event) {
      return event.event_type_ == "activity.completed" && event.command_key_ == "fake.echo";
    });
    if (completed == context.history_.end()) {
      co_return workflow::evaluation_result{
          .status_            = workflow::evaluation_status::schedule_activity,
          .result_json_       = std::nullopt,
          .error_json_        = std::nullopt,
          .replayed_commands_ = {},
          .activity_          = std::move(command),
      };
    }
    replayed_commands.push_back(std::move(command));
  }
  co_return workflow::evaluation_result{
      .status_            = workflow::evaluation_status::completed,
      .result_json_       = context.run_.input_json_,
      .error_json_        = std::nullopt,
      .replayed_commands_ = std::move(replayed_commands),
      .activity_          = std::nullopt,
  };
}

struct recovery_summary {
  std::size_t scanned_{};
  std::size_t interrupted_{};
  std::size_t resumed_{};
  std::size_t admitted_{};
  std::size_t runnable_{};
  std::size_t deferred_{};
};

auto recover_workflows(store::workflow_repository& workflows, store::uuid_v7_source& identifiers)
    -> std::expected<recovery_summary, store::error> {
  auto runs = workflows.non_terminal_runs();
  if (!runs) {
    return std::unexpected(std::move(runs.error()));
  }
  recovery_summary summary{.scanned_ = runs->size()};
  for (auto& run : *runs) {
    if (run.status_ == store::run_status::running) {
      auto suspended = workflows.transition_run(store::run_transition{
          .run_id_            = run.id_,
          .expected_status_   = store::run_status::running,
          .expected_sequence_ = run.last_event_sequence_,
          .target_status_     = store::run_status::suspended,
          .result_json_       = std::nullopt,
          .error_json_ =
              R"json({"class":"daemon_restart","message":"workflow evaluation was interrupted","schema_version":1})json",
          .event_id_           = identifiers(),
          .event_type_         = "workflow.suspended",
          .command_key_        = std::nullopt,
          .activity_id_        = std::nullopt,
          .causation_event_id_ = std::nullopt,
          .correlation_id_     = run.root_run_id_,
          .payload_json_       = R"json({"reason":"daemon_restart","schema_version":1})json",
          .created_at_         = utc_now(),
      });
      if (!suspended) {
        return std::unexpected(std::move(suspended.error()));
      }
      run = std::move(*suspended);
      ++summary.interrupted_;
    }
    if (run.status_ == store::run_status::suspended && run.auto_resume_) {
      auto resumed = workflows.transition_run(store::run_transition{
          .run_id_             = run.id_,
          .expected_status_    = store::run_status::suspended,
          .expected_sequence_  = run.last_event_sequence_,
          .target_status_      = store::run_status::runnable,
          .result_json_        = std::nullopt,
          .error_json_         = std::nullopt,
          .event_id_           = identifiers(),
          .event_type_         = "workflow.resumed",
          .command_key_        = std::nullopt,
          .activity_id_        = std::nullopt,
          .causation_event_id_ = std::nullopt,
          .correlation_id_     = run.root_run_id_,
          .payload_json_       = R"json({"reason":"daemon_restart","schema_version":1})json",
          .created_at_         = utc_now(),
      });
      if (!resumed) {
        return std::unexpected(std::move(resumed.error()));
      }
      run = std::move(*resumed);
      ++summary.resumed_;
    }
    // Initial admission: a freshly created run (for example one just started
    // through the embedded service) becomes eligible for evaluation.
    if (run.status_ == store::run_status::pending) {
      auto admitted = workflows.transition_run(store::run_transition{
          .run_id_             = run.id_,
          .expected_status_    = store::run_status::pending,
          .expected_sequence_  = run.last_event_sequence_,
          .target_status_      = store::run_status::runnable,
          .result_json_        = std::nullopt,
          .error_json_         = std::nullopt,
          .event_id_           = identifiers(),
          .event_type_         = "workflow.status_changed",
          .command_key_        = std::nullopt,
          .activity_id_        = std::nullopt,
          .causation_event_id_ = std::nullopt,
          .correlation_id_     = run.root_run_id_,
          .payload_json_       = "{}",
          .created_at_         = utc_now(),
      });
      if (!admitted) {
        return std::unexpected(std::move(admitted.error()));
      }
      run = std::move(*admitted);
      ++summary.admitted_;
    }
    if (run.status_ == store::run_status::runnable) {
      ++summary.runnable_;
    } else {
      ++summary.deferred_;
    }
  }
  return summary;
}

auto run_supervisor(activity::activity_supervisor&                                       supervisor,
                    std::shared_ptr<std::optional<std::expected<void, activity::error>>> outcome,
                    std::shared_ptr<std::mutex>                                          outcome_mutex) -> async::task<void> {
  auto             result = co_await supervisor.run();
  std::scoped_lock lock(*outcome_mutex);
  *outcome = std::move(result);
}

auto run_supervisor(workflow::workflow_supervisor&                                       supervisor,
                    std::shared_ptr<std::optional<std::expected<void, workflow::error>>> outcome,
                    std::shared_ptr<std::mutex>                                          outcome_mutex) -> async::task<void> {
  auto             result = co_await supervisor.run();
  std::scoped_lock lock(*outcome_mutex);
  *outcome = std::move(result);
}

auto discover_models(http::client& client, std::string url, std::optional<std::string> api_key,
                     std::optional<std::expected<http::response, http::error>>& outcome) -> async::task<void> {
  std::vector<http::header> headers;
  if (api_key && !api_key->empty()) {
    headers.push_back(http::header{.name_ = "Authorization", .value_ = std::format("Bearer {}", *api_key)});
  }
  outcome = co_await client.fetch(http::request{
      .method_  = http::method::get,
      .url_     = std::format("{}/models", url.ends_with('/') ? url.substr(0, url.size() - 1U) : url),
      .headers_ = std::move(headers),
      .body_    = "",
  });
}

// Resolve the loopback listener port. An explicit `listener_port_` (tests, and
// the container when it pins a port) wins; otherwise the port is discovered
// through `centurion::config` — the single GAP-011 precedence mechanism
// (built-in default < ~/.centurion/config < CENTURION_PORT) shared by the
// daemon's bind and the CLI's transport client. This consumes
// `resolve_endpoint_port`/`ensure_directory` rather than hand-rolling
// discovery (tech-spec 468, "CLI endpoint discovery").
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

// Resolve the loopback listener's bearer token (task 4992). An explicit
// `listener_token_` (tests, so they never touch a real `~/.centurion/token`)
// wins; otherwise `config::ensure_bearer_token` reads the daemon-written
// token, generating one on first boot, exactly mirroring
// `resolve_listener_port`'s override-then-`centurion::config` shape.
auto resolve_listener_token(const configuration& configuration) -> std::expected<std::string, std::string> {
  if (configuration.listener_token_) {
    return *configuration.listener_token_;
  }
  auto layout = config::resolve_paths(configuration.config_directory_override_);
  if (!layout) {
    return std::unexpected(std::format("resolve ~/.centurion layout: {}", layout.error().message()));
  }
  if (auto ensured = config::ensure_directory(*layout); !ensured) {
    return std::unexpected(std::format("ensure ~/.centurion directory: {}", ensured.error().message()));
  }
  auto token = config::ensure_bearer_token(*layout);
  if (!token) {
    return std::unexpected(std::format("resolve loopback bearer token: {}", token.error().message()));
  }
  return std::move(*token);
}

// ADR-0004: the ONLY surface that can widen the listener's bind past
// loopback. Read directly from the process environment here — never through
// `centurion::config`'s file/CLI-reachable precedence chain, and never
// exposed as a `centuriond` flag — so a container-only opt-in cannot be
// discovered or set from a host invocation.
auto container_bind_opt_in() -> bool {
  const char* value = std::getenv("CENTURION_CONTAINER_BIND");
  return value != nullptr && std::string_view(value) == "1";
}

// Compose healthcheck probe (task daemon-healthcheck, question 815): a bare
// TCP connect-and-close against the loopback listener, run inside the same
// network namespace the daemon itself binds in, so it needs no bearer token
// and no `centurion.v1` wire-contract knowledge — "once the listener accepts,
// the service is reported healthy" (tech-spec 468 Decisions).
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
  // The loopback TCP listener is the containerized operator surface: on by
  // default, opt out with --no-listen. It is started only in continuous mode
  // (see run()); --once/--migrate-only never bind a port.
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

} // namespace

auto run(configuration configuration) -> std::expected<void, std::string> {
  // Healthcheck mode never touches the database or any supervisor: it is a
  // bare socket-accept probe against an already-running daemon's listener
  // (task daemon-healthcheck, question 815), independent of migration or
  // ADR-0004 bind-width state.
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

  if (configuration.database_path_.empty() || configuration.max_activity_concurrency_ == 0 ||
      configuration.max_workflow_concurrency_ == 0 ||
      configuration.activity_poll_interval_ <= std::chrono::milliseconds::zero()) {
    return std::unexpected("daemon configuration has an invalid database path or supervisor policy");
  }
  auto database = store::database::open(store::options{.path_ = configuration.database_path_});
  if (!database) {
    return std::unexpected(std::string(database.error().message()));
  }
  const auto migrations_path =
      configuration.migrations_path_.empty() ? std::filesystem::path(CENTURION_MIGRATIONS) : configuration.migrations_path_;
  auto migrations = store::migrator::load(migrations_path);
  if (!migrations) {
    return std::unexpected(std::string(migrations.error().message()));
  }
  auto migrated = migrations->run(*database);
  if (!migrated) {
    return std::unexpected(std::string(migrated.error().message()));
  }
  spdlog::info("SQLite ready at {} ({} migration(s) applied)", configuration.database_path_.string(), *migrated);

  // The notifier is the hub for post-commit event hints. All writes that
  // append run events flow through these two repositories; attaching the hook
  // here gives the notifier a single authoritative point per commit.
  notify::run_notifier notifier;
  auto make_hook = [&notifier](std::string_view run_id_sv, std::uint64_t seq) { notifier.publish(run_id_sv, seq); };
  store::workflow_repository workflows(*database, make_hook);
  store::uuid_v7_source      identifiers;
  // Seeding the builtin definition is part of database initialization, not a
  // continuous-mode-only concern: decision 661 documents `centuriond
  // --migrate-only` as also seeding it, so this call must run before the
  // migrate-only early return below (task 5002).
  if (auto ensured = store::ensure_builtin_workflow_definition(workflows, utc_now()); !ensured) {
    return std::unexpected(std::format("ensure builtin workflow definition: {}", ensured.error().message()));
  }

  if (configuration.mode_ == run_mode::migrate_only) {
    return {};
  }

  if (configuration.start_run_) {
    const auto request_id = configuration.start_request_id_.value_or(identifiers());
    auto       started    = start_run_embedded(start_run_input{
        .database_path = configuration.database_path_,
        .request_id    = request_id,
        .definition_id = std::string(store::builtin_workflow_definition_id),
        .input_json    = configuration.start_input_json_,
        .auto_resume   = true,
    });
    if (!started) {
      return std::unexpected(std::format("embedded start request failed: {}", started.error()));
    }
    spdlog::info("Embedded service started run {} ({}) at event sequence {}", started->run_id, started->status,
                 started->last_event_sequence);
  }

  auto recovery = recover_workflows(workflows, identifiers);
  if (!recovery) {
    return std::unexpected(std::string(recovery.error().message()));
  }
  spdlog::info("Workflow recovery scanned {} run(s): {} interrupted, {} resumed, {} admitted, {} runnable, {} deferred",
               recovery->scanned_, recovery->interrupted_, recovery->resumed_, recovery->admitted_, recovery->runnable_,
               recovery->deferred_);

  store::activity_repository   activities(*database, make_hook);
  workflow::evaluator_registry evaluators;
  auto                         evaluator_registered = evaluators.register_evaluator(workflow::evaluator_registration{
      .engine_version_ = "fake-1",
      .handler_        = fake_workflow,
  });
  if (!evaluator_registered) {
    return std::unexpected(std::string(evaluator_registered.error().message()));
  }
  for (const auto api : {lua::host_api::completion_v0, lua::host_api::durable_v1}) {
    auto lua_evaluator = lua::make_evaluator(api);
    if (!lua_evaluator) {
      return std::unexpected(lua_evaluator.error());
    }
    evaluator_registered = evaluators.register_evaluator(workflow::evaluator_registration{
        .engine_version_ = std::string(lua::engine_version(api)),
        .handler_        = std::move(*lua_evaluator),
    });
    if (!evaluator_registered) {
      return std::unexpected(std::string(evaluator_registered.error().message()));
    }
  }
  auto workflow_worker =
      workflow::workflow_worker::create(workflows, activities, evaluators, utc_now, [&identifiers] { return identifiers(); });
  if (!workflow_worker) {
    return std::unexpected(std::string(workflow_worker.error().message()));
  }

  activity::activity_registry registry;
  auto                        registered = registry.register_activity(activity::activity_registration{
      .activity_type_ = "fake.echo",
      .effect_        = store::activity_effect::pure,
      .handler_       = fake_echo,
  });
  if (!registered) {
    return std::unexpected(std::string(registered.error().message()));
  }
  async::thread_executor executor;
  // ADR-0002 daemon-lifetime ownership: transport readiness remains on one
  // libuv loop, while synchronous run_service/SQLite work is admitted to a
  // fixed-size bounded pool. Both outlive the listener's shutdown drain.
  async::io_executor            io_executor;
  std::unique_ptr<http::client> model_client;
  if (configuration.model_base_url_) {
    model_client = std::make_unique<http::client>(
        io_executor, http::trusted_hostname_profile{.hostnames_ = configuration.trusted_http_hostnames_});
    async::task_scope                                         model_scope(io_executor);
    std::optional<std::expected<http::response, http::error>> discovery;
    if (!model_scope.spawn(
            discover_models(*model_client, *configuration.model_base_url_, configuration.model_api_key_, discovery))) {
      return std::unexpected("CLIProxyAPI model discovery was rejected by the I/O executor");
    }
    if (const auto joined = model_scope.join(); !joined.failures_.empty() || !discovery || !*discovery) {
      return std::unexpected(discovery && !*discovery
                                 ? std::format("CLIProxyAPI model discovery failed: {}", discovery->error().message_)
                                 : "CLIProxyAPI model discovery failed");
    }
    if ((*discovery)->status_ < 200L || (*discovery)->status_ >= 300L) {
      return std::unexpected(std::format("CLIProxyAPI model discovery returned HTTP {}", (*discovery)->status_));
    }
    spdlog::info("CLIProxyAPI model discovery succeeded via configured transport profile");
  }
  async::blocking_executor blocking_executor(async::blocking_executor_config{
      .worker_count_   = std::max<std::size_t>(2U, configuration.max_activity_concurrency_),
      .queue_capacity_ = std::max<std::size_t>(8U, configuration.max_activity_concurrency_ * 4U),
  });
  auto                     worker = activity::activity_worker::create(activities, registry,
                                                                      activity::worker_config{
                                                                          .worker_id_          = "centuriond-local",
                                                                          .lease_duration_     = std::chrono::seconds(30),
                                                                          .heartbeat_interval_ = std::chrono::seconds(10),
                                                                      },
                                                                      utc_now, [&identifiers] { return identifiers(); });
  if (!worker) {
    return std::unexpected(std::string(worker.error().message()));
  }

  if (configuration.mode_ == run_mode::once) {
    auto recovered = activities.recover_expired(utc_now());
    auto fired     = activities.fire_due_timers(utc_now());
    if (!recovered || !fired) {
      return std::unexpected(!recovered ? std::string(recovered.error().message()) : std::string(fired.error().message()));
    }
    // One-pass draining is deliberately serial: each dispatched evaluation or
    // activity is drained to quiescence before the next is claimed, so a
    // workflow transition and an activity completion never race on the same
    // run's state. Logical concurrency bounds belong to the continuous
    // supervisors, not to this bounded recovery drain.
    async::task_scope work(executor);
    while (true) {
      auto workflow_dispatched = workflow_worker->dispatch_one(work);
      if (!workflow_dispatched) {
        return std::unexpected(std::string(workflow_dispatched.error().message()));
      }
      if (auto joined = work.join(); !joined.failures_.empty()) {
        return std::unexpected("workflow worker failed during one-pass execution");
      }
      auto activity_dispatched = worker->dispatch_one(work);
      if (!activity_dispatched) {
        return std::unexpected(std::string(activity_dispatched.error().message()));
      }
      if (auto joined = work.join(); !joined.failures_.empty()) {
        return std::unexpected("activity worker failed during one-pass execution");
      }
      if (!*workflow_dispatched && !*activity_dispatched) {
        break;
      }
    }
    return {};
  }

  auto supervisor = activity::activity_supervisor::create(activities, *worker,
                                                          activity::supervisor_config{
                                                              .max_concurrency_ = configuration.max_activity_concurrency_,
                                                              .poll_interval_   = configuration.activity_poll_interval_,
                                                          },
                                                          utc_now, executor);
  if (!supervisor) {
    return std::unexpected(std::string(supervisor.error().message()));
  }
  auto workflow_supervisor =
      workflow::workflow_supervisor::create(*workflow_worker,
                                            workflow::supervisor_config{
                                                .max_concurrency_ = configuration.max_workflow_concurrency_,
                                                .poll_interval_   = configuration.activity_poll_interval_,
                                                .notifier_        = &notifier,
                                            },
                                            executor);
  if (!workflow_supervisor) {
    return std::unexpected(std::string(workflow_supervisor.error().message()));
  }
  auto              activity_outcome = std::make_shared<std::optional<std::expected<void, activity::error>>>();
  auto              workflow_outcome = std::make_shared<std::optional<std::expected<void, workflow::error>>>();
  auto              outcome_mutex    = std::make_shared<std::mutex>();
  async::task_scope daemon_scope(executor);
  if (!daemon_scope.spawn(run_supervisor(*supervisor, activity_outcome, outcome_mutex))) {
    return std::unexpected("daemon scope rejected the activity supervisor");
  }
  if (!daemon_scope.spawn(run_supervisor(*workflow_supervisor, workflow_outcome, outcome_mutex))) {
    daemon_scope.request_stop();
    daemon_scope.join();
    return std::unexpected("daemon scope rejected the workflow supervisor");
  }

  // Loopback TCP transport (ADR-0003/ADR-0004, tech-spec 468). Started after
  // the supervisors are live so the daemon is serving before it announces
  // itself, and only in continuous mode. It binds 127.0.0.1 unless the
  // container-only `CENTURION_CONTAINER_BIND=1` opt-in widens the
  // in-namespace bind (ADR-0004), and reuses the in-process notifier for live
  // WatchRun follows (not polling), since it runs inside the daemon alongside
  // the writers that publish commit hints. Torn down first in the shutdown
  // sequence below ("stop external admission" per ADR-0002).
  std::unique_ptr<service::tcp_listener> listener;
  if (configuration.enable_listener_) {
    auto port = resolve_listener_port(configuration);
    if (!port) {
      daemon_scope.request_stop();
      daemon_scope.join();
      return std::unexpected(std::move(port.error()));
    }
    auto token = resolve_listener_token(configuration);
    if (!token) {
      daemon_scope.request_stop();
      daemon_scope.join();
      return std::unexpected(std::move(token.error()));
    }
    auto created = service::tcp_listener::create(service::tcp_listener::config{
        .database_path_       = configuration.database_path_,
        .port_                = *port,
        .notifier_            = &notifier,
        .poll_interval_       = configuration.activity_poll_interval_,
        .expected_token_      = std::move(*token),
        .io_executor_         = &io_executor,
        .blocking_executor_   = &blocking_executor,
        .writer_executor_     = &executor,
        .bind_all_interfaces_ = container_bind_opt_in(),
    });
    if (!created) {
      daemon_scope.request_stop();
      daemon_scope.join();
      return std::unexpected(std::format("start loopback TCP listener: {}", created.error()));
    }
    listener = std::move(*created);
    spdlog::info("Loopback TCP transport listening on {}:{} (loopback_only={})",
                 listener->loopback_only() ? "127.0.0.1" : "0.0.0.0", listener->port(), listener->loopback_only());
  }

  shutdown_requested            = 0;
  const auto previous_interrupt = std::signal(SIGINT, handle_shutdown_signal);
  const auto previous_terminate = std::signal(SIGTERM, handle_shutdown_signal);
  while (shutdown_requested == 0 && !configuration.shutdown_token_.stop_requested()) {
    {
      std::scoped_lock lock(*outcome_mutex);
      if (activity_outcome->has_value() || workflow_outcome->has_value()) {
        break;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  std::signal(SIGINT, previous_interrupt);
  std::signal(SIGTERM, previous_terminate);
  // Shutdown ordering (spec §Concurrency and lifecycle):
  // (0) Stop external admission first (ADR-0002 shutdown step 1): tear the
  //     loopback TCP listener down before the notifier and supervisors, so no
  //     new call is admitted and every active connection — including a live
  //     WatchRun follower — is drained and joined while the notifier it waits
  //     on is still alive to wake it via the linked stop token.
  if (listener) {
    listener->shutdown();
    listener.reset();
  }
  // (1) Detach the store event hooks so that any commit that races shutdown
  //     does not invoke publish() on an already-quiesced notifier.
  workflows.clear_event_hook();
  activities.clear_event_hook();
  // (2) Quiesce the notifier so all blocked wait() callers are woken and
  //     future publish() calls are silently dropped.
  notifier.quiesce();
  // (3) Request stop and join supervisor scopes. The supervisor's private
  //     wake source is linked to the scope's cancellation token; cancelling
  //     the scope wakes the sleep without posting to the executor.
  daemon_scope.request_stop();
  auto joined = daemon_scope.join();
  // (3) RAII destroys executor (joining its thread), then activities, workflows,
  //     notifier, and database in reverse declaration order.
  if (!joined.failures_.empty()) {
    return std::unexpected("a daemon supervisor terminated with an exception");
  }
  std::scoped_lock lock(*outcome_mutex);
  if (!activity_outcome->has_value() || !workflow_outcome->has_value()) {
    return std::unexpected("a daemon supervisor exited without an outcome");
  }
  if (!activity_outcome->value().has_value()) {
    return std::unexpected(std::string(activity_outcome->value().error().message()));
  }
  if (!workflow_outcome->value().has_value()) {
    return std::unexpected(std::string(workflow_outcome->value().error().message()));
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
