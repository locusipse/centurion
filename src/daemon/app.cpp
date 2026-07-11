module;

#include "ingress.hpp"

#include <csignal>
#include <spdlog/spdlog.h>

module centurion.daemon;

import centurion.activity;
import centurion.async;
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

class uuid_v7_source {
  std::mutex      _mutex;
  std::mt19937_64 _random{std::random_device{}()};

public:
  auto operator()() -> std::string {
    std::array<std::uint8_t, 16> bytes{};
    const auto                   milliseconds = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::scoped_lock lock(_mutex);
    for (auto index = 0U; index < 6U; ++index) {
      const auto shift = static_cast<unsigned>((5U - index) * 8U);
      bytes[index]     = static_cast<std::uint8_t>((milliseconds >> shift) & 0xffU);
    }
    const auto first_random  = _random();
    const auto second_random = _random();
    bytes[6]                 = static_cast<std::uint8_t>(0x70U | ((first_random >> 56U) & 0x0fU));
    bytes[7]                 = static_cast<std::uint8_t>((first_random >> 48U) & 0xffU);
    bytes[8]                 = static_cast<std::uint8_t>(0x80U | ((first_random >> 40U) & 0x3fU));
    for (auto index = 9U; index < 16U; ++index) {
      const auto shift = static_cast<unsigned>((15U - index) * 8U);
      bytes[index]     = static_cast<std::uint8_t>((second_random >> shift) & 0xffU);
    }
    return std::format("{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-"
                       "{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
                       bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8], bytes[9],
                       bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
  }
};

auto utc_now() -> store::timestamp {
  return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
}

// The builtin `fake.echo` workflow ships with the daemon so the embedded
// service always has a definition to start. Its source is the frozen fixture
// the `fake-1` evaluator recognizes; the digest is the real SHA-256 of that
// source.
constexpr std::string_view builtin_definition_id     = "00000000-0000-7000-8000-0000000000f1";
constexpr std::string_view builtin_definition_source = "fake.echo(input)";
constexpr std::string_view builtin_definition_sha256 = "b14a1f3918e9c9ce468abdcd6d1e8423068b1ae79f54d4f3587a03c6da93ce6d";

auto ensure_builtin_definition(store::workflow_repository& workflows) -> std::expected<void, store::error> {
  auto existing = workflows.definition(builtin_definition_id);
  if (!existing) {
    return std::unexpected(std::move(existing.error()));
  }
  if (*existing) {
    return {};
  }
  return workflows.insert_definition(store::workflow_definition{
      .id_                    = std::string(builtin_definition_id),
      .name_                  = "builtin.fake-echo",
      .version_               = 1,
      .source_                = std::string(builtin_definition_source),
      .source_sha256_         = std::string(builtin_definition_sha256),
      .lua_version_           = "none",
      .engine_version_        = "fake-1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = store::workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = utc_now(),
  });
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

auto recover_workflows(store::workflow_repository& workflows, uuid_v7_source& identifiers)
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

auto parse_arguments(int argc, char** argv) -> std::expected<configuration, std::string> {
  configuration   result{.database_path_ = "centurion.db"};
  const std::span arguments(argv, static_cast<std::size_t>(argc));
  for (std::size_t index = 1; index < arguments.size(); ++index) {
    const std::string_view argument(arguments[index]);
    if (argument == "--database") {
      if (++index >= arguments.size()) {
        return std::unexpected("--database requires a path");
      }
      result.database_path_ = arguments[index];
    } else if (argument == "--once") {
      result.mode_ = run_mode::once;
    } else if (argument == "--migrate-only") {
      result.mode_ = run_mode::migrate_only;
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
  if (configuration.database_path_.empty() || configuration.max_activity_concurrency_ == 0 ||
      configuration.max_workflow_concurrency_ == 0 ||
      configuration.activity_poll_interval_ <= std::chrono::milliseconds::zero()) {
    return std::unexpected("daemon configuration has an invalid database path or supervisor policy");
  }
  auto database = store::database::open(store::options{.path_ = configuration.database_path_});
  if (!database) {
    return std::unexpected(std::string(database.error().message()));
  }
  auto migrations = store::migrator::load(CENTURION_MIGRATIONS);
  if (!migrations) {
    return std::unexpected(std::string(migrations.error().message()));
  }
  auto migrated = migrations->run(*database);
  if (!migrated) {
    return std::unexpected(std::string(migrated.error().message()));
  }
  spdlog::info("SQLite ready at {} ({} migration(s) applied)", configuration.database_path_.string(), *migrated);
  if (configuration.mode_ == run_mode::migrate_only) {
    return {};
  }

  // The notifier is the hub for post-commit event hints. All writes that
  // append run events flow through these two repositories; attaching the hook
  // here gives the notifier a single authoritative point per commit.
  notify::run_notifier notifier;
  auto                 make_hook = [&notifier](std::string_view run_id_sv, std::uint64_t seq) {
    notifier.publish(run_id_sv, seq);
  };
  store::workflow_repository workflows(*database, make_hook);
  uuid_v7_source             identifiers;
  if (auto ensured = ensure_builtin_definition(workflows); !ensured) {
    return std::unexpected(std::format("ensure builtin workflow definition: {}", ensured.error().message()));
  }

  if (configuration.start_run_) {
    const auto request_id = configuration.start_request_id_.value_or(identifiers());
    auto       started    = start_run_embedded(start_run_input{
        .database_path = configuration.database_path_,
        .request_id    = request_id,
        .definition_id = std::string(builtin_definition_id),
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
  auto                   worker = activity::activity_worker::create(activities, registry,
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
