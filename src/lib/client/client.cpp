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

auto watch_run(const endpoint& target, std::string_view run_id, std::uint64_t after_sequence, const run_event_sink& sink,
               std::stop_token stop) -> std::expected<void, error> {
  return bridge::watch_run(target, run_id, after_sequence, sink, std::move(stop));
}

auto cancel_run(const endpoint& target, const cancel_run_input& input) -> std::expected<control_outcome, error> {
  return bridge::cancel_run(target, input);
}

auto answer_interaction(const endpoint& target, const answer_interaction_input& input)
    -> std::expected<answer_interaction_outcome, error> {
  return bridge::answer_interaction(target, input);
}

} // namespace centurion::client
