/**
 * @file
 * @brief Defines the public extension-activity descriptor, abstract handler interface, and registry.
 *
 * This module lets an independent consumer implement a durable activity without depending on
 * `centurion.activity`'s internal callback shape. A descriptor freezes a namespaced contract identity,
 * schema digests, effect class, required capabilities, and concurrency policy. A registered factory
 * produces one handler instance per attempt; the registry adapts that pairing into a
 * `centurion::activity::activity_registration` consumed unmodified by the existing worker/supervisor.
 * Registration only proves an implementation exists; a separate authorization step admits invocation,
 * and every adapted dispatch re-checks authorization, the frozen effect class, and requested capability
 * containment before a handler instance is created, so registration alone can never grant invocation
 * rights or let caller-controlled input widen an authorized grant or downgrade an effect class.
 * @see centurion.activity
 * @see centurion.async
 * @see centurion.store
 */
export module centurion.extension;

import centurion.activity;
import centurion.async;
import centurion.store;
import etc.error;
import std;

namespace centurion::extension {

/** @brief Stable failure classifications for extension descriptor registration and adapted dispatch. */
export enum class error_code {
  invalid_descriptor,      /**< A descriptor is missing a required namespace, name, version, or schema digest. */
  invalid_factory,         /**< A registration is missing a factory or the factory produced no handler. */
  duplicate_descriptor,    /**< The exact descriptor is already registered under its qualified name. */
  incompatible_descriptor, /**< A different descriptor is already registered under the same qualified name. */
  unknown_extension,       /**< No descriptor is registered under the requested qualified name. */
  invalid_authorization,   /**< A requested capability grant omits a required capability or adds an unrequired one. */
};

/** @brief Classified extension registration or authorization error. */
export using error = etc::basic_error<error_code>;

/**
 * @brief Immutable identity, schema, effect, and concurrency contract for one registrable activity.
 *
 * Descriptor identity is the namespaced activity name plus contract version. Two registrations under the
 * same qualified name are compared field-for-field; an identical resubmission and an inconsistent one are
 * both refused, so no registration can silently change what an already-admitted contract means.
 */
export struct activity_descriptor {
  std::string              namespace_;                              /**< Owning integration namespace. */
  std::string              name_;                                   /**< Activity name, unique within the namespace. */
  std::uint32_t            contract_version_{1};                    /**< Monotonic contract version. */
  std::string              input_schema_digest_;                    /**< Canonical digest of the accepted input schema. */
  std::string              result_schema_digest_;                   /**< Canonical digest of the produced result schema. */
  bool                     result_nullable_{false};                 /**< Whether a null successful result is schema-valid. */
  store::activity_effect   effect_{store::activity_effect::unsafe}; /**< Frozen external-effect safety class. */
  std::vector<std::string> required_capabilities_;      /**< Capabilities a caller must be granted to invoke this contract. */
  std::size_t              max_concurrent_attempts_{1}; /**< Live handler-instance ceiling enforced at dispatch. */

  /**
   * @brief Build the stable identity string used as the registry and activity-type key.
   * @return `namespace.name@version`.
   */
  [[nodiscard]] auto qualified_name() const -> std::string;

  /**
   * @brief Compare every descriptor field for exact equality.
   * @param other Descriptor compared against this one.
   * @return `true` when every field matches.
   */
  [[nodiscard]] auto operator==(const activity_descriptor& other) const -> bool = default;
};

/**
 * @brief Abstract per-attempt handler implemented by an extension.
 *
 * The registry creates one instance per dispatched attempt through the registered factory and invokes
 * `execute` at most once per instance, on the executor bound at registration. `owned_work` is a structured
 * scope the handler may use to spawn additional owned children; the registry drains that scope before the
 * handler instance is destroyed, so cancellation or shutdown never destroys a handler while its owned
 * asynchronous work remains live.
 */
export class activity_handler {
public:
  /** @brief Extension handlers are polymorphic base types. */
  virtual ~activity_handler() = default;

