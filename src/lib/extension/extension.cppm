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

} // namespace centurion::extension
