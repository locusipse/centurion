/**
 * @file
 * @brief Implements workspace capability advertisement over the configured, operational, and authorized axes.
 *
 * The unit owns the pure advertisement decision, the store-backed operational probe, and the composable probe the
 * transport installs behind the console's own capability keys.
 * @see workspace_readiness.hpp
 * @see console_service.hpp
 */
#include "workspace_readiness.hpp"

#include <algorithm>
#include <memory>
#include <utility>

import centurion.store;

namespace centurion::service {

auto is_workspace_capability(std::string_view capability) noexcept -> bool {
  return std::ranges::contains(workspace_capability_keys, capability);
}

auto is_workspace_tool_capability(std::string_view capability) noexcept -> bool {
  return capability == workspace_read_file_tool_capability || capability == workspace_read_file_model_capability ||
         capability == workspace_write_file_tool_capability || capability == workspace_write_file_model_capability;
}

namespace {

// The mutation half of the tool surface. Kept as its own predicate rather than
// spelled out at each branch so the advertisement decision and the readiness
// evaluation below cannot end up disagreeing about which keys are the write keys.
auto is_workspace_write_capability(std::string_view capability) noexcept -> bool {
  return capability == workspace_write_file_tool_capability || capability == workspace_write_file_model_capability;
}

} // namespace

auto is_local_capability_transport(capability_transport transport) noexcept -> bool {
  switch (transport) {
  case capability_transport::in_process:
  case capability_transport::loopback:
  case capability_transport::unix_socket:
    return true;
  case capability_transport::unspecified:
  case capability_transport::mutual_tls:
    return false;
  }
  // A value outside the enumeration reaches here only through undefined-behaviour
  // territory; answering "not local" keeps even that path fail-closed.
  return false;
}

auto authorize_workspace_capability(std::string_view capability, const workspace_capability_caller& caller) noexcept -> bool {
  // The operator-facing console plane is not gated by this axis; see the header
  // for why withholding it would be a regression rather than a tightening.
  if (capability == workspace_registry_capability || capability == workspace_selection_capability)
    return true;
  if (!is_workspace_tool_capability(capability))
    return false;
  return !caller.principal_.empty() && is_local_capability_transport(caller.transport_);
}

auto advertise_workspace_capability(std::string_view capability, const workspace_capability_configuration& configuration,
                                    const workspace_runtime_readiness& readiness, const workspace_capability_caller& caller)
    -> std::optional<std::uint32_t> {
  // Version 1 is the only version any workspace key has ever been advertised at,
  // and the wire contract freezes that: a later slice adds a new key rather than
  // bumping one of these.
  constexpr std::uint32_t advertised_version = 1U;
  // The authorization axis is folded into the one helper every branch below
  // returns through, rather than repeated per branch, so no present or future key
  // can be added that silently skips it. `authorize_workspace_capability` is what
  // decides which keys the axis actually constrains — it answers true for the two
  // operator-facing console keys by design.
  const auto authorized = authorize_workspace_capability(capability, caller);
  const auto advertise  = [advertised_version, authorized](bool met) {
    return met && authorized ? std::optional<std::uint32_t>{advertised_version} : std::nullopt;
  };
  if (capability == workspace_registry_capability)
    return advertise(readiness.registry_ready_);
  if (capability == workspace_selection_capability)
    return advertise(readiness.selection_ready_);
  // Each tool key and its model capability are two names for one runtime slice, so
  // each pair is advertised from identical evidence and can never disagree. Both
  // pairs require the opt-in: an unconfigured daemon has the runtime compiled in
  // but is not offering it, and saying so honestly is the whole point of this
  // seam.
  //
  // The two pairs are otherwise independent. The mutation pair carries its own
  // configuration key and its own operational flag, so neither axis of the read
  // tool can raise it and neither axis of the mutation tool can lower the read
  // tool. `write_enabled_` is conjoined with `tools_enabled_` rather than
  // replacing it: enabling mutation without enabling the tool surface it belongs
  // to advertises nothing.
  if (is_workspace_write_capability(capability))
    return advertise(configuration.tools_enabled_ && configuration.write_enabled_ && readiness.write_tool_ready_);
  if (is_workspace_tool_capability(capability))
    return advertise(configuration.tools_enabled_ && readiness.read_tool_ready_);
  return std::nullopt;
}

auto evaluate_workspace_runtime_readiness(const store::workspace_repository&     workspaces,
                                          const store::tool_registry_repository& tools) -> workspace_runtime_readiness {
  workspace_runtime_readiness readiness;
  readiness.registry_ready_  = workspaces.probe_registry().has_value();
  readiness.selection_ready_ = workspaces.probe_selection().has_value();
  // The tool layer is executable only when the registry beneath it is: a
  // compiled definition over an unqueryable registry could never resolve a
  // grant. Checking that here keeps the tool key from ever outranking the layer
  // it depends on.
  if (!readiness.registry_ready_)
    return readiness;
  // Compare each reconciled digest against its own compiled one. A definition row
  // that drifted from the binary's frozen schemas, limits, or implementation
  // version is not an executable tool, and advertising it would promise a
  // contract this daemon does not implement.
  //
  // The two definitions are read independently and neither flag is derived from
  // the other, which is what makes "read current, mutation drifted" — and its
  // mirror image — a state this struct can actually represent.
  const auto reconciled_at = [&tools](std::string_view id, std::string_view name, std::string_view capability,
                                      std::string_view digest) {
    const auto definition = tools.definition(id);
    if (!definition || !definition->has_value())
      return false;
    const auto& durable = **definition;
    return durable.name_ == name && durable.capability_ == capability && durable.definition_sha256_ == digest;
  };
  readiness.read_tool_ready_ = reconciled_at(store::workspace_read_file_definition_id, store::workspace_read_file_tool_name,
                                             store::workspace_read_file_capability, store::workspace_read_file_definition_sha256);
  readiness.write_tool_ready_ =
      reconciled_at(store::workspace_write_file_definition_id, store::workspace_write_file_tool_name,
                    store::workspace_write_file_capability, store::workspace_write_file_definition_sha256);
  return readiness;
}

auto workspace_capability_probe(workspace_capability_configuration configuration, workspace_capability_caller caller,
                                workspace_readiness_source readiness, capability_probe next) -> capability_probe {
  // The evaluated readiness is held in a shared cell rather than a mutable
  // capture so the probe stays copyable and callable through a const
  // `std::function`. The cell's lifetime is the probe's lifetime, which the
  // transport scopes to a single dispatch.
  auto cache = std::make_shared<std::optional<workspace_runtime_readiness>>();
  return [configuration, caller = std::move(caller), readiness = std::move(readiness), next = std::move(next),
          cache](std::string_view capability) -> std::optional<std::uint32_t> {
    if (!is_workspace_capability(capability))
      return next ? next(capability) : std::nullopt;
    if (!cache->has_value())
      *cache = readiness ? readiness() : workspace_runtime_readiness{};
    return advertise_workspace_capability(capability, configuration, **cache, caller);
  };
}

} // namespace centurion::service
