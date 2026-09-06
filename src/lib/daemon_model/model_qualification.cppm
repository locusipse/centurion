/**
 * @file
 * @brief Defines daemon policy for qualifying discovered model inventory.
 *
 * The partition turns reviewed manifest entries and observed provider facts into immutable store seeds and reports
 * whether a compiled adapter can safely serve a required capability.
 * @see centurion.store
 * @see centurion.daemon.model:reviewed_manifest
 */
export module centurion.daemon.model:qualification;

import centurion.store;
import :reviewed_manifest;
import std;

namespace centurion::daemon {

/**
 * @brief Derive the deterministic generation for the compiled reviewed manifest.
 * @return Content-addressed generation identifier covering the built-in manifest.
 */
export auto interactive_chat_registry_generation() -> std::string;

/**
 * @brief Derive the deterministic registry generation for exact reviewed manifest bytes.
 * @param manifest Complete ordered reviewed manifest.
 * @return Content-addressed generation identifier covering every reviewed field.
 */
export auto reviewed_model_manifest_generation(std::span<const reviewed_model_manifest_entry> manifest) -> std::string;

/**
 * @brief Compile one reviewed manifest row into its immutable durable seed.
 * @param reviewed Exact reviewed manifest row.
 * @param generation Generation derived from the complete reviewed manifest.
 * @param created_at Immutable seed creation time.
 * @return Durable seed mapping every reviewed execution fact.
 */
export auto compile_reviewed_model_seed(const reviewed_model_manifest_entry& reviewed, std::string_view generation,
                                        store::timestamp created_at) -> store::model_registry_entry;

/** @brief Canonical qualification algorithm version for exact inventory intersections. */
export constexpr std::string_view interactive_chat_qualification_version = "exact-intersection-v1";

/** @brief Caller-owned identities and timestamps for one deterministic qualification attempt. */
export struct model_qualification_context {
  std::string      snapshot_id_;   /**< Fresh discovery snapshot identity. */
  std::string      generation_id_; /**< Fresh qualified-route generation identity. */
  store::timestamp started_at_;    /**< Discovery attempt start time. */
  store::timestamp completed_at_;  /**< Accepted catalog completion time. */
};

/**
 * @brief Report whether an adapter name resolves to daemon-compiled executable code.
 * @param adapter Stable registry adapter name.
 * @return True only for a compiled and allowlisted adapter.
 */
export auto compiled_model_adapter(std::string_view adapter) noexcept -> bool;

/**
 * @brief Idempotently reconcile the compiled interactive-chat capability seeds.
 * @param repository Durable trusted model registry.
 * @param created_at Creation time used only for seeds not already present.
 * @return Success for an exact replay, or a classified conflict/store error.
 */
export auto reconcile_interactive_chat_seeds(store::model_registry_repository& repository, store::timestamp created_at)
    -> std::expected<void, store::error>;

/**
 * @brief Qualify one capability-free CLIProxyAPI catalog against trusted registry entries.
 * @param catalog_json Exact bounded `/v1/models` response body.
 * @param registry_entries Trusted entries from one registry generation.
 * @param context Snapshot, generation, and timing identities supplied by the caller.
 * @return Complete successful refresh aggregate, or a stable fail-closed diagnostic.
 */
export auto qualify_model_catalog(std::string_view catalog_json, std::span<const store::model_registry_entry> registry_entries,
                                  const model_qualification_context& context)
    -> std::expected<store::successful_model_refresh, std::string>;

} // namespace centurion::daemon