  /**
   * @brief Execute this attempt.
   * @param owned_work Structured scope for children owned by this attempt; drained before destruction.
   * @param context Claimed activity, fenced attempt, and cancellation token.
   * @return Durable outcome consumed by the activity worker.
   */
  virtual auto execute(async::task_scope& owned_work, activity::activity_context context)
      -> async::task<activity::execution_result> = 0;
};

/** @brief Per-attempt handler factory; invoked once for every dispatched attempt. */
export using activity_factory = std::function<std::unique_ptr<activity_handler>()>;

/**
 * @brief Derive the durable frozen-contract tuple persisted for one descriptor.
 *
 * The capability set is canonicalized to a sorted, de-duplicated JSON array so two spellings of the
 * same grant produce one contract identity rather than two.
 * @param descriptor Registered descriptor whose contract is being persisted or compared.
 * @return Storable contract identity.
 */
export [[nodiscard]] auto contract_identity(const activity_descriptor& descriptor) -> store::activity_contract_identity;

/** @brief Why a persisted contract cannot currently be dispatched. */
export enum class contract_availability {
  available,    /**< A registered, authorized implementation matches the recorded contract exactly. */
  unregistered, /**< No implementation is registered under the recorded qualified name. */
  incompatible, /**< An implementation is registered under that name but froze a different contract. */
  unauthorized, /**< A matching implementation is registered but has no recorded capability grant. */
};

/** @brief Inspectable finding for one persisted contract that currently blocks work. */
export struct contract_diagnostic {
  std::string           contract_id_;          /**< Persisted contract row identifier. */
  std::string           qualified_name_;       /**< Recorded `namespace.name@version`. */
  contract_availability availability_;         /**< Why the contract cannot be dispatched. */
  std::string           detail_;               /**< Redacted operator-facing explanation. */
  std::size_t           blocked_activities_{}; /**< Non-terminal activities pinned to this contract. */
  std::size_t           blocked_runs_{};       /**< Distinct runs those activities belong to. */
};

/**
 * @brief Registers extension descriptors and factories, and adapts them into the existing activity registry.
 *
 * Registration and authorization are deliberately separate steps: a registered factory proves an
 * implementation exists, but `adapt` refuses to invoke it until `authorize` has recorded an exact granted
 * capability set for that qualified name. Every adapted dispatch is bound to the executor supplied at
 * registration, re-validates the frozen effect class and requested-capability containment against the
 * authorized grant, and only then creates one handler instance from the factory.
 */
export class registry {
  struct entry {
    activity_descriptor                     descriptor_;
    activity_factory                        factory_;
    async::executor*                        executor_;
    std::optional<std::vector<std::string>> authorized_capabilities_;
    std::shared_ptr<std::atomic_size_t>     live_instances_;
  };

  mutable std::shared_mutex              _mutex;
  std::unordered_map<std::string, entry> _entries;

public:
  /** @brief Construct an empty extension registry. */
  registry() = default;

  /**
   * @brief Register one immutable descriptor and its per-attempt factory before recovery can dispatch it.
   * @param descriptor Frozen contract identity, schema digests, effect, capabilities, and concurrency policy.
   * @param factory Per-attempt handler factory.
   * @param executor Executor every adapted invocation of this contract is bound to.
   * @return Success, or a descriptor/factory validation, duplicate, or incompatible-registration error.
   */
  auto register_extension(activity_descriptor descriptor, activity_factory factory, async::executor& executor)
      -> std::expected<void, error>;

  /**
   * @brief Record the exact capability grant authorizing invocation of a registered contract.
   *
   * The granted set must equal the descriptor's required capabilities exactly: a grant missing a required
   * capability is refused, and so is a grant that adds one the descriptor never declared, so authorization
   * itself can never widen what the frozen descriptor requires.
   *
   * @param qualified_name Identity returned by `activity_descriptor::qualified_name`.
   * @param granted_capabilities Exact capability set the host grants this contract.
   * @return Success, or an unknown-extension/invalid-authorization error.
   */
  auto authorize(std::string_view qualified_name, std::vector<std::string> granted_capabilities) -> std::expected<void, error>;

