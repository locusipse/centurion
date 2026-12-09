/// @file
/// @brief The `workspace.changes` capability.
module centurion.host.workspace_capability;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.store;
import centurion.host.agent_run;
import centurion.host.workspace_changes;

namespace centurion::host::workspace_capability {
namespace {

namespace cap    = engine::capability;
namespace json   = engine::json;
namespace async  = engine::async;
namespace st     = engine::store;
namespace policy = workspace_changes;

constexpr auto pool_workers  = std::size_t{2};
constexpr auto pool_capacity = std::size_t{16};

auto refuse(std::string code, std::string message) -> cap::call_outcome {
  return std::unexpected(cap::capability_failure{.code_ = std::move(code), .message_ = std::move(message), .retryable_ = false});
}

class workspace_changes_capability final : public cap::capability {
  cap::capability_descriptor                _descriptor{.name_                 = std::string{policy::capability_name},
                                                        .version_              = 1,
                                                        .input_schema_digest_  = policy::input_schema_sha256(),
                                                        .output_schema_digest_ = policy::result_schema_sha256(),
                                                        .limits_schema_digest_ = policy::limits_schema_sha256(),
                                                        .default_              = cap::call_default::run_again,
                                                        .implementation_       = std::string{policy::implementation}};
  agent_run::options                        _settings;
  std::once_flag                            _started;
  std::unique_ptr<async::blocking_executor> _pool;

  // The pool is made on the first call, so a runtime that never reads a workspace holds no threads.
  auto pool() -> async::blocking_executor& {
    std::call_once(_started, [this] {
      _pool = std::make_unique<async::blocking_executor>(
          async::blocking_executor_config{.worker_count_ = pool_workers, .queue_capacity_ = pool_capacity});
    });
    return *_pool;
  }

public:
  explicit workspace_changes_capability(agent_run::options settings) : _settings(std::move(settings)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context context, json::value input, json::value limits) -> async::task<cap::call_outcome> override {
    // Admission: the same allowlist as agent.run, for the run's code and for whoever fixed its grants.
    if (context.caller_.origin_ != st::workflow_origin::file || context.granted_by_.origin_ != st::workflow_origin::file) {
      co_return refuse("workspace_admission_refused", "only an installed bundle may read the workspace");
    }
    auto const limits_text = json::minify(limits);
    auto const granted     = limits_text ? policy::validate_limits(*limits_text)
                                         : std::expected<policy::limits, std::string>{std::unexpected("the grant is not valid")};
    if (!granted) {
      co_return refuse("workspace_admission_refused", "the workspace.changes grant is not valid");
    }
    auto const input_text = json::minify(input);
    auto const label      = input_text ? policy::validate_input(*input_text)
                                       : std::expected<std::string, std::string>{std::unexpected("the input is not valid JSON")};
    if (!label) {
      // The label only names the call in the record; it never reaches git.
      co_return refuse("workspace_input_refused", label.error());
    }

    // A call with a branch asks the repository, not the worktree: no worktree exists before the first agent call.
    auto const branch   = policy::input_branch(*input_text);
    auto const worktree = agent_run::worktree_path(context.root_run_id_, _settings);
    auto       text     = std::string{};
    if (branch) {
      co_await async::resume_on(pool());
      text = policy::branch_exists(
          policy::request{.worktree_   = {},
                          .repository_ = granted->repository_,
                          .git_        = _settings.git_,
                          .stop_       = context.cancellation_,
                          .deadline_   = context.deadline_.value_or(std::chrono::steady_clock::time_point::max())},
          *branch);
    } else if (!worktree) {
      text = policy::no_worktree_json();
    } else {
      co_await async::resume_on(pool());
      text = policy::snapshot(
          policy::request{.worktree_   = *worktree,
                          .repository_ = granted->repository_,
                          .git_        = _settings.git_,
                          .stop_       = context.cancellation_,
                          .deadline_   = context.deadline_.value_or(std::chrono::steady_clock::time_point::max())});
    }
    auto value    = json::document::parse(text);
    auto recorded = json::document::parse(text);
    if (!value || !recorded) {
      co_return refuse("workspace_result_refused", "the workspace result could not be encoded");
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }
};

} // namespace

/// @cond implementation
auto make(agent_run::options settings) -> std::shared_ptr<engine::capability::capability> {
  return std::make_shared<workspace_changes_capability>(std::move(settings));
}
/// @endcond

} // namespace centurion::host::workspace_capability
