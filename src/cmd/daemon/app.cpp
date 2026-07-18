module;

#include <csignal>

module centurion.daemon;

import centurion.daemon.engine;
import std;

namespace centurion::daemon {
namespace {

volatile std::sig_atomic_t shutdown_requested = 0;

extern "C" auto handle_shutdown_signal(int) -> void {
  shutdown_requested = 1;
}

auto to_engine_mode(run_mode mode) -> engine_mode {
  switch (mode) {
  case run_mode::continuous:
    return engine_mode::continuous;
  case run_mode::once:
    return engine_mode::once;
  case run_mode::migrate_only:
    return engine_mode::migrate_only;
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

} // namespace centurion::daemon