  /**
   * @brief Look up a registered descriptor.
   * @param qualified_name Identity returned by `activity_descriptor::qualified_name`.
   * @return Descriptor copy, empty when unregistered.
   */
  [[nodiscard]] auto find_descriptor(std::string_view qualified_name) const -> std::optional<activity_descriptor>;

  /**
   * @brief Report whether a registered contract has recorded an authorized capability grant.
   * @param qualified_name Identity returned by `activity_descriptor::qualified_name`.
   * @return `true` only once `authorize` has succeeded for this identity.
   */
  [[nodiscard]] auto is_authorized(std::string_view qualified_name) const -> bool;

  /**
   * @brief Return the number of registered descriptors.
   * @return Registry size.
   */
  [[nodiscard]] auto size() const -> std::size_t;

  /**
   * @brief Return the number of live handler instances currently owned for one contract.
   * @param qualified_name Identity returned by `activity_descriptor::qualified_name`.
   * @return Live instance count, zero when unregistered.
   */
  [[nodiscard]] auto active_instances(std::string_view qualified_name) const -> std::size_t;

  /**
   * @brief Read the durable frozen-contract tuple for one registered descriptor.
   * @param qualified_name Identity returned by `activity_descriptor::qualified_name`.
   * @return Contract identity, empty when unregistered.
   */
  [[nodiscard]] auto contract(std::string_view qualified_name) const -> std::optional<store::activity_contract_identity>;

  /**
   * @brief Read the frozen contract of every registered contract that also has an authorized grant.
   * @return Contract identities this host may currently invoke.
   */
  [[nodiscard]] auto authorized_contracts() const -> std::vector<store::activity_contract_identity>;

  /**
   * @brief Classify one persisted contract against live registration and authorization.
   *
   * This is a pure comparison against the recorded tuple; it never registers, authorizes, claims, or
   * dispatches anything, so inspecting an unavailable contract produces no effect.
   *
   * @param recorded Contract row read back from the durable store.
   * @return Availability classification and a redacted explanation.
   */
  [[nodiscard]] auto diagnose(const store::activity_contract& recorded) const -> contract_diagnostic;

  /**
   * @brief Adapt a registered, authorized contract into an activity registration for the existing worker.
   *
   * The returned registration's handler re-checks authorization, effect equality, requested-capability
   * containment, and the concurrency ceiling on every dispatch; none of those checks are baked in once at
   * adaptation time, so a later authorization change or capacity exhaustion is honored per attempt.
   *
   * @param qualified_name Identity returned by `activity_descriptor::qualified_name`.
   * @return An `activity::activity_registration` ready for `activity::activity_registry::register_activity`,
   *         or an unknown-extension error.
   */
  [[nodiscard]] auto adapt(std::string qualified_name) const -> std::expected<activity::activity_registration, error>;
};

/**
 * @brief What the durable record proves about one attempt's external effect (ADR-0045).
 *
 * Only `no_effect_admitted` permits repeating the effect, and it is trustworthy for exactly one
 * reason: no effect may start before its intent record commits, so the absence of an admitted
 * intent is a proof of absence rather than an absence of proof.
 */
export enum class effect_disposition {
  no_effect_admitted, /**< No admitted intent; the effect provably never started. */
  ambiguous_start,    /**< An intent committed and nothing was heard again; the outcome is unknown. */
  unresolved,         /**< Progress was checkpointed but no outcome is proven. */
  resolved,           /**< Terminal evidence proves what the effect did. */
};

/** @brief A recorded or observed process together with the operation it was started for. */
export struct process_claim {
  store::effect_process_identity identity_;      /**< Pid, start token, and process-tree ownership. */
  std::string                    operation_key_; /**< Operation the process was started for. */

