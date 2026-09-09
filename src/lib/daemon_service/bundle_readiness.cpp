/**
 * @file
 * @brief Implements the live schema probe behind the host-installed bundle capability.
 * @see bundle_readiness.hpp
 */
#include "bundle_readiness.hpp"

#include "run_service.hpp"

import centurion.store;

namespace centurion::service {

auto is_workflow_bundle_capability(std::string_view capability) noexcept -> bool {
  return capability == workflow_bundle_capability;
}

auto bundle_schema_ready(const store::bundle_repository& bundles) -> bool {
  // A primary-key read that matches nothing still prepares and steps against the
  // live `workflow_bundles` table, so a database migrated before the bundle slice
  // landed reports unready rather than advertising a surface every call refuses.
  //
  // The lifecycle slice is probed too, and not as a detail: admission consults it
  // on every start, so a database migrated to the bundle tables but not to the
  // lifecycle table would advertise the surface and then fail every start with an
  // opaque store error. Both halves of what the surface needs, or neither.
  return bundles.find_by_id({}).has_value() && bundles.admission_state({}).has_value();
}

auto bundle_capability_probe(const store::bundle_repository& bundles)
    -> std::function<std::optional<std::uint32_t>(std::string_view)> {
  return [&bundles](std::string_view capability) -> std::optional<std::uint32_t> {
    if (!is_workflow_bundle_capability(capability))
      return std::nullopt;
    return bundle_schema_ready(bundles) ? std::optional<std::uint32_t>{1U} : std::nullopt;
  };
}

} // namespace centurion::service
