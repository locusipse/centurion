/// @file
/// @brief The `agent.run` capability.
module centurion.capabilities.agent_capability;

import std;
import centurion.pool_lease;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.log;
import centurion.capabilities.agent_contract;
import centurion.capabilities.agent_run;
import centurion.capabilities.model_call_record;
import centurion.capabilities.store_capability;
import centurion.capabilities.telemetry;
import centurion.store;

namespace centurion::capabilities::agent_capability {
namespace {

namespace cap    = engine::capability;
namespace json   = engine::json;
namespace async  = engine::async;
namespace policy = agent_contract;

constexpr engine::log::logger agent_log{"centurion.agent"};

auto digest(std::string_view text) -> std::string {
  return engine::crypto::sha256_hex(text);
}

auto elapsed_ms(std::chrono::steady_clock::time_point since) -> std::uint64_t {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count());
}

class agent_runner {
  cap::capability_descriptor _descriptor{.name_                 = std::string{policy::capability_name},
                                         .version_              = policy::capability_version,
                                         .input_schema_digest_  = digest(policy::capability_input_schema_json()),
                                         .output_schema_digest_ = digest(policy::capability_result_schema_json()),
                                         .limits_schema_digest_ = digest(policy::capability_limits_schema_json()),
                                         .default_              = cap::call_default::once,
                                         .implementation_       = std::string{policy::implementation}};
  agent_run::options         _settings;
  store_capability::options  _store;

public:
  static constexpr auto admission_policy = capability::admission::installed_bundles_only(
      "agent_admission_refused", "only an installed bundle may run the agent activity");
  static constexpr auto pool = capability::pool_size{.workers_ = 4, .capacity_ = 16};
  using limits               = policy::limits;

  static auto parse_limits(std::string_view text) -> std::expected<limits, std::string> {
    return policy::validate_limits(text);
  }

  /// A start also needs the repository to be on disk.
  static auto verify_grant(limits const& granted) -> std::expected<void, std::string> {
    return agent_contract::verify_repository(granted.repository_);
  }

  explicit agent_runner(agent_run::options settings, store_capability::options store)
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
    // The failure's code is exported; its message can name the store's path or a statement, so it stays on stderr.
    auto const fail = [&](std::string_view code, std::string_view message) {
      agent_log.warn("worktree state not recorded",
                     {{"run_id", context.run_id_}, {"error_code", code}, engine::log::field::local("error", message)});
    };
    if (space.state_commit_.empty()) {
      return fail("state_not_committed", "the state could not be committed");
    }
    if (!_store.file_ || _store.identity_.empty()) {
      return;
    }
    auto writer = centurion::store::open_writer(*_store.file_, _store.identity_);
    if (!writer) {
      return fail(centurion::store::code_name(writer.error().code()), writer.error().message());
    }
    auto const put = centurion::store::put_call_state(*writer, {.root_run_id_  = context.root_run_id_,
                                                                .run_id_       = context.run_id_,
                                                                .activity_id_  = context.activity_id_,
                                                                .base_commit_  = space.base_commit_,
                                                                .state_commit_ = space.state_commit_,
                                                                .store_path_   = space.state_store_,
                                                                .sequence_     = space.state_sequence_});
    if (!put) {
      fail(centurion::store::code_name(put.error().code()), put.error().message());
    }
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }

  /// One capability serves two vendors and three contracts: the effect row names the one that answers this input, as the
  /// result does.
  [[nodiscard]] auto implementation_of(json::value input) const -> std::string {
    auto const contract = input.at_key("contract").and_then([](json::value v) { return v.get<std::int64_t>(); });
    auto const vendor   = input.at_key("vendor").and_then([](json::value v) { return v.get<std::string>(); });
    return std::string{policy::implementation_label(contract && *contract > 0 ? static_cast<std::uint64_t>(*contract) : 1,
                                                    vendor.value_or("claude"))};
  }

  auto run(cap::capability_context context, json::value input, limits const& granted, capability::lazy_pool& workers)
      -> async::task<cap::call_outcome> {
    auto const input_text = json::minify(input);
    auto const call_input = input_text
                                ? policy::validate_input(*input_text, granted)
                                : std::expected<policy::input, std::string>{std::unexpected("the input is not valid JSON")};
    if (!call_input) {
      auto const vendor = input.at_key("vendor").and_then([](json::value v) { return v.get<std::string>(); });
      telemetry::admission_refused(context, {.vendor_     = vendor.value_or(""),
                                             .refusal_    = std::string{policy::refusal_of(call_input.error())},
                                             .error_code_ = "agent_input_refused"});
      co_return centurion::capability::refuse("agent_input_refused", call_input.error());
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
        co_return centurion::capability::refuse("agent_input_refused",
                                                "Centurion's store could not be opened to record the Codex call");
      }
      ledger = std::move(*opened);
      if (granted.codex_max_run_tokens_) {
        if (!ledger) {
          co_return centurion::capability::refuse("agent_input_refused",
                                                  "the Codex token ceiling needs Centurion's store, and the host has none");
        }
        auto const used = centurion::store::codex_tokens(*ledger, context.root_run_id_);
        if (!used) {
          co_return centurion::capability::refuse("agent_input_refused", "the Codex tokens of the run could not be read");
        }
        if (*used >= *granted.codex_max_run_tokens_) {
          telemetry::admission_refused(context, {.vendor_           = call_input->vendor_,
                                                 .refusal_          = "run_tokens",
                                                 .error_code_       = "agent_input_refused",
                                                 .run_tokens_used_  = *used,
                                                 .run_tokens_limit_ = *granted.codex_max_run_tokens_});
          co_return centurion::capability::refuse("agent_input_refused",
                                                  std::format("the run's Codex token ceiling is reached: {} of {} tokens used",
                                                              *used, *granted.codex_max_run_tokens_));
        }
      }
      if (ledger) {
        if (auto begun = centurion::store::begin_codex_call(*ledger, key); !begun) {
          co_return centurion::capability::refuse("agent_input_refused", "the Codex call could not be recorded");
        }
      }
    }

