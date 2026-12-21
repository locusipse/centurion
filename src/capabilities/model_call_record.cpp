/// @file
/// @brief The `model_calls` row of a finished turn or agent call.
module centurion.capabilities.model_call_record;

import std;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.log;
import centurion.capabilities.agent_contract;
import centurion.capabilities.store_capability;
import centurion.store;

namespace centurion::capabilities::model_call_record {
namespace {

namespace json = engine::json;
namespace cap  = engine::capability;
namespace log  = engine::log;

constexpr engine::log::logger call_log{"centurion.model_calls"};

/// The count under @p key, empty when it is absent or not a non-negative integer (a vendor that reported none says null).
auto count_at(json::value object, std::string_view key) -> std::optional<std::uint64_t> {
  auto const found = object.at_key(key).and_then([](json::value v) { return v.get<std::uint64_t>(); });
  return found ? std::optional{*found} : std::nullopt;
}

auto ids_of(cap::capability_context const& context) -> store::model_call_row {
  auto row           = store::model_call_row{};
  row.run_id_        = context.root_run_id_;
  row.caller_run_id_ = context.run_id_;
  row.activity_id_   = context.activity_id_;
  row.attempt_id_    = context.attempt_id_;
  return row;
}

} // namespace

/// @cond implementation
auto of_turn(cap::capability_context const& context, std::string_view vendor, std::string_view model, std::string_view result,
             std::uint64_t wall_ms) -> std::optional<store::model_call_row> {
  auto const parsed = json::document::parse(result);
  if (!parsed) {
    return std::nullopt;
  }
  auto const outcome = parsed->root().at_key("outcome").and_then([](json::value v) { return v.get<std::string>(); });
  if (!outcome) {
    return std::nullopt;
  }
  auto row        = ids_of(context);
  row.kind_       = "model";
  row.vendor_     = std::string{vendor};
  row.model_      = std::string{model};
  row.outcome_    = *outcome;
  row.latency_ms_ = wall_ms;
  // The turn's one `model_calls` entry; a turn that never reached its vendor has none.
  auto const entry = parsed->root().at_pointer("/model_calls/0");
  if (!entry) {
    return row;
  }
  if (auto const served = entry->at_key("model").and_then([](json::value v) { return v.get<std::string>(); });
      served && !served->empty()) {
    row.model_ = *served;
  }
  if (auto const usage = entry->at_key("usage")) {
    row.input_tokens_       = count_at(*usage, "input_tokens");
    row.output_tokens_      = count_at(*usage, "output_tokens");
    row.cache_read_tokens_  = count_at(*usage, "cache_read_tokens");
    row.cache_write_tokens_ = count_at(*usage, "cache_write_tokens");
  }
  if (auto const cost = entry->at_key("cost_usd").and_then([](json::value v) { return v.get<double>(); })) {
    row.cost_usd_ = *cost;
  }
  if (auto const billing = entry->at_key("billing").and_then([](json::value v) { return v.get<std::string>(); })) {
    row.billing_ = *billing;
  }
  if (auto const latency = count_at(*entry, "latency_ms")) {
    row.latency_ms_ = *latency;
  }
  return row;
}

auto of_agent(cap::capability_context const& context, agent_contract::input const& call, agent_contract::result const& ran,
              std::uint64_t wall_ms) -> store::model_call_row {
  auto row        = ids_of(context);
  row.kind_       = "agent";
  row.vendor_     = call.vendor_;
  row.model_      = ran.model_ && !ran.model_->empty() ? *ran.model_ : call.model_;
  row.outcome_    = std::string{agent_contract::name(ran.outcome_)};
  row.latency_ms_ = ran.duration_ms_.value_or(wall_ms);
  if (ran.outcome_ == agent_contract::outcome::launch_failure) {
    return row;
  }
  if (ran.usage_) {
    row.input_tokens_       = ran.usage_->input_tokens_;
    row.output_tokens_      = ran.usage_->output_tokens_;
    row.cache_read_tokens_  = ran.usage_->cache_read_tokens_;
    row.cache_write_tokens_ = ran.usage_->cache_write_tokens_;
  }
  row.cost_usd_ = ran.cost_usd_;
  row.billing_  = "cli_reported";
  if (call.vendor_ == "codex") {
    // Codex reports tokens and no cost: the host's estimate, or none, says what the call cost.
    row.cost_usd_ = ran.billed_ ? ran.billed_->cost_usd_ : std::nullopt;
    row.billing_  = ran.billed_ ? ran.billed_->billing_ : std::string{"codex_unpriced"};
  }
  return row;
}

void record(store_capability::options const& where, store::model_call_row row) {
  if (!where.file_ || where.identity_.empty()) {
    return;
  }
  row.ended_at_ms_ =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  auto opened = store::open_writer(*where.file_, where.identity_);
  if (!opened) {
    call_log.warn("model call not recorded", {{"run_id", row.run_id_},
                                              {"error_code", store::code_name(opened.error().code())},
                                              log::field::local("error", opened.error().message())});
    return;
  }
  if (auto written = store::put_model_call(*opened, row); !written) {
    call_log.warn("model call not recorded", {{"run_id", row.run_id_},
                                              {"error_code", store::code_name(written.error().code())},
                                              log::field::local("error", written.error().message())});
  }
}
/// @endcond

} // namespace centurion::capabilities::model_call_record