  /**
   * @brief Compare identity and intended operation for exact equality.
   * @param other Claim compared against this one.
   * @return `true` when every component matches.
   */
  [[nodiscard]] auto operator==(const process_claim& other) const -> bool = default;
};

/** @brief Whether an observed process is the one an attempt started. */
export enum class process_ownership {
  owned,   /**< Every identity component and the intended operation agree. */
  reused,  /**< The pid matches but the start token does not; this is a different process. */
  foreign, /**< The observation describes a different process, tree, or operation. */
  unknown, /**< Nothing was recorded, or nothing was observed; neither proves absence. */
};

/**
 * @brief Decide whether an observed process is the one a recorded claim describes.
 *
 * A missing record and a missing observation both classify as `unknown`, never as absence: a
 * process that already exited is indistinguishable from one that never ran, and a host that died
 * before recording identity leaves the same silence as one that never spawned anything. A pid
 * match alone classifies as `reused` unless the start token also agrees.
 *
 * @param recorded Durably recorded claim, empty when identity was never published.
 * @param observed Live observation at the recorded pid, empty when nothing is there.
 * @return Ownership classification.
 */
export [[nodiscard]] auto classify_process_ownership(const std::optional<process_claim>& recorded,
                                                     const std::optional<process_claim>& observed) -> process_ownership;

/**
 * @brief Value-typed read-only projection of one activity's committed effect evidence.
 *
 * The view owns its records and holds no repository, connection, or database handle, so a
 * reconciler receives durable knowledge without receiving execution-state access, and
 * reconciliation logic can be tested against constructed evidence with no database at all.
 * Records are kept ordered by publication time then identifier.
 */
export class evidence_view {
  std::string                                _activity_id;
  std::vector<store::activity_effect_record> _records;

public:
  /** @brief Construct an empty view. */
  evidence_view() = default;

  /**
   * @brief Construct a view over one activity's committed records.
   * @param activity_id Activity the records belong to.
   * @param records Committed records, in any order; retained sorted by publication time then id.
   */
  evidence_view(std::string activity_id, std::vector<store::activity_effect_record> records);

  /** @brief Activity these records belong to. @return Activity identifier. */
  [[nodiscard]] auto activity_id() const -> std::string_view;

  /** @brief All committed records. @return Records ordered by publication time then identifier. */
  [[nodiscard]] auto records() const -> std::span<const store::activity_effect_record>;

  /** @brief Whether any record was published. @return `true` when the view holds no records. */
  [[nodiscard]] auto empty() const -> bool;

  /** @brief Distinct attempts that published a record. @return Attempt identifiers in first-publication order. */
  [[nodiscard]] auto attempts() const -> std::vector<std::string>;

  /**
   * @brief Records published by one attempt.
   * @param attempt_id Publishing attempt identifier.
   * @return Ordered records, empty when that attempt published nothing.
   */
  [[nodiscard]] auto attempt_records(std::string_view attempt_id) const -> std::vector<store::activity_effect_record>;

  /**
   * @brief Look up one record by its durable identity.
   * @param attempt_id Publishing attempt identifier.
   * @param operation_key Operation key unique within that attempt.
   * @return Matching record, empty when absent.
   */
  [[nodiscard]] auto find(std::string_view attempt_id, std::string_view operation_key) const
      -> std::optional<store::activity_effect_record>;

  /**
   * @brief Classify what one attempt's records prove about its effect.
   * @param attempt_id Attempt to classify.
   * @return Effect disposition for that attempt.
   */
  [[nodiscard]] auto disposition(std::string_view attempt_id) const -> effect_disposition;

  /**
   * @brief Classify the activity by its most blocking attempt.
   *
   * Ambiguity dominates: an attempt whose outcome is unknown is not masked by a sibling attempt
   * that resolved, because the unknown effect is still unaccounted for.
   *
   * @return Effect disposition for the activity as a whole.
   */
  [[nodiscard]] auto disposition() const -> effect_disposition;

  /**
   * @brief Process claims one attempt durably recorded.
   * @param attempt_id Attempt whose checkpoints are read.
   * @return Ordered claims, empty when identity was never published.
   */
  [[nodiscard]] auto process_claims(std::string_view attempt_id) const -> std::vector<process_claim>;

  /**
   * @brief Earliest record proving a terminal outcome, across every attempt.
   * @return Proving record, empty when no outcome is proven.
   */
  [[nodiscard]] auto proven_outcome() const -> std::optional<store::activity_effect_record>;

