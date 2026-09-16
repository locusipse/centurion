/**
 * @file
 * @brief Defines validated runtime configuration and shared run-budget admission.
 *
 * Consumers resolve profile and invocation settings before constructing a
 * runtime. The resulting immutable ceiling is shared by every extension
 * descendant of one run; reservations survive an uncertain attempt until
 * reconciliation settles evidence.
 * @see centurion.daemon
 * @see centurion.activity
 */
export module centurion.runtime.policy;

import std;

namespace centurion::runtime_policy {

/** @brief Origin of an effective setting after precedence resolution. */
export enum class configuration_source { defaults, profile, invocation };

/** @brief One closed configuration input supplied by a profile or invocation. */
export struct configuration_entry {
  std::string key_;   /**< Closed configuration key. */
  std::string value_; /**< Literal value for the key. */
};

/** @brief Provenance for one non-secret effective configuration field. */
export struct configuration_provenance {
  std::string          key_;    /**< Closed key represented by this diagnostic entry. */
  configuration_source source_; /**< Tier that supplied the effective value. */
};

/** @brief Token-accounting capability supplied by the selected extension adapter. */
export enum class token_accounting { unavailable, trustworthy };

/** @brief Immutable resource ceilings frozen when a run is admitted. */
export struct resource_ceiling {
  std::size_t                  input_bytes_{1U * 1024U * 1024U};                 /**< Maximum admitted input bytes. */
  std::size_t                  result_bytes_{1U * 1024U * 1024U};                /**< Maximum admitted result bytes. */
  std::size_t                  evidence_bytes_{1U * 1024U * 1024U};              /**< Maximum admitted evidence bytes. */
  std::size_t                  activity_concurrency_{4U};                        /**< Maximum concurrently reserved activities. */
  std::size_t                  attempt_ceiling_{16U};                            /**< Maximum attempts admitted for the run. */
  std::chrono::milliseconds    run_deadline_{1'800'000};                         /**< Absolute run deadline. */
  std::optional<std::uint64_t> token_limit_{};                                   /**< Optional trustworthy total token ceiling. */
  token_accounting             token_accounting_{token_accounting::unavailable}; /**< Adapter accounting capability. */
};

/** @brief Effective lifecycle and resource configuration safe to inspect. */
export struct effective_configuration {
  std::chrono::milliseconds             startup_timeout_{30'000};   /**< Bounded host startup timeout. */
  std::chrono::milliseconds             idle_grace_{60'000};        /**< Safe-idle retirement grace; zero is valid. */
  std::chrono::milliseconds             graceful_shutdown_{30'000}; /**< Cooperative shutdown deadline. */
  std::chrono::milliseconds             force_stop_grace_{5'000};   /**< Additional force-stop grace. */
  resource_ceiling                      ceiling_{};                 /**< Frozen per-run resource ceilings. */
  std::vector<configuration_provenance> provenance_{};              /**< Non-secret sources for every effective field. */
  std::string                           fingerprint_{};             /**< SHA-256 of canonical non-secret effective settings. */
};

/**
 * @brief Resolve a closed profile plus invocation overrides into effective settings.
 * @param profile Selected profile values, which override compiled defaults.
 * @param invocation Invocation values, which override profile values.
 * @return Validated effective configuration, or a reason no settings may be admitted.
 *
 * Secret entries are accepted only for edge ownership and are excluded from
 * both provenance and fingerprints.
 */
export auto resolve_configuration(std::span<const configuration_entry> profile, std::span<const configuration_entry> invocation)
    -> std::expected<effective_configuration, std::string>;

/**
 * @brief Render a resolved tier as the stable name the policy snapshot and startup diagnostics use.
 * @param source Tier that supplied an effective value.
 * @return `"defaults"`, `"profile"` or `"invocation"`.
 *
 * One spelling, so a provenance read from a startup log and a provenance read
 * from `policy_snapshot_json` cannot drift apart.
 */
export [[nodiscard]] auto configuration_source_name(configuration_source source) -> std::string_view;

/**
 * @brief The tier that supplied one effective key, by name.
 * @param configuration Resolved configuration to inspect.
 * @param key Closed configuration key.
 * @return The recorded tier, or `defaults` when the key carries no provenance entry.
 *
 * Secret keys carry no provenance by construction, so they answer `defaults`
 * here exactly as they are absent from the fingerprint.
 */
export [[nodiscard]] auto configuration_provenance_of(const effective_configuration& configuration, std::string_view key)
    -> configuration_source;

/** @brief Serialize the validated non-secret policy for durable run admission. */
export [[nodiscard]] auto policy_snapshot_json(const effective_configuration& configuration) -> std::string;

/** @brief Serialize the frozen canonical resource ceilings accepted by the store. */
export [[nodiscard]] auto budget_snapshot_json(const effective_configuration& configuration) -> std::string;

/** @brief Resource request reserved atomically before one activity dispatches. */
export struct resource_request {
  std::size_t                  input_bytes_{};    /**< Input bytes requested by the activity. */
  std::size_t                  result_bytes_{};   /**< Result bytes requested by the activity. */
  std::size_t                  evidence_bytes_{}; /**< Evidence bytes requested by the activity. */
  std::optional<std::uint64_t> tokens_{};         /**< Requested tokens when the adapter can account for them. */
};

/** @brief Opaque stable record returned for an admitted activity reservation. */
export struct budget_reservation {
  std::string      attempt_id_; /**< Stable attempt identity. */
  resource_request request_;    /**< Capacity reserved for that attempt. */
};

/** @brief Remaining shared capacity visible without exposing mutable reservation state. */
export struct budget_snapshot {
  std::size_t                  available_activities_{};     /**< Unreserved concurrent activity slots. */
  std::size_t                  remaining_input_bytes_{};    /**< Run input capacity after usage and reservations. */
  std::size_t                  remaining_result_bytes_{};   /**< Run result capacity after usage and reservations. */
  std::size_t                  remaining_evidence_bytes_{}; /**< Run evidence capacity after usage and reservations. */
  std::optional<std::uint64_t> remaining_tokens_{};         /**< Remaining trustworthy tokens, when configured. */
  std::size_t                  pending_reservations_{};     /**< Reservations retained through settlement or reconciliation. */
};

/**
 * @brief Share frozen per-run capacity among concurrent extension descendants.
 *
 * Admission and settlement are serialized. Repeating an identical reserve or
 * settlement is idempotent; uncertain attempts retain their reservation until
 * a later settlement establishes actual usage.
 */
export class shared_budget {
  struct state;
  resource_ceiling       _ceiling;
  std::unique_ptr<state> _state;

public:
  /**
   * @brief Construct an empty budget from already validated frozen ceilings.
   * @param ceiling Immutable policy admitted with the owning run.
   */
  explicit shared_budget(resource_ceiling ceiling);

  /** @brief Destroy the budget after all callers release their handles. */
  ~shared_budget();

  shared_budget(const shared_budget&)                    = delete;
  auto operator=(const shared_budget&) -> shared_budget& = delete;
  shared_budget(shared_budget&&)                         = delete;
  auto operator=(shared_budget&&) -> shared_budget&      = delete;

  /**
   * @brief Atomically reserve capacity for an attempt before dispatch.
   * @param attempt_id Stable non-empty attempt identity.
   * @param request Capacity that the attempt cannot exceed.
   * @return The stable reservation, or an admission failure.
   */
  auto reserve(std::string attempt_id, resource_request request) -> std::expected<budget_reservation, std::string>;

  /**
   * @brief Settle one reservation with actual observed usage and release its excess capacity.
   * @param reservation Stable reservation returned by `reserve`.
   * @param actual_usage Observed usage, which must not exceed the reservation.
   * @return Success, or a mismatched/oversized settlement failure.
   */
  auto settle(const budget_reservation& reservation, resource_request actual_usage) -> std::expected<void, std::string>;

  /**
   * @brief Retain a reservation while a crash leaves consumption unaccountable.
   * @param reservation Stable reservation whose evidence is still unresolved.
   * @return Success, or a reservation mismatch.
   */
  auto mark_uncertain(const budget_reservation& reservation) -> std::expected<void, std::string>;

  /**
   * @brief Return remaining capacity including all pending and uncertain reservations.
   * @return A consistent point-in-time budget projection.
   */
  [[nodiscard]] auto snapshot() const -> budget_snapshot;
};

} // namespace centurion::runtime_policy
