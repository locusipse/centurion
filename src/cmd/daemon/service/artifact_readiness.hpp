/**
 * @file
 * @brief Declares artifact-root readiness checks used during daemon startup.
 *
 * The header carries the narrow filesystem-validation seam shared by engine composition and artifact reconciliation
 * without exposing service implementation details through a public module.
 * @see artifact_service.hpp
 * @see artifact_reconcile.hpp
 */
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace centurion::service {

/** @brief The three artifact-transfer capability keys registered this milestone (ADR-0032). */
inline constexpr std::string_view artifact_metadata_capability = "centurion.artifacts.metadata";
inline constexpr std::string_view artifact_download_capability = "centurion.artifacts.download";
inline constexpr std::string_view artifact_upload_capability   = "centurion.artifacts.upload";

/** @brief Whether @p capability is one of the artifact-transfer capability keys. */
[[nodiscard]] auto is_artifact_capability(std::string_view capability) noexcept -> bool;

/** @brief Outcome of validating the confined artifact roots' startup preconditions. */
struct artifact_root_check {
  bool        ok_{};     /**< True only when every checked root satisfies its precondition. */
  std::string reason_{}; /**< Redacted human-readable reason when `ok_` is false; empty otherwise. */
};

/**
 * @brief Validate the confined artifact staging/published roots' presence, permissions, and path shape.
 *
 * ADR-0032 requires that "unsafe ownership, permissions, replacement, or path
 * shape fails before readiness". A root that exists is accepted only when it is a
 * real directory (never a symlink standing in for one, and never a non-directory)
 * and is not group- or world-writable. An absent root is accepted because the
 * daemon creates it owner-only on demand. This is the artifact-capability startup
 * precondition: when it fails, the daemon must fail closed before advertising
 * readiness rather than serving artifact operations over an unsafe root.
 * @param staging_root Confined daemon-owned in-progress upload directory.
 * @param published_root Confined daemon-owned published artifact directory.
 * @return `ok_ == true` when both roots are safe, otherwise the first failing reason.
 */
[[nodiscard]] auto verify_artifact_roots(const std::filesystem::path& staging_root,
                                         const std::filesystem::path& published_root) -> artifact_root_check;

/**
 * @brief Create one confined artifact root (and every missing ancestor) owner-only (0700).
 *
 * ADR-0032 requires that an unsafe root fails before readiness. Creating the roots
 * with `std::filesystem::create_directories` honors the process umask, so a first
 * boot under a permissive umask could mint a group- or world-writable root that
 * only the *next* boot's `verify_artifact_roots` would catch. This creates each
 * missing path component with an explicit `mkdir(0700)` instead, so a freshly born
 * root can never carry group or world bits regardless of the umask. An already
 * present component is left untouched — its shape and permissions remain the
 * responsibility of `verify_artifact_roots`, which callers run immediately after
 * creation so a pre-existing unsafe root still fails closed.
 * @param root Confined daemon-owned root to create owner-only.
 * @return `nullopt` on success (created or already present), otherwise a redacted
 *         human-readable reason the root could not be created owner-only.
 */
[[nodiscard]] auto ensure_artifact_root(const std::filesystem::path& root) -> std::optional<std::string>;

/**
 * @brief Advertise one artifact capability's readiness for the daemon-wide capability probe.
 * @param capability Capability key being resolved.
 * @param ready Whether the artifact-root precondition currently holds.
 * @return `1` when @p capability is an artifact key and its precondition holds; `nullopt`
 *         for a non-artifact key or an artifact key whose precondition is unmet. A `nullopt`
 *         result makes `authorize_rpc_capability` fail the operation closed.
 */
[[nodiscard]] auto advertise_artifact_capability(std::string_view capability, bool ready) -> std::optional<std::uint32_t>;

/**
 * @brief Build a capability probe that answers the artifact keys from a live root check.
 *
 * The returned probe re-validates @p staging_root / @p published_root on each
 * artifact-key query and returns `nullopt` for non-artifact keys, so it composes
 * behind the console capability probe as a fail-closed extension. The signature
 * matches `rpc_capability_probe`; this header stays free of the Protobuf-bearing
 * `rpc_semantics.hpp` so the daemon engine module can include it.
 * @param staging_root Confined staging directory to validate.
 * @param published_root Confined published directory to validate.
 * @return A capability probe scoped to the artifact keys.
 */
[[nodiscard]] auto artifact_capability_probe(std::filesystem::path staging_root, std::filesystem::path published_root)
    -> std::function<std::optional<std::uint32_t>(std::string_view)>;

} // namespace centurion::service
