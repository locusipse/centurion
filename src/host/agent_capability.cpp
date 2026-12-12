/// @file
/// @brief The `agent.run` capability.
module centurion.host.agent_capability;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.host.agent_contract;
import centurion.host.agent_run;

namespace centurion::host::agent_capability {
namespace {

namespace cap    = engine::capability;
namespace json   = engine::json;
namespace async  = engine::async;
namespace st     = engine::store;
namespace policy = agent_contract;

constexpr auto pool_workers  = std::size_t{4};
constexpr auto pool_capacity = std::size_t{16};

auto digest(std::string_view text) -> std::string {
  return engine::crypto::sha256_hex(text);
}

auto refuse(std::string code, std::string message) -> cap::call_outcome {
  return std::unexpected(cap::capability_failure{.code_ = std::move(code), .message_ = std::move(message), .retryable_ = false});
}

class agent_run_capability final : public cap::capability {
  cap::capability_descriptor                _descriptor{.name_                 = std::string{policy::capability_name},
                                                        .version_              = policy::capability_version,
                                                        .input_schema_digest_  = digest(policy::capability_input_schema_json()),
                                                        .output_schema_digest_ = digest(policy::capability_result_schema_json()),
                                                        .limits_schema_digest_ = digest(policy::capability_limits_schema_json()),
                                                        .default_              = cap::call_default::once,
                                                        .implementation_       = std::string{policy::implementation}};
  agent_run::options                        _settings;
  std::once_flag                            _started;
  std::unique_ptr<async::blocking_executor> _pool;

  // The pool is made on the first call, so a runtime that never calls the agent holds no threads.
  auto pool() -> async::blocking_executor& {
    std::call_once(_started, [this] {
      _pool = std::make_unique<async::blocking_executor>(
          async::blocking_executor_config{.worker_count_ = pool_workers, .queue_capacity_ = pool_capacity});
    });
    return *_pool;
  }

public:
  explicit agent_run_capability(agent_run::options settings) : _settings(std::move(settings)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context context, json::value input, json::value limits) -> async::task<cap::call_outcome> override {
    // Admission: an allowlist of the installed bundle, for the run's code and for whoever fixed its grants.
    if (context.caller_.origin_ != st::workflow_origin::file || context.granted_by_.origin_ != st::workflow_origin::file) {
      co_return refuse("agent_admission_refused", "only an installed bundle may run the agent activity");
    }
    auto const limits_text = json::minify(limits);
    auto const granted     = limits_text ? policy::validate_limits(*limits_text)
                                         : std::expected<policy::limits, std::string>{std::unexpected("the grant is not valid")};
    if (!granted) {
      co_return refuse("agent_admission_refused", "the agent.run grant is not valid");
    }
    auto const input_text = json::minify(input);
    auto const call_input = input_text
                                ? policy::validate_input(*input_text, *granted)
                                : std::expected<policy::input, std::string>{std::unexpected("the input is not valid JSON")};
    if (!call_input) {
      co_return refuse("agent_input_refused", call_input.error());
    }
    // The Codex runner and commands come with their runners (proposal 0017, steps G2 and G3): until then a version 2 call
    // runs only on Claude without commands, through the version 1 runner, and reports version 2's result.
    if (call_input->contract_ == 2 && call_input->vendor_ != "claude") {
      co_return refuse("agent_input_refused", "vendor codex is not available in this build");
    }
    if (call_input->commands_) {
      co_return refuse("agent_input_refused", "commands are not available in this build");
    }

    auto where = agent_run::scope{.root_run_id_ = context.root_run_id_,
                                  .run_id_      = context.run_id_,
                                  .activity_id_ = context.activity_id_,
                                  .origin_      = "file",
                                  .deadline_    = context.deadline_.value_or(std::chrono::steady_clock::time_point::max()),
                                  .stop_        = context.cancellation_};
    co_await async::resume_on(pool());
    auto ran = agent_run::run(where, *call_input, *granted, _settings);
    if (!ran) {
      co_return refuse(std::move(ran.error().code_), std::move(ran.error().reason_));
    }
    ran->contract_ = call_input->contract_;
    ran->vendor_   = call_input->vendor_;
    auto text      = policy::to_json(std::move(*ran));
    if (!text) {
      co_return refuse("agent_result_refused", std::move(text.error()));
    }
    auto value    = json::document::parse(*text);
    auto recorded = json::document::parse(*text);
    if (!value || !recorded) {
      co_return refuse("agent_result_refused", "the agent result could not be encoded");
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }
};

} // namespace

/// @cond implementation
auto make(agent_run::options settings) -> std::shared_ptr<engine::capability::capability> {
  return std::make_shared<agent_run_capability>(std::move(settings));
}
/// @endcond

} // namespace centurion::host::agent_capability
