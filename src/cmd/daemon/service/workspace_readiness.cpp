/**
 * @file
 * @brief Implements workspace capability advertisement over the configured and operational axes.
 *
 * The unit owns the pure advertisement decision, the store-backed operational probe, and the composable probe the
 * transport installs behind the console's own capability keys.
 * @see workspace_readiness.hpp
 * @see console_service.hpp
 */
#include "workspace_readiness.hpp"

#include <memory>
#include <utility>

import centurion.store;

namespace centurion::service {

auto is_workspace_capability(std::string_view capability) noexcept -> bool {
  return capability == workspace_registry_capability || capability == workspace_selection_capability ||
         is_workspace_tool_capability(capability);
}

auto is_workspace_tool_capability(std::string_view capability) noexcept -> bool {
  return capability == workspace_read_file_tool_capability || capability == workspace_read_file_model_capability;
}

auto advertise_workspace_capability(std::string_view capability, const workspace_capability_configuration& configuration,
                                    const workspace_runtime_readiness& readiness) -> std::optional<std::uint32_t> {
  // Version 1 is the only version any workspace key has ever been advertised at,
  // and the wire contract freezes that: a later slice adds a new key rather than
  // bumping one of these.
  constexpr std::uint32_t advertised_version = 1U;
  const auto              advertise          = [advertised_version](bool met) {
    return met ? std::optional<std::uint32_t>{advertised_version} : std::nullopt;
  };
  if (capability == workspace_registry_capability)
    return advertise(readiness.registry_ready_);
  if (capability == workspace_selection_capability)
    return advertise(readiness.selection_ready_);
  // The tool and its model capability are two names for one runtime slice, so
  // they are advertised from identical evidence and can never disagree. Both
  // require the opt-in: an unconfigured daemon has the read runtime compiled in
  // but is not offering it, and saying so honestly is the whole point of this
  // seam.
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
  const auto definition = tools.definition(store::workspace_read_file_definition_id);
  if (!definition || !definition->has_value())
    return readiness;
  // Compare the reconciled digest against the compiled one. A definition row
  // that drifted from the binary's frozen schemas, limits, or implementation
  // version is not an executable tool, and advertising it would promise a
  // contract this daemon does not implement.
  const auto& reconciled     = **definition;
  readiness.read_tool_ready_ = reconciled.name_ == store::workspace_read_file_tool_name &&
                               reconciled.capability_ == store::workspace_read_file_capability &&
                               reconciled.definition_sha256_ == store::workspace_read_file_definition_sha256;
  return readiness;
}

auto workspace_capability_probe(workspace_capability_configuration configuration, workspace_readiness_source readiness,
                                capability_probe next) -> capability_probe {
  // The evaluated readiness is held in a shared cell rather than a mutable
  // capture so the probe stays copyable and callable through a const
  // `std::function`. The cell's lifetime is the probe's lifetime, which the
  // transport scopes to a single dispatch.
  auto cache = std::make_shared<std::optional<workspace_runtime_readiness>>();
  return [configuration, readiness = std::move(readiness), next = std::move(next),
          cache](std::string_view capability) -> std::optional<std::uint32_t> {
    if (!is_workspace_capability(capability))
      return next ? next(capability) : std::nullopt;
    if (!cache->has_value())
      *cache = readiness ? readiness() : workspace_runtime_readiness{};
    return advertise_workspace_capability(capability, configuration, **cache);
  };
}

} // namespace centurion::service