  /**
   * @brief Runtime-owned staging these records reference and therefore retain.
   * @return Distinct staged object keys in ascending order.
   */
  [[nodiscard]] auto staged_object_keys() const -> std::vector<std::string>;
};

/** @brief What a reconciler may do given committed evidence. */
export enum class reconciliation_action {
  retry,             /**< No effect was admitted; starting it now is safe. */
  accept_completion, /**< A terminal outcome is proven; accept it once without repeating the effect. */
  await_resolution,  /**< The outcome is unknown; do not repeat the effect. */
};

/** @brief Pure reconciliation finding derived from committed evidence alone. */
export struct reconciliation_decision {
  reconciliation_action                        action_{};           /**< What the evidence permits. */
  effect_disposition                           disposition_{};      /**< Why it permits that. */
  std::optional<store::activity_effect_record> proven_outcome_;     /**< Record proving the outcome, when one exists. */
  bool                                         documentary_only_{}; /**< The proof arrived under an obsolete fence. */
  std::string                                  detail_;             /**< Redacted operator-facing explanation. */
};

/**
 * @brief Decide what committed evidence permits, without performing any effect.
 *
 * This is a pure function of a value: it reads no database, starts nothing, and never reruns the
 * original effect to discover its outcome. A `documentary_only_` finding means the proof arrived
 * under an obsolete generation — it documents that the effect happened, and it does not make the
 * run eligible again; terminal acceptance stays separately fenced.
 *
 * @param evidence Committed records for one activity.
 * @return The permitted action and the reasoning behind it.
 */
export [[nodiscard]] auto reconcile(const evidence_view& evidence) -> reconciliation_decision;

/**
 * @brief Read one activity's committed evidence into a value-typed view.
 * @param repository Durable activity repository owning effect records.
 * @param activity_id Activity whose evidence is read.
 * @return A view holding no database handle, or a classified store error.
 */
export auto load_evidence(const store::activity_repository& repository, std::string_view activity_id)
    -> std::expected<evidence_view, store::error>;

/**
 * @brief Fenced intent, checkpoint, and evidence publication for one executing attempt.
 *
 * The publisher captures the activity, attempt, and both generations from the claim that
 * authorized the attempt, so a handler cannot publish under a fence it never held. Every call
 * returns only after a durable commit, which is what lets a handler treat a successful
 * `publish_intent` as permission to start its effect.
 */
export class evidence_publisher {
  store::activity_repository*  _repository;
  std::string                  _activity_id;
  std::string                  _attempt_id;
  std::uint64_t                _cancellation_generation{};
  std::uint64_t                _lease_generation{};
  std::function<std::string()> _identifiers;

public:
  /**
   * @brief Bind a publisher to the claim that authorized one attempt.
   * @param repository Durable activity repository that must outlive this publisher.
   * @param context Claimed activity and fenced attempt handed to the handler.
   * @param identifiers UUIDv7 source used for each newly published record.
   */
  evidence_publisher(store::activity_repository& repository, const activity::activity_context& context,
                     std::function<std::string()> identifiers);

  /**
   * @brief Commit the intent to perform one effect, before the effect starts.
   *
   * A handler must await this successfully before it starts the effect. That ordering is what
   * makes a missing intent a proof that nothing happened, and it is the only negative knowledge
   * recovery has.
   *
   * @param operation_key Stable key identifying this operation within the attempt.
   * @param content_json Canonical non-secret description of the intended effect.
   * @param published_at Publication time.
   * @return The committed record and whether it was an exact repeat, or a classified error.
   */
  auto publish_intent(std::string operation_key, std::string content_json, store::timestamp published_at)
      -> std::expected<store::published_effect_record, store::error>;

