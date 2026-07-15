module;

#include "console_engine.hpp"
#include "ingress.hpp"

#include <spdlog/spdlog.h>
#include <tcp_listener.hpp>

module centurion.daemon.engine;

import centurion.activity;
import centurion.async;
import centurion.config;
import centurion.daemon.error;
import centurion.http;
import centurion.identity;
import centurion.lua;
import centurion.notify;
import centurion.store;
import centurion.workflow;
import std;

namespace centurion::daemon {
namespace {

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

auto recover_workflows(store::workflow_repository& workflows, identity::uuid_v7_source& identifiers)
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

auto resolve_listener_port(const engine_configuration& configuration) -> std::expected<std::uint16_t, error> {
  if (configuration.listener_port_) {
    return *configuration.listener_port_;
  }
  auto layout = config::resolve_paths(configuration.config_directory_override_);
  if (!layout) {
    return std::unexpected(error(std::format("resolve ~/.centurion layout: {}", layout.error().message())));
  }
  if (auto ensured = config::ensure_directory(*layout); !ensured) {
    return std::unexpected(error(std::format("ensure ~/.centurion directory: {}", ensured.error().message())));
  }
  auto port = config::resolve_endpoint_port(*layout);
  if (!port) {
    return std::unexpected(error(std::format("resolve loopback endpoint port: {}", port.error().message())));
  }
  return *port;
}

auto resolve_listener_token(const engine_configuration& configuration) -> std::expected<std::string, error> {
  if (configuration.listener_token_) {
    return *configuration.listener_token_;
  }
  auto layout = config::resolve_paths(configuration.config_directory_override_);
  if (!layout) {
    return std::unexpected(error(std::format("resolve ~/.centurion layout: {}", layout.error().message())));
  }
  if (auto ensured = config::ensure_directory(*layout); !ensured) {
    return std::unexpected(error(std::format("ensure ~/.centurion directory: {}", ensured.error().message())));
  }
  auto token = config::ensure_bearer_token(*layout);
  if (!token) {
    return std::unexpected(error(std::format("resolve loopback bearer token: {}", token.error().message())));
  }
  return std::move(*token);
}

auto container_bind_opt_in() -> bool {
  const char* value = std::getenv("CENTURION_CONTAINER_BIND");
  return value != nullptr && std::string_view(value) == "1";
}

} // namespace

class engine::state {
  friend class engine;

