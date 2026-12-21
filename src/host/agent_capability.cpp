/// @file
/// @brief The `agent.run` capability.
module centurion.host.agent_capability;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.store;
import centurion.host.agent_contract;
import centurion.host.agent_run;
import centurion.host.model_call_record;
import centurion.host.store_capability;
import centurion.host.telemetry;
import centurion.store;

namespace centurion::host::agent_capability {
namespace {

namespace cap    = engine::capability;
namespace json   = engine::json;
namespace async  = engine::async;
namespace st     = engine::store;
namespace policy = agent_contract;

constexpr auto                pool_workers = std::size_t{4};
constexpr engine::log::logger agent_log{"centurion.agent"};
constexpr auto                pool_capacity = std::size_t{16};

auto digest(std::string_view text) -> std::string {
  return engine::crypto::sha256_hex(text);
}

auto elapsed_ms(std::chrono::steady_clock::time_point since) -> std::uint64_t {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count());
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
  store_capability::options                 _store;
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
  explicit agent_run_capability(agent_run::options settings, store_capability::options store)
      : _settings(std::move(settings)), _store(std::move(store)) {
  }

  /// Opens the store for a Codex call, or nothing when the host has none.
  auto open_store() const -> std::expected<std::optional<centurion::store::database>, std::string> {
    if (!_store.file_ || _store.identity_.empty()) {
      return std::optional<centurion::store::database>{};
    }
    auto opened = centurion::store::open_writer(*_store.file_, _store.identity_);
    if (!opened) {
      return std::unexpected(std::string{opened.error().message()});
    }
    return std::optional<centurion::store::database>{std::move(*opened)};
  }

  /// Writes the row that names the state the agent runner recorded after a call that completed in the root run's shared worktree,
  /// so a run that resumes from this one can set its worktree to it. A failure is logged and never fails the call: its result
  /// stands, and a resume finds no state after this call.
  void record_state(cap::capability_context const& context, agent_contract::workspace_info const& space) const {
    auto const fail = [&](std::string_view why) {
      agent_log.warn("worktree state not recorded", {{"run_id", context.run_id_}, {"reason", std::string{why}}});
    };
    if (space.state_commit_.empty()) {
      return fail("the state could not be committed");
    }
    if (!_store.file_ || _store.identity_.empty()) {
      return;
    }
    auto writer = centurion::store::open_writer(*_store.file_, _store.identity_);
    if (!writer) {
      return fail(writer.error().message());
    }
    auto const put = centurion::store::put_call_state(*writer, {.root_run_id_  = context.root_run_id_,
                                                                .run_id_       = context.run_id_,
                                                                .activity_id_  = context.activity_id_,
                                                                .base_commit_  = space.base_commit_,
                                                                .state_commit_ = space.state_commit_,
                                                                .store_path_   = space.state_store_,
                                                                .sequence_     = space.state_sequence_});
    if (!put) {
      fail(put.error().message());
    }
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  /// One capability serves two vendors and three contracts: the effect row names the one that answers this input, as the
  /// result does.
  [[nodiscard]] auto implementation_of(json::value input) const -> std::string override {
    auto const contract = input.at_key("contract").and_then([](json::value v) { return v.get<std::int64_t>(); });
    auto const vendor   = input.at_key("vendor").and_then([](json::value v) { return v.get<std::string>(); });
    return std::string{policy::implementation_label(contract && *contract > 0 ? static_cast<std::uint64_t>(*contract) : 1,
                                                    vendor.value_or("claude"))};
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
    auto const codex = call_input->vendor_ == "codex";

    // The per-run Codex token ceiling: checked against finished calls before each launch.
    auto       ledger = std::optional<centurion::store::database>{};
    auto const key    = centurion::store::codex_call_key{.run_id_        = context.root_run_id_,
                                                         .caller_run_id_ = context.run_id_,
                                                         .activity_id_   = context.activity_id_,
                                                         .attempt_id_    = context.attempt_id_};
    if (codex) {
      auto opened = open_store();
      if (!opened) {
        co_return refuse("agent_input_refused", "Centurion's store could not be opened to record the Codex call");
      }
      ledger = std::move(*opened);
      if (granted->codex_max_run_tokens_) {
        if (!ledger) {
          co_return refuse("agent_input_refused", "the Codex token ceiling needs Centurion's store, and the host has none");
        }
        auto const used = centurion::store::codex_tokens(*ledger, context.root_run_id_);
        if (!used) {
          co_return refuse("agent_input_refused", "the Codex tokens of the run could not be read");
        }
        if (*used >= *granted->codex_max_run_tokens_) {
          co_return refuse("agent_input_refused", std::format("the run's Codex token ceiling is reached: {} of {} tokens used",
                                                              *used, *granted->codex_max_run_tokens_));
        }
      }
      if (ledger) {
        if (auto begun = centurion::store::begin_codex_call(*ledger, key); !begun) {
          co_return refuse("agent_input_refused", "the Codex call could not be recorded");
        }
      }
    }

    auto       where = agent_run::scope{.root_run_id_ = context.root_run_id_,
                                        .run_id_      = context.run_id_,
                                        .activity_id_ = context.activity_id_,
                                        .origin_      = "file",
                                        .deadline_    = context.deadline_.value_or(std::chrono::steady_clock::time_point::max()),
                                        .stop_        = context.cancellation_,
                                        .launching_   = [&context] { telemetry::launching(context); }};
    auto const began = std::chrono::steady_clock::now();
    co_await async::resume_on(pool());
    auto ran = agent_run::run(where, *call_input, *granted, _settings);
    if (ran && ran->processes_) {
      telemetry::call_processes_ended(context, {.vendor_          = call_input->vendor_,
                                                .found_           = ran->processes_->found_,
                                                .left_            = ran->processes_->left_,
                                                .leftover_marked_ = ran->processes_->leftover_marked_,
                                                .unread_marked_   = ran->processes_->unread_marked_});
    }
    if (ledger) {
      // Every end of a launched Codex call finishes its row; a call that reported no usage counts 0 tokens.
      auto const usage = ran && ran->usage_ ? *ran->usage_ : agent_contract::usage_counts{};
      auto const finish =
          centurion::store::finish_codex_call(*ledger, key, usage.input_tokens_.value_or(0), usage.output_tokens_.value_or(0));
      if (!finish) {
        // The call ran: its result stands, and the ceiling undercounts by this call's tokens.
        agent_log.warn("codex call tokens not recorded", {{"run_id", context.run_id_}, {"root_run_id", context.root_run_id_}});
      }
    }
    if (!ran) {
      co_return refuse(std::move(ran.error().code_), std::move(ran.error().reason_));
    }
    ran->contract_ = call_input->contract_;
    ran->vendor_   = call_input->vendor_;
    if (ran->outcome_ == agent_contract::outcome::completed && ran->workspace_ && !call_input->isolation_) {
      record_state(context, *ran->workspace_);
    }
    // The finished call's metrics row: one per attempt, whatever the outcome.
    model_call_record::record(_store, model_call_record::of_agent(context, *call_input, *ran, elapsed_ms(began)));
    auto text = policy::to_json(std::move(*ran));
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
auto make(agent_run::options settings, store_capability::options store) -> std::shared_ptr<engine::capability::capability> {
  return std::make_shared<agent_run_capability>(std::move(settings), std::move(store));
}
/// @endcond

} // namespace centurion::host::agent_capability
