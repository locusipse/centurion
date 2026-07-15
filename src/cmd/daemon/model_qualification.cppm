export module centurion.daemon.model_qualification;

import centurion.store;
import std;

namespace centurion::daemon {

/** @brief Compiled trusted registry generation used by the initial interactive chat profile. */
export constexpr std::string_view interactive_chat_registry_generation = "centurion-interactive-chat-v1";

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
