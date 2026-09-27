/**
 * @file
 * @brief Forwards `centurion.client`'s exported operations to the plain-TU implementation in `client_bridge.cpp`.
 *
 * This is a module implementation unit of `centurion.client`: it never includes generated Protobuf/gRPC headers
 * itself (`docs/transport.md`'s "invariant that shapes everything"), so every exported function here is a one-line
 * forward into `centurion::client::bridge`, the same plain-header-crosses-the-module-boundary split
 * `src/lib/daemon_model/model_refresh.cppm` uses with `chat_prerequisites.hpp` -- `centurion.protocol`'s
 * `protocol_bridge.cpp` exposes only `extern "C"` primitives and shares no rich C++ types, so it sidesteps this
 * purview problem rather than solving it.
 *
 * `client_bridge.hpp` is `#include`d in the global module fragment below (before the `module centurion.client;`
 * line), not after it: an entity declared inside a module's purview -- exported or not -- can only be defined by a
 * unit of that same module, and `client_bridge.cpp` is a plain translation unit, not a unit of this module. Declaring
 * `centurion::client::bridge::*` here in the global module fragment keeps those declarations attached to no module at
 * all, so `client_bridge.cpp`'s ordinary definitions satisfy them.
 * @see client.cppm
 * @see client_types.hpp
 * @see client_bridge.hpp
 * @see client_bridge.cpp
 */
module;

#include "client_bridge.hpp"

module centurion.client;

import std;

namespace centurion::client {

auto resolve_endpoint(std::optional<std::filesystem::path> config_directory_override) -> std::expected<endpoint, error> {
  return bridge::resolve_endpoint(std::move(config_directory_override));
}

auto start_run(const endpoint& target, const start_run_input& input) -> std::expected<run_snapshot, error> {
  return bridge::start_run(target, input);
}

auto start_bundle_run(const endpoint& target, const start_bundle_run_input& input)
    -> std::expected<start_bundle_run_outcome, error> {
  return bridge::start_bundle_run(target, input);
}

auto list_workflow_bundles(const endpoint& target, const list_workflow_bundles_input& input)
    -> std::expected<list_workflow_bundles_outcome, error> {
  return bridge::list_workflow_bundles(target, input);
}

auto probe_bundle_capability(const endpoint& target) -> std::expected<capability_readiness, error> {
  return bridge::probe_bundle_capability(target);
}

auto get_run(const endpoint& target, std::string_view run_id) -> std::expected<run_snapshot, error> {
  return bridge::get_run(target, run_id);
}

auto list_run_executions(const endpoint& target, const list_run_executions_input& input)
    -> std::expected<list_run_executions_outcome, error> {
  return bridge::list_run_executions(target, input);
}

namespace {

/** @brief Holds one live `std::stop_callback`; destroying it disarms, exactly as a scoped callback would. */
class stop_token_registration final : public cancellation_registration {
  std::stop_callback<std::function<void()>> _callback;

public:
  stop_token_registration(const std::stop_token& token, std::function<void()> action) : _callback(token, std::move(action)) {
  }
};

/**
 * @brief Adapts the exported `std::stop_token` to the plain `cancellation_source` seam.
 *
 * This unit, not `client_bridge.cpp`, is where `std::stop_callback` is instantiated. `client_bridge.cpp` is a plain
 * translation unit because generated Protobuf/gRPC headers do not compile inside a module unit, and instantiating
 * libc++'s stop-token machinery there left `libcenturion_client.a` referencing a `_LIBCPP_HIDE_FROM_ABI` entity it
 * did not emit -- see `cancellation_source` in `client_types.hpp` for the full account and for how an
 * out-of-tree consumer linking only `centurion::client` surfaced it.
 */
class stop_token_source final : public cancellation_source {
  std::stop_token _token;

public:
  explicit stop_token_source(std::stop_token token) : _token(std::move(token)) {
  }

  [[nodiscard]] auto stop_requested() const -> bool override {
    return _token.stop_requested();
  }

  [[nodiscard]] auto on_stop(std::function<void()> action) const -> std::unique_ptr<cancellation_registration> override {
    return std::make_unique<stop_token_registration>(_token, std::move(action));
  }
};

} // namespace

auto watch_run(const endpoint& target, std::string_view run_id, std::uint64_t after_sequence, const run_event_sink& sink,
               std::stop_token stop) -> std::expected<void, error> {
  const stop_token_source source(std::move(stop));
  return bridge::watch_run(target, run_id, after_sequence, sink, source);
}

auto cancel_run(const endpoint& target, const cancel_run_input& input) -> std::expected<control_outcome, error> {
  return bridge::cancel_run(target, input);
}

auto answer_interaction(const endpoint& target, const answer_interaction_input& input)
    -> std::expected<answer_interaction_outcome, error> {
  return bridge::answer_interaction(target, input);
}

} // namespace centurion::client
