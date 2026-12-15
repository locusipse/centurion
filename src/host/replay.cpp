/// @file
/// @brief The replay backend (ADR-0124).
module centurion.host.replay;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.store;
import centurion.host.agent_capability;
import centurion.host.model_call_record;
import centurion.host.session_replay;
import centurion.host.turn_capability;
import centurion.host.turn_contract;

namespace centurion::host::replay {
namespace {

namespace cap   = engine::capability;
namespace json  = engine::json;
namespace async = engine::async;
namespace st    = engine::store;
namespace turn  = turn_contract;

auto refuse(std::string_view code, std::string message) -> cap::call_outcome {
  return std::unexpected(
      cap::capability_failure{.code_ = std::string{code}, .message_ = std::move(message), .retryable_ = false});
}

/// The descriptor of a capability, labelled as a substitute.
auto substitute_of(cap::capability_descriptor descriptor) -> cap::capability_descriptor {
  descriptor.implementation_ = std::string{implementation};
  return descriptor;
}

class turn_replay final : public cap::capability {
  cap::capability_descriptor             _descriptor{substitute_of(turn_capability::make()->descriptor())};
  std::shared_ptr<recording::file const> _recordings;
  store_capability::options              _store;

public:
  turn_replay(std::shared_ptr<recording::file const> recordings, store_capability::options store)
      : _recordings(std::move(recordings)), _store(std::move(store)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context context, json::value input, json::value limits) -> async::task<cap::call_outcome> override {
    auto const began = std::chrono::steady_clock::now();
    if (context.cancellation_.stop_requested()) {
      co_return refuse("turn_cancelled", "the replayed turn was stopped");
    }
    // The same admission and grant as the real capability, so a turn that live would refuse is refused in replay too.
    if (context.caller_.origin_ != st::workflow_origin::file || context.granted_by_.origin_ != st::workflow_origin::file) {
      co_return refuse("turn_admission_refused", "only an installed bundle may run a model turn");
    }
    auto const limits_text = json::minify(limits);
    auto const granted     = limits_text ? turn::validate_limits(*limits_text)
                                         : std::expected<turn::limits, std::string>{std::unexpected("the grant is not valid")};
    if (!granted) {
      co_return refuse("turn_admission_refused", "the turn.call grant is not valid");
    }
    auto const input_text = json::minify(input);
    auto const call_input = input_text ? turn::validate_input(*input_text, *granted)
                                       : std::expected<turn::input, std::string>{std::unexpected("the input is not valid JSON")};
    if (!call_input) {
      co_return refuse("turn_input_refused", call_input.error());
    }
    auto const key = recording::input_digest(*input_text);
    if (!key) {
      co_return refuse("turn_input_refused", key.error());
    }
    auto const* const found = _recordings->find(*key);
    if (found == nullptr) {
      co_return refuse(not_recorded,
                       std::format("no recording matches the turn of activity {}: input key {}", context.activity_id_, *key));
    }
    auto value    = json::document::parse(found->result_);
    auto recorded = json::document::parse(found->result_);
    if (!value || !recorded) {
      co_return refuse("turn_result_refused", "the recorded result could not be encoded");
    }
    auto const wall = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count());
    if (auto row = model_call_record::of_turn(context, call_input->vendor_, call_input->model_, found->result_, wall)) {
      row->implementation_ = std::string{implementation};
      model_call_record::record(_store, std::move(*row));
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }
};

class refusal final : public cap::capability {
  cap::capability_descriptor _descriptor;

public:
  explicit refusal(cap::capability_descriptor descriptor) : _descriptor(substitute_of(std::move(descriptor))) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context /*context*/, json::value /*input*/, json::value /*limits*/)
      -> async::task<cap::call_outcome> override {
    co_return refuse(not_replayable, std::format("{} cannot be replayed: it changes a worktree, and a recording cannot; evaluate "
                                                 "a workflow that makes such calls live",
                                                 _descriptor.name_));
  }
};

} // namespace

/// @cond implementation
auto make_turn(std::shared_ptr<recording::file const> recordings, store_capability::options store)
    -> std::shared_ptr<engine::capability::capability> {
  return std::make_shared<turn_replay>(std::move(recordings), std::move(store));
}

auto make_refusals() -> std::vector<std::shared_ptr<engine::capability::capability>> {
  auto out = std::vector<std::shared_ptr<engine::capability::capability>>{};
  out.push_back(std::make_shared<refusal>(agent_capability::make()->descriptor()));
  out.push_back(std::make_shared<refusal>(session_replay::descriptor()));
  return out;
}
/// @endcond

} // namespace centurion::host::replay
