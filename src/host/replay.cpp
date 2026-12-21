/// @file
/// @brief The replay backend.
module centurion.host.replay;

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.capabilities.agent_capability;
import centurion.capabilities.model_call_record;
import centurion.capabilities.session_replay;
import centurion.capabilities.turn_capability;
import centurion.capabilities.turn_contract;

namespace centurion::host::replay {
namespace {

namespace cap   = engine::capability;
namespace json  = engine::json;
namespace async = engine::async;
namespace turn  = capabilities::turn_contract;

auto refuse(std::string_view code, std::string message) -> cap::call_outcome {
  return capability::refuse(std::string{code}, std::move(message));
}

/// The descriptor of a capability, labelled as a substitute.
auto substitute_of(cap::capability_descriptor descriptor) -> cap::capability_descriptor {
  descriptor.implementation_ = std::string{implementation};
  return descriptor;
}

class turn_replayer {
  cap::capability_descriptor              _descriptor{substitute_of(capabilities::turn_capability::make()->descriptor())};
  std::shared_ptr<recording::file const>  _recordings;
  capabilities::store_capability::options _store;

public:
  // The same admission and grant as the real capability, so a turn that live would refuse is refused in replay too.
  static constexpr auto admission_policy =
      capability::admission::installed_bundles_only("turn_admission_refused", "only an installed bundle may run a model turn");
  using limits = turn::limits;

  static auto parse_limits(std::string_view text) -> std::expected<limits, std::string> {
    return turn::validate_limits(text);
  }

  // A stopped replay is told so before anything else is asked of it.
  static auto before_admission(cap::capability_context const& context) -> std::optional<cap::capability_failure> {
    if (context.cancellation_.stop_requested()) {
      return capability::failure("turn_cancelled", "the replayed turn was stopped");
    }
    return std::nullopt;
  }

  turn_replayer(std::shared_ptr<recording::file const> recordings, capabilities::store_capability::options store)
      : _recordings(std::move(recordings)), _store(std::move(store)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }

  auto run(cap::capability_context context, json::value input, limits const& granted) -> async::task<cap::call_outcome> {
    auto const began      = std::chrono::steady_clock::now();
    auto const input_text = json::minify(input);
    auto const call_input = input_text ? turn::validate_input(*input_text, granted)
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
    if (auto row =
            capabilities::model_call_record::of_turn(context, call_input->vendor_, call_input->model_, found->result_, wall)) {
      row->implementation_ = std::string{implementation};
      capabilities::model_call_record::record(_store, std::move(*row));
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }
};

/// What a capability that cannot be replayed is in a replay runtime: it refuses every call, whoever makes it.
class refusal {
  cap::capability_descriptor _descriptor;

public:
  static constexpr auto admission_policy = capability::admission::open(
      "it refuses every call `not_replayable`, whatever the origin, so admitting one reaches nothing");
  using limits = std::monostate;

  static auto parse_limits(json::value /*limits*/) -> std::expected<limits, std::string> {
    return std::monostate{};
  }

  explicit refusal(cap::capability_descriptor descriptor) : _descriptor(substitute_of(std::move(descriptor))) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }

  auto run(cap::capability_context /*context*/, json::value /*input*/, limits const& /*granted*/)
      -> async::task<cap::call_outcome> {
    co_return refuse(not_replayable, std::format("{} cannot be replayed: it changes a worktree, and a recording cannot; evaluate "
                                                 "a workflow that makes such calls live",
                                                 _descriptor.name_));
  }
};

} // namespace

/// @cond implementation
auto make_turn(std::shared_ptr<recording::file const> recordings, capabilities::store_capability::options store)
    -> std::shared_ptr<capability::declared_capability> {
  return capability::make<turn_replayer>(std::move(recordings), std::move(store));
}

auto make_refusals() -> std::vector<std::shared_ptr<capability::declared_capability>> {
  auto out = std::vector<std::shared_ptr<capability::declared_capability>>{};
  out.push_back(capability::make<refusal>(capabilities::agent_capability::make()->descriptor()));
  out.push_back(capability::make<refusal>(capabilities::session_replay::descriptor()));
  return out;
}
/// @endcond

} // namespace centurion::host::replay