    auto where = agent_run::scope{.root_run_id_ = context.root_run_id_,
                                  .run_id_      = context.run_id_,
                                  .activity_id_ = context.activity_id_,
                                  .origin_      = "file",
                                  .deadline_    = context.deadline_.value_or(std::chrono::steady_clock::time_point::max()),
                                  .stop_        = context.cancellation_,
                                  .launching_   = [&context] { telemetry::launching(context); }};
    // The slots of the host's pools the step holds, for the commands the call runs; the lease ends with the call.
    auto pools = pool_lease::step{};
    if (_settings.pools_) {
      auto found = _settings.pools_(context.activity_id_);
      if (!found) {
        co_return centurion::capability::refuse("agent_input_refused", found.error());
      }
      pools              = std::move(*found);
      where.environment_ = pools.environment_;
    }
    auto const began = std::chrono::steady_clock::now();
    co_await async::resume_on(workers.get());
    auto ran = agent_run::run(where, *call_input, granted, _settings);
    if (ran && ran->processes_) {
      auto entries = std::vector<telemetry::process_entry>{};
      for (auto const& each : ran->processes_->processes_) {
        entries.push_back({.pid_ = each.pid_, .found_by_ = each.found_by_, .start_ms_ = each.start_ms_, .end_ = each.end_});
      }
      auto gone = std::vector<telemetry::gone_entry>{};
      for (auto const& each : ran->processes_->gone_) {
        gone.push_back({.pid_ = each.pid_, .seen_by_ = each.seen_by_, .start_ms_ = each.start_ms_});
      }
      telemetry::call_processes_ended(context, {.vendor_          = call_input->vendor_,
                                                .found_           = ran->processes_->found_,
                                                .left_            = ran->processes_->left_,
                                                .leftover_marked_ = ran->processes_->leftover_marked_,
                                                .unread_marked_   = ran->processes_->unread_marked_,
                                                .found_by_        = ran->processes_->found_by_,
                                                .mark_            = ran->processes_->mark_,
                                                .anchor_          = ran->processes_->anchor_,
                                                .fallback_        = ran->processes_->fallback_,
                                                .entries_         = std::move(entries),
                                                .gone_            = std::move(gone),
                                                .observed_        = ran->processes_->observed_,
                                                .poll_ms_         = ran->processes_->poll_ms_});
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
      if (ran.error().code_ == "agent_input_refused") {
        telemetry::admission_refused(context, {.vendor_     = call_input->vendor_,
                                               .refusal_    = std::string{policy::refusal_of(ran.error().reason_)},
                                               .error_code_ = ran.error().code_});
      }
      co_return centurion::capability::refuse(std::move(ran.error().code_), std::move(ran.error().reason_));
    }
    ran->contract_ = call_input->contract_;
    ran->vendor_   = call_input->vendor_;
    if (ran->outcome_ == agent_contract::outcome::completed && ran->workspace_ && !call_input->isolation_) {
      record_state(context, *ran->workspace_);
    }
    // The finished call's metrics row: one per attempt, whatever the outcome.
    auto const row = model_call_record::of_agent(context, *call_input, *ran, elapsed_ms(began));
    if (ran->outcome_ != agent_contract::outcome::launch_failure) {
      if (call_input->vendor_ == "codex") {
        telemetry::billed(context, row.billing_.value_or(""), row.cost_usd_);
      }
      telemetry::sandboxed(context, telemetry::agent_sandbox(call_input->vendor_, call_input->commands_,
                                                             call_input->read_dirs_.size(), ran->denied_reads_));
    }
    if (ran->workspace_ && ran->workspace_->isolated_) {
      telemetry::worktree("created");
      telemetry::worktree(ran->workspace_->kept_ ? "kept" : "removed");
    }
    model_call_record::record(_store, row);
    auto text = policy::to_json(std::move(*ran));
    if (!text) {
      co_return centurion::capability::refuse("agent_result_refused", std::move(text.error()));
    }
    auto value    = json::document::parse(*text);
    auto recorded = json::document::parse(*text);
    if (!value || !recorded) {
      co_return centurion::capability::refuse("agent_result_refused", "the agent result could not be encoded");
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }
};

} // namespace

/// @cond implementation
auto make(agent_run::options settings, store_capability::options store) -> std::shared_ptr<capability::declared_capability> {
  return capability::make<agent_runner>(std::move(settings), std::move(store));
}
/// @endcond

} // namespace centurion::capabilities::agent_capability