  engine_configuration                                                 _configuration;
  std::unique_ptr<store::database>                                     _database;
  std::unique_ptr<notify::run_notifier>                                _notifier;
  std::unique_ptr<store::workflow_repository>                          _workflows;
  std::unique_ptr<store::activity_repository>                          _activities;
  std::unique_ptr<service::console_engine>                             _consoles;
  identity::uuid_v7_source                                             _identifiers;
  std::unique_ptr<workflow::evaluator_registry>                        _evaluators;
  std::unique_ptr<activity::activity_registry>                         _registry;
  std::unique_ptr<async::thread_executor>                              _executor;
  std::unique_ptr<async::io_executor>                                  _io_executor;
  std::unique_ptr<async::blocking_executor>                            _blocking_executor;
  std::unique_ptr<http::client>                                        _model_client;
  std::unique_ptr<workflow::workflow_worker>                           _workflow_worker;
  std::unique_ptr<activity::activity_worker>                           _activity_worker;
  std::unique_ptr<activity::activity_supervisor>                       _activity_supervisor;
  std::unique_ptr<workflow::workflow_supervisor>                       _workflow_supervisor;
  std::shared_ptr<std::optional<std::expected<void, activity::error>>> _activity_outcome;
  std::shared_ptr<std::optional<std::expected<void, workflow::error>>> _workflow_outcome;
  std::shared_ptr<std::mutex>                                          _outcome_mutex;
  std::unique_ptr<async::task_scope>                                   _daemon_scope;
  std::unique_ptr<service::tcp_listener>                               _listener;
  bool                                                                 _initialized{false};
  bool                                                                 _shutdown{false};

public:
  explicit state(engine_configuration configuration) : _configuration(std::move(configuration)) {
  }
};

engine::engine(engine_configuration configuration) : _state(std::make_unique<state>(std::move(configuration))) {
}

engine::~engine() {
  if (_state) {
    static_cast<void>(shutdown());
  }
}

auto engine::initialize() -> std::expected<void, error> {
  auto& runtime = *_state;
  if (runtime._initialized) {
    return std::unexpected(error("daemon engine is already initialized"));
  }
  runtime._shutdown      = false;
  const auto initialized = [&runtime]() -> std::expected<void, error> {
    const auto& configuration = runtime._configuration;
    if (configuration.database_path_.empty() || configuration.max_activity_concurrency_ == 0 ||
        configuration.max_workflow_concurrency_ == 0 || configuration.poll_interval_ <= std::chrono::milliseconds::zero()) {
      return std::unexpected(error("daemon configuration has an invalid database path or supervisor policy"));
    }

    auto database = store::database::open(store::options{.path_ = configuration.database_path_});
    if (!database) {
      return std::unexpected(error(std::string(database.error().message())));
    }
    runtime._database = std::make_unique<store::database>(std::move(*database));
    auto migrations   = store::migrator::load(configuration.migrations_path_);
    if (!migrations) {
      return std::unexpected(error(std::string(migrations.error().message())));
    }
    auto migrated = migrations->run(*runtime._database);
    if (!migrated) {
      return std::unexpected(error(std::string(migrated.error().message())));
    }
    spdlog::info("SQLite ready at {} ({} migration(s) applied)", configuration.database_path_.string(), *migrated);
    runtime._notifier = std::make_unique<notify::run_notifier>();
    runtime._consoles = std::make_unique<service::console_engine>(configuration.database_path_);
    auto make_hook    = [notifier = runtime._notifier.get()](std::string_view run_id, std::uint64_t sequence) {
      notifier->publish(run_id, sequence);
    };
    runtime._workflows = std::make_unique<store::workflow_repository>(*runtime._database, make_hook);
    if (auto ensured = store::ensure_builtin_workflow_definition(*runtime._workflows, utc_now()); !ensured) {
      return std::unexpected(error(std::format("ensure builtin workflow definition: {}", ensured.error().message())));
    }
    if (configuration.mode_ == engine_mode::migrate_only) {
      return {};
    }

    if (configuration.start_run_) {
      const auto request_id = configuration.start_request_id_.value_or(runtime._identifiers());
      auto       started    = start_run_embedded(start_run_input{
          .database_path = configuration.database_path_,
          .request_id    = request_id,
          .definition_id = std::string(store::builtin_workflow_definition_id),
          .input_json    = configuration.start_input_json_,
          .auto_resume   = true,
      });
      if (!started) {
        return std::unexpected(error(std::format("embedded start request failed: {}", started.error())));
      }
      spdlog::info("Embedded service started run {} ({}) at event sequence {}", started->run_id, started->status,
                   started->last_event_sequence);
    }

    auto recovery = recover_workflows(*runtime._workflows, runtime._identifiers);
    if (!recovery) {
      return std::unexpected(error(std::string(recovery.error().message())));
    }
    spdlog::info("Workflow recovery scanned {} run(s): {} interrupted, {} resumed, {} admitted, {} runnable, {} deferred",
                 recovery->scanned_, recovery->interrupted_, recovery->resumed_, recovery->admitted_, recovery->runnable_,
                 recovery->deferred_);
    if (auto reconciled = runtime._consoles->reconcile(); !reconciled) {
      return std::unexpected(error(std::format("reconcile console projections: {}", reconciled.error().message())));
    }
    spdlog::info("Console projections reconciled before service readiness");

    runtime._activities = std::make_unique<store::activity_repository>(*runtime._database, make_hook);
    runtime._evaluators = std::make_unique<workflow::evaluator_registry>();
    auto registered     = runtime._evaluators->register_evaluator(workflow::evaluator_registration{
        .engine_version_ = "fake-1",
        .handler_        = fake_workflow,
    });
    if (!registered) {
      return std::unexpected(error(std::string(registered.error().message())));
    }
    for (const auto api : {lua::host_api::completion_v0, lua::host_api::durable_v1}) {
      auto evaluator = lua::make_evaluator(api);
      if (!evaluator) {
        return std::unexpected(error(evaluator.error()));
      }
      registered = runtime._evaluators->register_evaluator(workflow::evaluator_registration{
          .engine_version_ = std::string(lua::engine_version(api)),
          .handler_        = std::move(*evaluator),
      });
      if (!registered) {
        return std::unexpected(error(std::string(registered.error().message())));
      }
    }
    auto workflow_worker = workflow::workflow_worker::create(*runtime._workflows, *runtime._activities, *runtime._evaluators,
                                                             utc_now, [&runtime] { return runtime._identifiers(); });
    if (!workflow_worker) {
      return std::unexpected(error(std::string(workflow_worker.error().message())));
    }
    runtime._workflow_worker = std::make_unique<workflow::workflow_worker>(std::move(*workflow_worker));

    runtime._registry        = std::make_unique<activity::activity_registry>();
    auto activity_registered = runtime._registry->register_activity(activity::activity_registration{
        .activity_type_ = "fake.echo",
        .effect_        = store::activity_effect::pure,
        .handler_       = fake_echo,
    });
    if (!activity_registered) {
      return std::unexpected(error(std::string(activity_registered.error().message())));
    }
    runtime._executor    = std::make_unique<async::thread_executor>();
    runtime._io_executor = std::make_unique<async::io_executor>();
    if (configuration.model_base_url_) {
      runtime._model_client = std::make_unique<http::client>(
          *runtime._io_executor, http::trusted_hostname_profile{.hostnames_ = configuration.trusted_http_hostnames_});
      async::task_scope                                         model_scope(*runtime._io_executor);
      std::optional<std::expected<http::response, http::error>> discovery;
      if (!model_scope.spawn(
              discover_models(*runtime._model_client, *configuration.model_base_url_, configuration.model_api_key_, discovery))) {
        return std::unexpected(error("CLIProxyAPI model discovery was rejected by the I/O executor"));
      }
      if (const auto joined = model_scope.join(); !joined.failures_.empty() || !discovery || !*discovery) {
        return std::unexpected(error(discovery && !*discovery
                                         ? std::format("CLIProxyAPI model discovery failed: {}", discovery->error().message_)
                                         : "CLIProxyAPI model discovery failed"));
      }
      if ((*discovery)->status_ < 200L || (*discovery)->status_ >= 300L) {
        return std::unexpected(error(std::format("CLIProxyAPI model discovery returned HTTP {}", (*discovery)->status_)));
      }
      spdlog::info("CLIProxyAPI model discovery succeeded via configured transport profile");
    }
    runtime._blocking_executor = std::make_unique<async::blocking_executor>(async::blocking_executor_config{
        .worker_count_   = std::max<std::size_t>(2U, configuration.max_activity_concurrency_),
        .queue_capacity_ = std::max<std::size_t>(8U, configuration.max_activity_concurrency_ * 4U),
    });
    auto activity_worker       = activity::activity_worker::create(*runtime._activities, *runtime._registry,
                                                                   activity::worker_config{
                                                                       .worker_id_          = "centuriond-local",
                                                                       .lease_duration_     = std::chrono::seconds(30),
                                                                       .heartbeat_interval_ = std::chrono::seconds(10),
                                                                   },
                                                                   utc_now, [&runtime] { return runtime._identifiers(); });
    if (!activity_worker) {
      return std::unexpected(error(std::string(activity_worker.error().message())));
    }
    runtime._activity_worker = std::make_unique<activity::activity_worker>(std::move(*activity_worker));

    if (configuration.mode_ == engine_mode::once) {
      auto recovered = runtime._activities->recover_expired(utc_now());
      auto fired     = runtime._activities->fire_due_timers(utc_now());
      if (!recovered || !fired) {
        return std::unexpected(
            error(!recovered ? std::string(recovered.error().message()) : std::string(fired.error().message())));
      }
      async::task_scope work(*runtime._executor);
      while (true) {
        auto workflow_dispatched = runtime._workflow_worker->dispatch_one(work);
        if (!workflow_dispatched) {
          return std::unexpected(error(std::string(workflow_dispatched.error().message())));
        }
        if (auto joined = work.join(); !joined.failures_.empty()) {
          return std::unexpected(error("workflow worker failed during one-pass execution"));
        }
        auto activity_dispatched = runtime._activity_worker->dispatch_one(work);
        if (!activity_dispatched) {
          return std::unexpected(error(std::string(activity_dispatched.error().message())));
        }
        if (auto joined = work.join(); !joined.failures_.empty()) {
          return std::unexpected(error("activity worker failed during one-pass execution"));
        }
        if (!*workflow_dispatched && !*activity_dispatched) {
          break;
        }
      }
      return {};
    }

    auto activity_supervisor =
        activity::activity_supervisor::create(*runtime._activities, *runtime._activity_worker,
                                              activity::supervisor_config{
                                                  .max_concurrency_ = configuration.max_activity_concurrency_,
                                                  .poll_interval_   = configuration.poll_interval_,
                                              },
                                              utc_now, *runtime._executor);
    if (!activity_supervisor) {
      return std::unexpected(error(std::string(activity_supervisor.error().message())));
    }
    runtime._activity_supervisor = std::make_unique<activity::activity_supervisor>(std::move(*activity_supervisor));
    auto workflow_supervisor =
        workflow::workflow_supervisor::create(*runtime._workflow_worker,
                                              workflow::supervisor_config{
                                                  .max_concurrency_ = configuration.max_workflow_concurrency_,
                                                  .poll_interval_   = configuration.poll_interval_,
                                                  .notifier_        = runtime._notifier.get(),
                                              },
                                              *runtime._executor);
    if (!workflow_supervisor) {
      return std::unexpected(error(std::string(workflow_supervisor.error().message())));
    }
    runtime._workflow_supervisor = std::make_unique<workflow::workflow_supervisor>(std::move(*workflow_supervisor));
    runtime._activity_outcome    = std::make_shared<std::optional<std::expected<void, activity::error>>>();
    runtime._workflow_outcome    = std::make_shared<std::optional<std::expected<void, workflow::error>>>();
    runtime._outcome_mutex       = std::make_shared<std::mutex>();
    runtime._daemon_scope        = std::make_unique<async::task_scope>(*runtime._executor);
    if (!runtime._daemon_scope->spawn(
            run_supervisor(*runtime._activity_supervisor, runtime._activity_outcome, runtime._outcome_mutex))) {
      return std::unexpected(error("daemon scope rejected the activity supervisor"));
    }
    if (!runtime._daemon_scope->spawn(
            run_supervisor(*runtime._workflow_supervisor, runtime._workflow_outcome, runtime._outcome_mutex))) {
      return std::unexpected(error("daemon scope rejected the workflow supervisor"));
    }

    if (configuration.enable_listener_) {
      auto port = resolve_listener_port(configuration);
      if (!port) {
        return std::unexpected(std::move(port.error()));
      }
      auto token = resolve_listener_token(configuration);
      if (!token) {
        return std::unexpected(std::move(token.error()));
      }
      auto listener = service::tcp_listener::create(service::tcp_listener::config{
          .database_path_       = configuration.database_path_,
          .port_                = *port,
          .notifier_            = runtime._notifier.get(),
          .poll_interval_       = configuration.poll_interval_,
          .expected_token_      = std::move(*token),
          .io_executor_         = runtime._io_executor.get(),
          .blocking_executor_   = runtime._blocking_executor.get(),
          .writer_executor_     = runtime._executor.get(),
          .console_engine_      = runtime._consoles.get(),
          .bind_all_interfaces_ = container_bind_opt_in(),
      });
      if (!listener) {
        return std::unexpected(error(std::format("start loopback TCP listener: {}", listener.error())));
      }
      runtime._listener = std::move(*listener);
      spdlog::info("Loopback TCP transport listening on {}:{} (loopback_only={})",
                   runtime._listener->loopback_only() ? "127.0.0.1" : "0.0.0.0", runtime._listener->port(),
                   runtime._listener->loopback_only());
    }
    return {};
  }();

  if (!initialized) {
    auto startup_error = std::string(initialized.error().message());
    if (auto cleaned = shutdown(); !cleaned) {
      startup_error = std::format("{}; startup cleanup failed: {}", startup_error, cleaned.error().message());
    }
    return std::unexpected(error(std::move(startup_error)));
  }
  runtime._initialized = true;
  return {};
}

auto engine::running() const -> bool {
  const auto& runtime = *_state;
  if (!runtime._daemon_scope || !runtime._outcome_mutex) {
    return false;
  }
  std::scoped_lock lock(*runtime._outcome_mutex);
  return !runtime._activity_outcome->has_value() && !runtime._workflow_outcome->has_value();
}

auto engine::shutdown() -> std::expected<void, error> {
  auto& runtime = *_state;
  if (runtime._shutdown && !runtime._database && !runtime._daemon_scope && !runtime._listener) {
    return {};
  }
  const bool validate_supervisor_outcomes = runtime._initialized && runtime._daemon_scope != nullptr;
  runtime._shutdown                       = true;
  std::optional<std::string> shutdown_error;
  if (runtime._listener) {
    runtime._listener->shutdown();
    runtime._listener.reset();
  }
  if (runtime._workflows) {
    runtime._workflows->clear_event_hook();
  }
  if (runtime._activities) {
    runtime._activities->clear_event_hook();
  }
  if (runtime._notifier) {
    runtime._notifier->quiesce();
  }
  if (runtime._daemon_scope) {
    runtime._daemon_scope->request_stop();
    auto joined = runtime._daemon_scope->join();
    if (!joined.failures_.empty()) {
      shutdown_error = "a daemon supervisor terminated with an exception";
    } else if (validate_supervisor_outcomes) {
      std::scoped_lock lock(*runtime._outcome_mutex);
      if (!runtime._activity_outcome->has_value() || !runtime._workflow_outcome->has_value()) {
        shutdown_error = "a daemon supervisor exited without an outcome";
      } else if (!runtime._activity_outcome->value().has_value()) {
        shutdown_error = std::string(runtime._activity_outcome->value().error().message());
      } else if (!runtime._workflow_outcome->value().has_value()) {
        shutdown_error = std::string(runtime._workflow_outcome->value().error().message());
      }
    }
  }

  runtime._daemon_scope.reset();
  runtime._workflow_supervisor.reset();
  runtime._activity_supervisor.reset();
  runtime._workflow_worker.reset();
  runtime._activity_worker.reset();
  runtime._model_client.reset();
  runtime._blocking_executor.reset();
  runtime._io_executor.reset();
  runtime._executor.reset();
  runtime._registry.reset();
  runtime._evaluators.reset();
  runtime._activities.reset();
  runtime._workflows.reset();
  runtime._notifier.reset();
  runtime._consoles.reset();
  runtime._database.reset();
  runtime._activity_outcome.reset();
  runtime._workflow_outcome.reset();
  runtime._outcome_mutex.reset();
  runtime._initialized = false;

  if (shutdown_error) {
    return std::unexpected(error(std::move(*shutdown_error)));
  }
  return {};
}

} // namespace centurion::daemon
