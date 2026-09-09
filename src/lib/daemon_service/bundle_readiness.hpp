/**
 * @file
 * @brief Declares the advertised-capability probe for the host-installed bundle surface.
 *
 * The probe answers exactly the `centurion.workflow.bundles` key from live evidence that the durable bundle slice is
 * queryable, so a deployment without it refuses the surface instead of letting a client infer support from the
 * Protobuf declaration.
 * @see run_service.hpp
 * @see rpc_semantics.hpp
 */
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>

namespace centurion::store {
class bundle_repository;
}

namespace centurion::service {

/** @brief Whether @p capability is the host-installed bundle capability key. */
[[nodiscard]] auto is_workflow_bundle_capability(std::string_view capability) noexcept -> bool;

/**
 * @brief Report whether the durable bundle slice is queryable on this connection.
 * @param bundles Bundle repository bound to the connection this dispatch opened.
 * @return True only when a bundle read succeeds against the live schema.
 *
 * This is the operational axis, evaluated exactly as the workspace readiness
 * probes evaluate theirs: a database migrated before the bundle slice landed
 * answers `false` and the surface fails closed, rather than every call failing
 * later with an opaque store error. Both the immutable bundle tables and the
 * mutable admission lifecycle the surface consults must be queryable, because a
 * start that cannot resolve a bundle's lifecycle refuses it.
 */
[[nodiscard]] auto bundle_schema_ready(const store::bundle_repository& bundles) -> bool;

/**
 * @brief Build a capability probe that answers the bundle key from a live schema probe.
 * @param bundles Bundle repository that must outlive the returned probe.
 * @return A capability probe scoped to the bundle key; every other key resolves to `nullopt`.
 *
 * Composing behind the console probe as a fail-closed extension, exactly like
 * `artifact_capability_probe`. A transport that composes no bundle probe gets
 * `nullopt` and therefore refuses the surface, which is the correct answer for a
 * transport that never wired it.
 */
[[nodiscard]] auto bundle_capability_probe(const store::bundle_repository& bundles)
    -> std::function<std::optional<std::uint32_t>(std::string_view)>;

} // namespace centurion::service