  /**
   * @brief Record the identity of a process started for an admitted operation.
   * @param operation_key Stable key identifying this checkpoint within the attempt.
   * @param identity Pid, start token, and process-tree ownership evidence.
   * @param content_json Canonical non-secret checkpoint content.
   * @param published_at Publication time.
   * @return The committed record and whether it was an exact repeat, or a classified error.
   */
  auto publish_process_identity(std::string operation_key, store::effect_process_identity identity, std::string content_json,
                                store::timestamp published_at) -> std::expected<store::published_effect_record, store::error>;

  /**
   * @brief Record progress for an admitted operation without asserting an outcome.
   * @param operation_key Stable key identifying this checkpoint within the attempt.
   * @param content_json Canonical non-secret checkpoint content.
   * @param published_at Publication time.
   * @return The committed record and whether it was an exact repeat, or a classified error.
   */
  auto publish_checkpoint(std::string operation_key, std::string content_json, store::timestamp published_at)
      -> std::expected<store::published_effect_record, store::error>;

  /**
   * @brief Record what an admitted effect did.
   *
   * A terminal record is what lets recovery accept an outcome instead of waiting. Published under
   * an obsolete generation this still commits, as documentary evidence of a prior effect.
   *
   * @param operation_key Stable key identifying this record within the attempt.
   * @param content_json Canonical non-secret evidence content.
   * @param terminal Whether this record proves the effect's final outcome.
   * @param staged_object_key Runtime-owned staging this evidence references and retains.
   * @param published_at Publication time.
   * @return The committed record and whether it was an exact repeat, or a classified error.
   */
  auto publish_evidence(std::string operation_key, std::string content_json, bool terminal,
                        std::optional<std::string> staged_object_key, store::timestamp published_at)
      -> std::expected<store::published_effect_record, store::error>;
};

/**
 * @brief Record every authorized contract durably and return the rows this host can resolve.
 *
 * Recording is idempotent on the frozen tuple, so restarting a host with unchanged descriptors recovers
 * the same contract rows instead of creating new ones. The returned identifiers are what a worker's
 * claim filter and a diagnostic query both consume.
 *
 * @param source Registry whose authorized descriptors are being persisted.
 * @param repository Durable activity repository owning contract rows.
 * @param identifiers UUIDv7 source used only when a contract is recorded for the first time.
 * @param recorded_at Admission time used only on first record.
 * @return Durable contract row identifiers, or a classified store error.
 */
export auto record_contracts(const registry& source, store::activity_repository& repository,
                             const std::function<std::string()>& identifiers, store::timestamp recorded_at)
    -> std::expected<std::vector<std::string>, store::error>;

/**
 * @brief Report every persisted contract that blocks non-terminal work on this host.
 *
 * The report is produced entirely from durable rows and live registrations; no activity is claimed,
 * leased, dispatched, or failed to produce it.
 *
 * @param source Registry describing what this host implements.
 * @param repository Durable activity repository owning contract and activity rows.
 * @param resolvable_contract_ids Contract rows this host can resolve, from `record_contracts`.
 * @return Classified diagnostics ordered by contract name, or a classified store error.
 */
export auto missing_contracts(const registry& source, const store::activity_repository& repository,
                              const std::vector<std::string>& resolvable_contract_ids)
    -> std::expected<std::vector<contract_diagnostic>, store::error>;

/**
 * @brief Record every authorized contract durably and return each qualified name's persisted row id.
 *
 * Recording is idempotent on the frozen tuple, exactly as `record_contracts`; this variant keeps the
 * per-name correspondence a caller needs to pin a *new* scheduling decision to the row identifying the
 * exact contract it resolved, rather than only the flat id list `record_contracts` returns for the
 * worker's claim filter.
 *
 * @param source Registry whose authorized descriptors are being persisted.
 * @param repository Durable activity repository owning contract rows.
 * @param identifiers UUIDv7 source used only when a contract is recorded for the first time.
 * @param recorded_at Admission time used only on first record.
 * @return Qualified name to durable contract row id, or a classified store error.
 */
export auto record_contract_ids(const registry& source, store::activity_repository& repository,
                                const std::function<std::string()>& identifiers, store::timestamp recorded_at)
    -> std::expected<std::unordered_map<std::string, std::string>, store::error>;

} // namespace centurion::extension
