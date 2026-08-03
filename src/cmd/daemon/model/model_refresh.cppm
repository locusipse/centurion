/**
 * @file
 * @brief Defines model-refresh requests, results, health, and coordination.
 *
 * Console services and engine startup use this partition to serialize provider discovery and publish qualified store
 * generations without exposing provider transport details.
 * @see centurion.store
 * @see centurion.daemon.model:qualification
 */
module;

#include "chat_prerequisites.hpp"

export module centurion.daemon.model:refresh;

import centurion.store;
import std;

namespace centurion::daemon {

/** @brief Stable redacted failure returned by a model inventory transport. */
export struct model_discovery_failure {
  std::string failure_class_; /**< Lower-case durable failure classification. */
  std::string detail_;        /**< Bounded operator-facing diagnostic. */
};

/** @brief Callback that performs network discovery without an open store transaction. */
export using model_discovery_operation = std::function<std::expected<std::string, model_discovery_failure>()>;

/** @brief Typed startup or authenticated manual model-refresh request. */
export struct model_refresh_request {
  store::model_discovery_source source_;         /**< Startup or manual invocation source. */
  std::optional<std::string>    principal_;      /**< Authenticated manual principal. */
  std::optional<std::string>    request_id_;     /**< Durable manual request identity. */
  std::optional<std::string>    request_sha256_; /**< Canonical manual semantic request hash. */
};

/** @brief Stable bounded terminal result of one refresh or exact replay. */
export struct model_refresh_result {
  std::string                          snapshot_id_;             /**< Durable discovery snapshot identity. */
  std::optional<std::string>           generation_id_;           /**< Qualified generation identity for successful snapshots. */
  store::model_discovery_status        status_;                  /**< Succeeded or failed terminal state. */
  std::optional<std::string>           failure_class_;           /**< Stable redacted failure class. */
  std::size_t                          discovered_count_;        /**< Accepted inventory identity count. */
  std::size_t                          qualified_count_;         /**< Executable qualified route count. */
  std::size_t                          unqualified_count_;       /**< Inventory-only identity count. */
  store::timestamp                     completed_at_;            /**< Durable terminal time. */
  bool                                 replayed_{};              /**< Whether no new discovery was performed. */
  std::uint64_t                        catalog_revision_{};      /**< Catalog cursor committed with this result. */
  store::model_catalog_revision_source catalog_revision_source_; /**< Committed refresh outcome source. */
  bool                                 availability_stale_{};    /**< Whether retained inventory evidence is stale. */
  std::string                          readiness_state_;         /**< Stable committed admission-readiness state. */
  std::string                          readiness_reason_;        /**< Stable committed redacted readiness reason. */
};

/** @brief Point-in-time model refresh readiness projected into daemon health. */
export struct model_refresh_health {
  bool        ready_{}; /**< Whether a complete executable generation is published. */
  std::string detail_;  /**< Stable bounded readiness evidence. */
};

/** @brief Serialized daemon application boundary shared by startup and manual refresh callers. */
export class model_refresh_service {
  store::model_registry_repository* _repository;
  service::chat_prerequisite_gate*  _chat_prerequisites;
  std::function<std::string()>      _identifiers;
  std::function<store::timestamp()> _clock;
  mutable std::mutex                _mutex;
  model_refresh_health              _health{.ready_ = false, .detail_ = "model discovery has not completed"};

public:
  /** @brief Bind refresh orchestration to durable state and atomic chat evidence publication. @param repository Trusted registry repository. @param chat_prerequisites Admission evidence gate. @param identifiers Fresh durable identity factory. @param clock UTC clock. */
  model_refresh_service(store::model_registry_repository& repository, service::chat_prerequisite_gate& chat_prerequisites,
                        std::function<std::string()> identifiers, std::function<store::timestamp()> clock);

  /** @brief Serialize discovery, qualification, atomic persistence, replay, and publication. @param request Startup or authenticated manual request. @param discover Network discovery callback invoked outside every SQLite transaction. @return Stable durable terminal result or a store/validation error. */
  auto refresh(const model_refresh_request& request, model_discovery_operation discover)
      -> std::expected<model_refresh_result, std::string>;

  /** @brief Inspect current refresh readiness without observing a partial publication. @return Current stable health evidence. */
  [[nodiscard]] auto health() const -> model_refresh_health;
};

} // namespace centurion::daemon
