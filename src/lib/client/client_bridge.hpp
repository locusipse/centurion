/**
 * @file
 * @brief Declares the protobuf/gRPC-facing implementation seam behind `centurion.client`.
 *
 * `client.cppm`'s exported declarations are Protobuf-free (`docs/transport.md`'s "invariant that shapes everything":
 * generated Protobuf headers do not compile inside a C++ module unit on the pinned toolchain). `client.cpp` is
 * therefore a module implementation unit that only forwards to the plain functions declared here; `client_bridge.cpp`
 * is the plain translation unit that actually includes the generated `centurion.v1` gRPC stubs and does the real
 * work -- the same plain-header-crosses-the-module-boundary split `src/lib/daemon_model/model_refresh.cppm` uses
 * with `chat_prerequisites.hpp`. `centurion.protocol`'s `protocol_bridge.cpp` exposes only `extern "C"` primitives
 * and shares no rich C++ types, so it sidesteps this purview problem rather than solving it.
 *
 * This header `#include`s `client_types.hpp` for the plain (non-module-owned) types these declarations reference,
 * rather than relying on the includer to have imported `centurion.client` first: these `bridge::*` functions must
 * themselves stay out of any module's purview (see `client_types.hpp`'s file comment for why), and a `#include` is
 * the only thing permitted before a module declaration in `client.cpp`'s global module fragment -- `import` is not.
 * @see client_types.hpp
 * @see client.cppm
 * @see client.cpp
 * @see client_bridge.cpp
 */
#pragma once

#include "client_types.hpp"

namespace centurion::client::bridge {

auto resolve_endpoint(std::optional<std::filesystem::path> config_directory_override) -> std::expected<endpoint, error>;

auto start_run(const endpoint& target, const start_run_input& input) -> std::expected<run_snapshot, error>;

auto start_bundle_run(const endpoint& target, const start_bundle_run_input& input)
    -> std::expected<start_bundle_run_outcome, error>;

auto list_workflow_bundles(const endpoint& target, const list_workflow_bundles_input& input)
    -> std::expected<list_workflow_bundles_outcome, error>;

auto probe_bundle_capability(const endpoint& target) -> std::expected<capability_readiness, error>;

auto get_run(const endpoint& target, std::string_view run_id) -> std::expected<run_snapshot, error>;

auto list_run_executions(const endpoint& target, const list_run_executions_input& input)
    -> std::expected<list_run_executions_outcome, error>;

auto watch_run(const endpoint& target, std::string_view run_id, std::uint64_t after_sequence, const run_event_sink& sink,
               const cancellation_source& stop) -> std::expected<void, error>;

auto cancel_run(const endpoint& target, const cancel_run_input& input) -> std::expected<control_outcome, error>;

auto answer_interaction(const endpoint& target, const answer_interaction_input& input)
    -> std::expected<answer_interaction_outcome, error>;

} // namespace centurion::client::bridge
