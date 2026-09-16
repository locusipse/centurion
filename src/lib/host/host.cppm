/**
 * @file
 * @brief Declares on-demand shared-host coordination: exclusive startup, ownership lifetime,
 *        bounded readiness, compatibility, and stale-endpoint recovery (ADR-0049, task 6474).
 *
 * `docs/library-consumption.md`'s "On-demand lifecycle" section states the contract this module
 * implements: *"One startup owner holds an OS-backed lock per canonical protocol/state identity.
 * Waiters join readiness with a bounded deadline and verify protocol, configuration, and extension
 * compatibility."*
 *
 * Two properties are load-bearing and everything else follows from them.
 *
 * **The kernel decides exclusivity.** `startup_lock` holds `flock(LOCK_EX | LOCK_NB)` on a
 * per-identity lock file for the whole life of the host process. The check and the acquisition are
 * one syscall, so there is no window in which two callers both believe they may start; and the
 * kernel releases the lock when the holder dies by any means, so there is no stale-lock sweep to
 * get wrong.
 *
 * **A pid can veto a reclamation but never authorize one.** Removing a published endpoint requires
 * holding the lock, which a live host is holding, so a live owner is structurally unreclaimable
 * whatever a recycled pid appears to say. Process evidence is produced by
 * `centurion::extension`'s existing attestation machinery (ADR-0046) rather than a second scheme:
 * `attest_process_start` reads the kernel's own start marker, and a host that cannot obtain one
 * publishes a record with *no* typed identity, so `classify_process_ownership` answers `unknown`
 * instead of comparing two substituted placeholders and concluding `owned`.
 *
 * This interface unit owns startup. Retirement -- admission serialized against draining, integration
 * liveness holds, the idle decision, and the ordered `retire_host` sequence below -- lives in the
 * `:retirement` partition (ADR-0050, task 6475), which is also where `lifecycle_state` now lives
 * because that decision is what made it load-bearing. Drain and shutdown remain task 6476.
 * @see docs/adr/0049-on-demand-shared-host-ownership.md
 * @see docs/adr/0050-host-retirement-and-admission-drain-serialization.md
 * @see docs/adr/0046-effect-evidence-admission-and-outcome-identity.md
 * @see docs/library-consumption.md
 * @see host.cpp
 */
export module centurion.host;

export import :retirement;

import centurion.config;
import centurion.extension;
import centurion.store;
import std;

export namespace centurion::host {

/** @brief Grammar version of a published endpoint record; a reader refuses any other value. */
inline constexpr std::uint32_t endpoint_record_schema_version = 1U;

/** @brief Canonical wire-contract identity every party to a host must agree on. */
inline constexpr std::string_view canonical_protocol_version = "centurion.v1";

/** @brief Fixed byte ceiling on a diagnostic detail, so no diagnostic can be grown by its input. */
inline constexpr std::size_t max_diagnostic_bytes = 240U;

/**
 * @brief The identity two parties must agree on before one submits work to the other.
 *
 * A host serves exactly one of these, and it names the **protected resource** -- the wire contract
 * and the durable state -- rather than the endpoint that happens to serve it. Read what that does
 * and does not buy, because tasks 6475 and 6476 build on it and the boundary is easy to overstate.
 *
 * - It is **not** the socket path, and this module does **not** prevent two hosts from being
 *   configured onto one path. The socket is a single fixed name today (`runtime/centuriond-v1.sock`,
 *   chosen by `config::load_service_plane_snapshot` and `config::client_settings`), so every
 *   identity under one runtime directory shares it. What the lock excludes is two hosts of *one*
 *   identity; two hosts of *different* identities are excluded by nothing here.
 * - Only `protocol_version_` and `state_digest_` partition the coordination namespace
 *   (`identity_digest`). Keeping the state digest in the identity is what keeps the collision above
 *   away from the resource that actually matters: two callers naming one database resolve to one
 *   lock whatever else they disagree on, so they cannot both open it.
 * - `profile_fingerprint_` is carried in the record and *checked* by `verify_compatibility`, never
 *   used to partition. Two callers that disagree on it therefore contend for one lock, find each
 *   other, and the loser is refused with `incompatible` -- rather than taking separate locks,
 *   contending over nothing, and both starting a host against the same database.
 *
 * @see docs/adr/0049-on-demand-shared-host-ownership.md, "What the identity keys on".
 */
struct host_identity {
  std::string protocol_version_;    /**< Wire contract, normally `canonical_protocol_version`. */
  std::string state_digest_;        /**< Digest of the canonical durable-state location. */
  std::string profile_fingerprint_; /**< `runtime_policy::effective_configuration::fingerprint_`; a compatibility check, not a
                                       partition key. */

  /**
   * @brief Compare every identity component for exact equality.
   * @param other Identity compared against this one.
   * @return `true` when every component matches.
   */
  [[nodiscard]] auto operator==(const host_identity& other) const -> bool = default;
};

/**
 * @brief Digest the canonical location of a host's durable state.
 *
 * The path is lexically normalized and made absolute, and resolved through the filesystem when it
 * (or its parent) exists, so two spellings of one database are one identity. A path that cannot be
 * resolved at all is digested as written rather than rejected: a host may legitimately be starting
 * against a database that does not exist yet.
 *
 * @param database_path Durable-state path, as the invocation edge resolved it.
 * @return Lowercase hex SHA-256 of the canonical path.
 */
[[nodiscard]] auto canonical_state_digest(const std::filesystem::path& database_path) -> std::string;

/**
 * @brief Reduce an identity to the stable file-name component its lock and record share.
 *
 * Keyed on `protocol_version_` and `state_digest_` only -- the resources exclusive startup actually
 * protects. `profile_fingerprint_` is deliberately excluded so that callers disagreeing on it
 * *contend* rather than partitioning into locks that never meet; the disagreement is then answered
 * by `verify_compatibility` as an `incompatible` refusal.
 *
 * @param identity Canonical host identity.
 * @return 32 lowercase hex characters.
 */
[[nodiscard]] auto identity_digest(const host_identity& identity) -> std::string;

/** @brief One host-installed workflow bundle, as a caller sees it when checking catalog agreement. */
struct catalog_entry {
  std::string   name_;             /**< Bundle name. */
  std::uint64_t version_{};        /**< Bundle version. */
  bool          published_{false}; /**< Whether this version is the name's current selection. */

  /**
   * @brief Compare every catalog component for exact equality.
   * @param other Entry compared against this one.
   * @return `true` when every component matches.
   */
  [[nodiscard]] auto operator==(const catalog_entry& other) const -> bool = default;
};

/**
 * @brief Digest a bundle catalog independently of the order it was enumerated in.
 *
 * `ListWorkflowBundles` pages a stable order, but a caller assembling a requirement need not, and
 * two callers that agree on the catalog must produce one digest. Entries are therefore canonicalized
 * before hashing. An **empty catalog is valid** and digests to a defined value rather than to an
 * error or an empty string: a host that has installed nothing is a perfectly good host to inspect,
 * which is what scenario 2667 asserts.
 *
 * @param entries Catalog entries in any order, possibly none.
 * @return Lowercase hex SHA-256 of the canonicalized catalog.
 */
[[nodiscard]] auto catalog_digest(std::span<const catalog_entry> entries) -> std::string;

/**
 * @brief What one host published about itself once it was ready to serve.
 *
 * Published only after readiness, and published atomically (written to a sibling temporary in the
 * same owner-only directory and renamed), so a reader observes the previous record or this one and
 * never a partial one.
 */
struct host_endpoint_record {
  std::uint32_t schema_version_{endpoint_record_schema_version}; /**< Record grammar version. */
  std::string   instance_id_;   /**< Identifies this host *instance*, distinct across restarts. */
  host_identity identity_;      /**< Identity this instance serves. */
  std::string   socket_target_; /**< Canonical `unix:/absolute/path` gRPC target. */
  std::int64_t  pid_{};         /**< Owner's pid; corroborating evidence only, never authority. */
  std::optional<store::effect_process_identity>
               process_identity_;   /**< Attested owner identity; empty when no trustworthy marker exists. */
  std::string  attestation_detail_; /**< Redacted reason the owner could not attest itself, when it could not. */
  std::string  catalog_digest_;     /**< Catalog digest observed at readiness. */
  std::int64_t ready_at_ms_{};      /**< Epoch milliseconds at which readiness was published. */
  std::int64_t idle_retirement_ms_{default_idle_retirement.count()}; /**< Idle policy this host will apply (task 6475). */

  /**
   * @brief Whether this record carries a trustworthy process marker.
   *
   * Derived from the option's engagement rather than stored separately, so there is no way for a
   * flag and an identity to disagree, and no placeholder identity to write when attestation fails.
   *
   * @return `true` when a typed process identity was recorded.
   */
  [[nodiscard]] auto attested() const -> bool {
    return process_identity_.has_value();
  }
};

/**
 * @brief Serialize a record to its canonical JSON form.
 * @param record Record to encode.
 * @return Canonical JSON text.
 */
[[nodiscard]] auto encode_endpoint_record(const host_endpoint_record& record) -> std::string;

/**
 * @brief Parse a published record, failing closed on anything unrecognized.
 *
 * An unknown schema version, an unknown key, a duplicate key, a missing required member, or a
 * wrongly typed member is a parse failure rather than a partially trusted record.
 *
 * @param text Record JSON.
 * @return The parsed record, or a redacted reason it could not be trusted.
 */
[[nodiscard]] auto decode_endpoint_record(std::string_view text) -> std::expected<host_endpoint_record, std::string>;

/** @brief Which agreement a candidate host failed. */
enum class incompatibility_reason {
  record_schema,       /**< The record's grammar version is not one this build reads. */
  protocol_version,    /**< The host serves a different wire contract. */
  state_digest,        /**< The host owns different durable state. */
  profile_fingerprint, /**< The host froze a different effective configuration. */
  catalog_digest,      /**< The host offers a different bundle catalog than the caller requires. */
};

/** @brief A refusal to join a host, carrying a bounded operator-facing reason. */
struct incompatibility {
  incompatibility_reason reason_{}; /**< Which agreement failed. */
  std::string            detail_;   /**< Bounded, digest-only explanation; never caller content. */
};

/** @brief What a caller requires of a host before it will submit anything to it. */
struct host_requirement {
  host_identity              identity_;       /**< Identity the caller intends to reach. */
  std::optional<std::string> catalog_digest_; /**< Required catalog digest; empty accepts any catalog. */
};

/**
 * @brief Decide whether a published host is the one a caller may use.
 *
 * A mismatch is a refusal to *join*, never a reason to reclaim: reclamation requires the startup
 * lock, which the incompatible live host is holding. So an incompatible host is reported and left
 * running, and no request is attached to it — scenario 2668's "no request is silently attached to
 * the wrong instance".
 *
 * @param record Record the candidate host published.
 * @param requirement What the caller requires.
 * @return Empty on agreement, or the first disagreement with a bounded detail.
 */
[[nodiscard]] auto verify_compatibility(const host_endpoint_record& record, const host_requirement& requirement)
    -> std::expected<void, incompatibility>;

/** @brief What may be concluded about a published endpoint whose owner did not answer. */
enum class endpoint_liveness {
  live_owner,    /**< Something holds the startup lock; the endpoint must not be touched. */
  reclaimable,   /**< The owner is gone and its endpoint may be replaced. */
  indeterminate, /**< The evidence contradicts itself; refuse to act rather than guess. */
};

/**
 * @brief The three facts a stale-endpoint decision is allowed to depend on.
 *
 * Deliberately value-typed and complete: `classify_stale_endpoint` performs no I/O, so its whole
 * truth table is exercisable with no processes, files, or locks at all — the same separation
 * `extension::reconcile` makes between gathering evidence and deciding on it.
 */
struct stale_endpoint_evidence {
  bool                         lock_acquired_{false}; /**< Whether *this* caller now holds the exclusive startup lock. */
  extension::process_ownership ownership_{
      extension::process_ownership::unknown}; /**< What the record's process claim classifies as, now. */
  bool endpoint_present_{false};              /**< Whether a record was published at all. */
};

/**
 * @brief Decide whether a published endpoint may be reclaimed.
 *
 * The lock is the authority. Without it the answer is `live_owner` whatever the process evidence
 * says, which is precisely what stops a recycled pid from displacing a running host. With it, an
 * `owned` classification is a contradiction — a live owner would still hold its lock — so the
 * answer is `indeterminate` and nothing is removed. Every other classification, `unknown` included,
 * is reclaimable, because the lock already established that the owner is gone; a host that could
 * never attest itself is therefore recoverable exactly like one that could.
 *
 * @param evidence Lock state, process classification, and whether a record exists.
 * @return The reclamation decision.
 */
[[nodiscard]] auto classify_stale_endpoint(const stale_endpoint_evidence& evidence) -> endpoint_liveness;

/**
 * @brief Classify a published record's owner against the process living at its pid right now.
 *
 * A record published without a trustworthy marker carries no typed identity, so this reports
 * `unknown` rather than matching a placeholder. It is the I/O half of the decision above and is
 * kept separate from it for exactly that reason.
 *
 * @param record Published record whose owner is being probed.
 * @return Ownership classification from `extension::classify_process_ownership`.
 */
[[nodiscard]] auto observe_record_ownership(const host_endpoint_record& record) -> extension::process_ownership;

/**
 * @brief Exclusive startup ownership, held by the host process for its whole lifetime.
 *
 * Move-only, and released only by destruction or `release()`. The kernel releases the underlying
 * `flock` when this process exits by any means, including `SIGKILL`, so a crashed host frees the
 * identity with no cleanup path and no timeout.
 */
class startup_lock {
  int                   _descriptor{-1};
  std::filesystem::path _path;

public:
  /** @brief Construct an unheld lock. */
  startup_lock() = default;

  /**
   * @brief Adopt an already acquired lock descriptor.
   * @param descriptor Open descriptor holding `LOCK_EX`; ownership transfers.
   * @param path Lock file the descriptor refers to.
   */
  startup_lock(int descriptor, std::filesystem::path path);

  /** @brief Release the lock if still held. */
  ~startup_lock();

  startup_lock(const startup_lock&)                    = delete;
  auto operator=(const startup_lock&) -> startup_lock& = delete;

  /**
   * @brief Transfer ownership of a held lock.
   * @param other Lock to move from; left unheld.
   */
  startup_lock(startup_lock&& other) noexcept;

  /**
   * @brief Transfer ownership of a held lock.
   * @param other Lock to move from; left unheld.
   * @return This lock.
   */
  auto operator=(startup_lock&& other) noexcept -> startup_lock&;

  /** @brief Whether this object holds the lock. @return `true` while held. */
  [[nodiscard]] auto held() const -> bool {
    return _descriptor >= 0;
  }

  /** @brief Lock file this object refers to. @return The lock path, empty when unheld. */
  [[nodiscard]] auto path() const -> const std::filesystem::path& {
    return _path;
  }

  /** @brief Release the lock, ending this process's claim on the identity. */
  void release();
};

/**
 * @brief Attempt to become the startup owner for one identity, without blocking.
 *
 * The lock file is created (owner-only) if absent and never removed: removing it would let a second
 * caller create a fresh inode and lock *that*, so two callers could hold "the" lock at once. The
 * file is a rendezvous point, not state.
 *
 * @param lock_path Per-identity lock file beneath the owner-only runtime directory.
 * @return A held lock, an empty option when another process holds it, or a redacted I/O failure.
 */
[[nodiscard]] auto acquire_startup_lock(const std::filesystem::path& lock_path)
    -> std::expected<std::optional<startup_lock>, std::string>;

/** @brief The per-identity coordination files beneath the owner-only runtime directory. */
struct host_paths {
  std::filesystem::path runtime_;  /**< Owner-only `~/.centurion/runtime` directory. */
  std::filesystem::path lock_;     /**< `runtime/host-<digest>.lock`. */
  std::filesystem::path endpoint_; /**< `runtime/host-<digest>.json`. */
};

/**
 * @brief Resolve one identity's coordination file paths.
 * @param layout Resolved Centurion configuration layout.
 * @param identity Canonical host identity.
 * @return The lock and endpoint paths for that identity.
 */
[[nodiscard]] auto resolve_host_paths(const config::paths& layout, const host_identity& identity) -> host_paths;

/**
 * @brief What a launcher reports once its runtime is initialized and listening.
 *
 * Returned by the caller-supplied launcher rather than computed here, because this module composes
 * no runtime: it does not construct `daemon::runtime`, open a database, or arm a listener.
 */
struct host_launch {
  std::string socket_target_;  /**< Canonical `unix:/absolute/path` target now serving. */
  std::string catalog_digest_; /**< Catalog digest observed at readiness. */
  /**
   * @brief Idle policy the launcher actually applies, when it differs from the one it was asked for.
   *
   * Engaged only by a launcher that resolved a *different* policy than
   * `bootstrap_options::idle_retirement_ms_` asked for; empty means "the option, unchanged", which
   * is what `acquire_host` then publishes. It is an option rather than a defaulted number because
   * the two are not distinguishable otherwise, and the trap that cost this milestone a scenario is
   * exactly that indistinguishability: a defaulted 60000 read as a deliberate 60000 silently
   * overwrote a caller's configured policy, so the record advertised a grace no part of the process
   * was applying (task 6740, scenario 2912). With the option engaged or empty, the published value
   * is always the applied one and the record can be asserted against directly.
   */
  std::optional<std::int64_t> idle_retirement_ms_{};
};

/**
 * @brief Caller-supplied startup of the actual runtime, invoked only by the winning owner.
 *
 * Invoked exactly once per successful `acquire_host` in the owner role, in the owner's own process,
 * with the caller's readiness deadline so it may bound itself. It must return only when the host is
 * genuinely serving. The bootstrap does not abandon a launcher that overruns that deadline:
 * abandoning a half-initialized owner would mean releasing the lock while a runtime that has
 * already opened the database is still coming up, which is exactly how a second host gets started.
 */
using host_launcher = std::function<std::expected<host_launch, std::string>(std::chrono::milliseconds deadline)>;

/** @brief Role a caller ended up in. */
enum class bootstrap_role {
  owner,  /**< This caller won the lock, launched the host, and holds the identity. */
  joined, /**< A compatible host was already serving; this caller attached to it. */
};

/** @brief Why an on-demand bootstrap could not produce a usable host. */
enum class bootstrap_error_code {
  readiness_timeout,     /**< A waiter's deadline elapsed before a compatible host published. */
  instance_retired,      /**< The instance a session bound to is gone: retracted, or dead without retracting. */
  incompatible,          /**< A host is serving this identity's slot but disagrees; it was left running. */
  initialization_failed, /**< This caller owned startup and its launcher failed. */
  indeterminate_owner,   /**< Endpoint evidence contradicted itself; nothing was reclaimed. */
  io,                    /**< The coordination directory or files could not be used. */
};

/** @brief A classified bootstrap failure with a bounded operator-facing reason. */
struct bootstrap_error {
  bootstrap_error_code           code_{};          /**< Failure classification. */
  std::string                    detail_;          /**< Bounded reason; never unbounded caller or launcher content. */
  std::optional<incompatibility> incompatibility_; /**< Populated for `incompatible`. */
};

/** @brief A verified attachment to one host instance. */
struct host_session {
  bootstrap_role       role_{};    /**< Whether this caller owns the host or joined it. */
  host_endpoint_record record_;    /**< The record that was verified. */
  startup_lock         ownership_; /**< Held only in the `owner` role; releasing it ends the claim. */
};

/** @brief How a caller wants an on-demand host obtained. */
struct bootstrap_options {
  config::paths             layout_;                     /**< Resolved Centurion configuration layout. */
  host_requirement          requirement_;                /**< Identity and catalog the caller requires. */
  std::chrono::milliseconds readiness_deadline_{30'000}; /**< Bound on *waiting* for another caller's host. */
  std::chrono::milliseconds poll_interval_{25};          /**< Waiter poll cadence. */
  /**
   * @brief Idle policy this host applies, and therefore the one it publishes.
   *
   * Read by `acquire_host` and carried onto the published record unless the launcher reports a
   * different applied policy in `host_launch::idle_retirement_ms_`. Before task 6740 this field was
   * read by nothing at all and the record carried the launch value instead, so a caller that set
   * this published a policy it was not applying.
   */
  std::int64_t idle_retirement_ms_{default_idle_retirement.count()};
};

/**
 * @brief Obtain a compatible host for one identity, starting one on demand if none is serving.
 *
 * Exactly one caller among any number racing on one identity becomes the owner, because the lock
 * that decides it is acquired by a single syscall. Every other caller waits, bounded, for that
 * owner's record and verifies it before returning. A caller that finds an incompatible live host is
 * told so and the host is left alone; a caller that finds a genuinely abandoned endpoint reclaims
 * it only while holding the lock, so a live owner cannot be displaced by pid evidence.
 *
 * @param options Layout, requirement, and bounds.
 * @param launcher Invoked only in the owner role, to start and await the runtime.
 * @return A verified session, or a classified bounded failure.
 */
[[nodiscard]] auto acquire_host(const bootstrap_options& options, const host_launcher& launcher)
    -> std::expected<host_session, bootstrap_error>;

/**
 * @brief Re-read the published record and confirm the bound instance is still serving.
 *
 * A Unix socket connection is bound to an inode, so a replacement host that unlinks and rebinds the
 * path creates a new inode and existing connections break rather than being redirected. This closes
 * the remaining gap for a caller that *reconnects*: it learns it reached a different instance
 * instead of assuming it did not.
 *
 * A matching `instance_id_` is **not** on its own evidence of life, and this must not be weakened
 * back to one. A crashed owner never retracts its record -- that is this design's premise -- so
 * after exactly the failure the module is built around, the record is still on disk and still
 * matches. Liveness is therefore established the way `acquire_host` establishes it: the identity's
 * startup lock is probed, because a lock found free proves the owner that held it for its whole
 * lifetime is gone, and the endpoint is probed for an answer. The lock probe is a *shared* request:
 * two callers asking about one dead owner at the same instant must not mistake each other for it.
 *
 * The two failures are distinguished:
 * - `instance_retired` -- the instance this session bound to is gone, whether it retracted its
 *   record cleanly or died holding it.
 * - `incompatible` -- a *different* instance now serves this identity.
 *
 * @param layout Resolved Centurion configuration layout.
 * @param session Session to re-verify.
 * @return Empty when the bound instance is still serving, or a classified bounded failure.
 */
[[nodiscard]] auto verify_session_current(const config::paths& layout, const host_session& session)
    -> std::expected<void, bootstrap_error>;

/**
 * @brief Publish a readiness record atomically into the owner-only runtime directory.
 *
 * Exposed because task 6476 must retract and republish records as a host drains, and because a test
 * needs to construct an endpoint without launching a runtime.
 *
 * @param endpoint_path Destination record path.
 * @param record Record to publish.
 * @return Empty on success, or a redacted I/O failure.
 */
[[nodiscard]] auto publish_endpoint_record(const std::filesystem::path& endpoint_path, const host_endpoint_record& record)
    -> std::expected<void, std::string>;

/**
 * @brief Read a published readiness record.
 * @param endpoint_path Record path.
 * @return The record, an empty option when none is published, or a redacted failure.
 */
[[nodiscard]] auto read_endpoint_record(const std::filesystem::path& endpoint_path)
    -> std::expected<std::optional<host_endpoint_record>, std::string>;

/**
 * @brief Retract a published readiness record so no further caller joins this instance.
 *
 * Task 6476 calls this before releasing ownership. It is not itself a reclamation: it removes only
 * a record this process published, under a lock this process holds.
 *
 * @param endpoint_path Record path.
 * @return Empty on success or when nothing was published, or a redacted I/O failure.
 */
[[nodiscard]] auto retract_endpoint_record(const std::filesystem::path& endpoint_path) -> std::expected<void, std::string>;

/**
 * @brief One ordered step of the retirement sequence, recorded so the order can be asserted.
 *
 * The order is the safety property, not a convenience: ADR-0049 requires that a host retract its
 * endpoint record *before* releasing ownership, because the reverse leaves a published record
 * naming a live process against a free lock, which `classify_stale_endpoint` reports as
 * `indeterminate` and refuses to reclaim.
 */
enum class retirement_step {
  drained,            /**< Admission closed and every admitted submission finished. */
  retracted,          /**< The endpoint record was removed, so no further caller joins. */
  stopped_serving,    /**< The listener was closed, so the socket path no longer answers. */
  released_ownership, /**< The startup lock was released, freeing the identity. */
  terminated,         /**< The process was ended. */
};

/**
 * @brief Actions the retirement sequence needs from its embedding host.
 *
 * Both are supplied rather than defaulted because neither can be performed by this library: it
 * composes no runtime and owns no `main`.
 */
struct retirement_hooks {
  std::function<void()> stop_serving_; /**< Close the listener and unbind the socket. Required. */
  std::function<void()> terminate_;    /**< End the process. Required; see `retire_host`. */
};

/**
 * @brief What the retirement sequence actually did, in the order it did it.
 *
 * `steps_` records only steps that *happened*: a step absent from it did not run, and an optional
 * step that failed is never listed. Each optional step also carries its own flag, so a caller does
 * not have to search the vector, and `detail_` accumulates **every** failure rather than keeping
 * only the first -- a retraction failure must not mask the fact that no stop-serving hook ran and
 * the socket may still be answering. The byte cap is shared evenly across the failures rather than
 * spent first-come, so a diagnostic that embeds an unbounded path cannot crowd the others out.
 */
struct retirement_report {
  std::vector<retirement_step> steps_;                /**< Steps that ran, in execution order; an absent step did not run. */
  bool                         retracted_{};          /**< Whether the endpoint record was actually removed. */
  bool                         stopped_serving_{};    /**< Whether the stop-serving hook ran, so the socket no longer answers. */
  bool                         ownership_released_{}; /**< Whether the identity was freed. */
  bool                         terminated_{};         /**< Whether the process end hook ran. */
  std::string detail_; /**< Bounded diagnostic, `; `-joined across every failure, each given an equal share of the cap; empty on a
                          clean retirement. */
};

/**
 * @brief Retire this host: stop admitting, retract, stop serving, release the identity, and exit.
 *
 * Takes the session **by value** so the `startup_lock` it carries is destroyed here rather than
 * left to a caller who might drop it at the wrong moment. That is what makes ADR-0049's ordering
 * rule structural: retraction happens inside this function, ahead of the destruction that frees the
 * lock, and there is no arrangement of caller code that can reverse the two.
 *
 * ADR-0049's first constraint is the one this function exists to honor: **a host that stops serving
 * but does not exit still holds its `flock`**, so the identity stays claimed against a host that no
 * longer serves. Two things answer that here. Ownership is released explicitly and before
 * `terminate_` runs, so even a caller whose terminator does nothing has freed the identity rather
 * than stranding it; and `stop_serving_` runs before that release, so the socket is unbound before
 * the lock a replacement host will take is available -- a released lock never advertises a host
 * that is still answering.
 *
 * An empty `terminate_` is a contract violation rather than a defaulted convenience: the sequence
 * still runs and still frees the identity, but the report says `terminated_ == false` and carries a
 * detail, so a composition that forgot to exit is visible instead of silently becoming a host that
 * serves nothing. The same is true of an empty `stop_serving_` and of a retraction that fails: each
 * omission is reported in its own flag and appends its own diagnostic, so neither can hide the
 * other and `steps_` never claims a step that did not run.
 *
 * The drain this begins with waits for admitted *submissions*, not for every durable write in the
 * process -- resumes, interaction answers, run control, console starts and bundle installs take no
 * lease. Bounding those is task 6476's; nothing here should be read as having waited for them.
 *
 * @param gate Gate to drain; it is left `stopped`.
 * @param session Session whose ownership is being given up; consumed.
 * @param endpoint_path Record path published for this identity.
 * @param hooks Embedding-host actions.
 * @return What was done, in order.
 */
[[nodiscard]] auto retire_host(admission_gate& gate, host_session session, const std::filesystem::path& endpoint_path,
                               const retirement_hooks& hooks) -> retirement_report;

// ---------------------------------------------------------------------------
// Bounded shutdown (ADR-0051, task 6476)
// ---------------------------------------------------------------------------

/**
 * @brief The two deadlines an explicit shutdown is bounded by.
 *
 * Defaults match `docs/library-consumption.md`'s stated policy and
 * `runtime::policy`'s `graceful_shutdown_` / `force_stop_grace_`. They are separate numbers because
 * they bound different things and are enforced by different mechanisms: the graceful deadline
 * bounds a *cooperative* wait performed by the shutting-down thread, and the force deadline bounds
 * the *process*, enforced by a watchdog that shares nothing with it.
 */
struct shutdown_policy {
  std::chrono::milliseconds graceful_{30'000};   /**< How long owned work is given to finish after cancellation is requested. */
  std::chrono::milliseconds force_grace_{5'000}; /**< Additional grace after the graceful deadline before the process is ended. */
};

/**
 * @brief Durable work this host is leaving behind, re-observed after the drain.
 *
 * ADR-0050 records that the retirement decision is taken *before* the drain and never re-checked, so
 * a submission admitted in the window between them is committed and then abandoned. For an explicit
 * shutdown re-checking cannot change the answer -- the operator asked the host to stop, and
 * `classify_retirement` answers `retire` unconditionally for `shutdown_requested_` -- so the closure
 * this decision takes is the other one ADR-0050 offers: the evidence is **re-observed after the
 * drain** and reported. That is what turns the window from silent loss into a recorded handover, and
 * it is what scenario 2673 means by "reopening shows incomplete effects and reconciliation
 * requirements, and descendants are accounted for".
 *
 * Every count here is read from durable state, never from what this process happened to remember.
 * Descendants need no separate query because a descendant *is* a run: `non_terminal_runs` enumerates
 * the whole forest, and `root_run_ids_` records which trees they belong to, so a reader can tell a
 * partially-interrupted tree from an untouched one without trusting a live process's bookkeeping.
 */
struct unresolved_work {
  bool        observed_{};          /**< Whether the durable re-observation succeeded. `false` means *unknown*, never *none*. */
  std::size_t non_terminal_runs_{}; /**< Runs, at any depth, that were still non-terminal when the host stopped. */
  std::size_t parked_runs_{};       /**< Of those, runs durably awaiting an operator or an explicit resume. */
  std::size_t reconciliation_required_{}; /**< Activities whose effect outcome is uncertain and must be reconciled. */
  std::vector<std::string>
              root_run_ids_; /**< Distinct roots of the interrupted forest, sorted; bounded by `max_reported_roots`. */
  std::string detail_;       /**< Bounded reason the observation failed, empty when it succeeded. */
};

/** @brief Cap on how many distinct root run ids `unresolved_work` reports, so a report cannot be grown by its input. */
inline constexpr std::size_t max_reported_roots = 16U;

/**
 * @brief Re-read the durable work a stopping host is leaving behind.
 *
 * Deliberately a free function over repositories rather than a member of anything: a composition
 * binds it into `shutdown_hooks::observe_unresolved_`, and a composition whose store is already
 * closed simply supplies no hook and gets `observed_ == false`, which reports *unknown* rather than
 * an invented *none*.
 *
 * @param repository Durable workflow repository.
 * @param activities Durable activity repository consulted for outstanding reconciliation.
 * @return What remains, or a redacted store failure.
 */
[[nodiscard]] auto observe_unresolved_work(const store::workflow_repository& repository,
                                           const store::activity_repository& activities)
    -> std::expected<unresolved_work, std::string>;

/**
 * @brief A process deadline enforced by a thread that shares nothing with the runtime executor.
 *
 * Scenario 2677 is the reason this type exists and the reason it is this shape. When one native
 * handler blocks the runtime executor, everything scheduled on that executor -- including any
 * deadline the runtime might have armed for itself -- stops running too, so a deadline that lives
 * anywhere the handler can block is not a deadline at all. Independence here is structural, and it
 * rests on four properties that are each cheap to verify by reading:
 *
 * - The wait runs on **its own `std::thread`**, created by `arm` and posted to no executor.
 * - It blocks on **its own mutex and condition variable**, which are private to this object and are
 *   taken only by `arm`, `disarm`, and the watchdog thread. No handler, gate, store, or listener
 *   can hold either, so no handler can delay the wake.
 * - It holds **no pointer to any handler, listener, executor, or gate**. It therefore cannot
 *   destroy a live handler object even by accident -- there is nothing reachable from it to destroy.
 * - Firing is exactly one call to the supplied action, which is contracted to end the **process**.
 *   ADR-0051 requires that action to be an immediate process end (`_exit` or a signal) rather than a
 *   graceful teardown, precisely because a graceful teardown would run destructors of objects a
 *   blocked handler is still executing inside. The watchdog terminates the process, never a
 *   handler.
 *
 * A watchdog that has fired is not re-armable; construct another. Destruction disarms and joins, so
 * an embedding host that returns from a *successful* shutdown never leaves a thread behind.
 */
class force_deadline_watchdog {
  struct shared_state {
    mutable std::mutex                    mutex_;
    std::condition_variable               wake_;
    bool                                  disarmed_{};
    bool                                  fired_{};
    std::chrono::steady_clock::time_point deadline_{};
    std::function<void()>                 force_terminate_;
  };

  std::shared_ptr<shared_state> _state;
  std::thread                   _thread;

public:
  /** @brief Construct a disarmed watchdog. */
  force_deadline_watchdog() = default;

  /** @brief Disarm and join. A watchdog that already fired has ended the process, so this is a no-op there. */
  ~force_deadline_watchdog();

  force_deadline_watchdog(const force_deadline_watchdog&)                    = delete;
  auto operator=(const force_deadline_watchdog&) -> force_deadline_watchdog& = delete;
  force_deadline_watchdog(force_deadline_watchdog&&)                         = delete;
  auto operator=(force_deadline_watchdog&&) -> force_deadline_watchdog&      = delete;

  /**
   * @brief Start the deadline.
   *
   * Armed *before* the graceful drain rather than after it, so a shutdown whose very first
   * cooperative step blocks -- a `request_stop_` that calls into a handler which never returns -- is
   * still bounded. A watchdog armed after the drain would never be armed at all in exactly the case
   * it exists for.
   *
   * @param after Time from now until the process deadline; a non-positive value fires immediately.
   * @param force_terminate Action that ends the process without running destructors. Ignored when empty,
   *        which leaves the watchdog inert and reportable rather than silently pretending to bound anything.
   * @return Empty on success, or a reason this watchdog could not be armed.
   */
  auto arm(std::chrono::milliseconds after, std::function<void()> force_terminate) -> std::expected<void, std::string>;

  /** @brief Cancel the deadline. Idempotent, and safe after firing. */
  void disarm();

  /** @brief Whether a deadline is running and has not yet fired or been disarmed. @return `true` while pending. */
  [[nodiscard]] auto pending() const -> bool;

  /** @brief Whether the deadline elapsed and the terminate action ran. @return `true` once fired. */
  [[nodiscard]] auto fired() const -> bool;

  /**
   * @brief Wait, bounded, for the deadline to fire. A test seam; production arms and walks away.
   * @param bound How long to wait.
   * @return `true` if the watchdog fired within the bound.
   */
  [[nodiscard]] auto wait_for_fire(std::chrono::milliseconds bound) const -> bool;
};

/** @brief Actions a bounded shutdown needs from its embedding host. */
struct shutdown_hooks {
  /**
   * @brief Request cooperative cancellation of everything this host owns.
   *
   * This is where the durable fence moves (scenario 2661) -- but not the fence a first reading
   * expects, and the difference is worth stating on the surface a consumer reads.
   * `activity_repository::cancel` moves *neither* the lease generation nor the
   * `cancellation_generation`, so a handler that outlives the cancel still presents a fence that
   * matches and its late record is published **`admitted`**, not `documentary`; a `documentary`
   * disposition comes from a generation that genuinely moved, such as a re-leased attempt after
   * recovery. What actually stops the late handler is ADR-0046's terminal-status test: on a
   * cancelled activity a fresh `intent` or `checkpoint` is refused whatever the generations say,
   * while the terminal `evidence` of what already ran still commits and stays visible for
   * reconciliation. Reviving the run is refused one fence further on --
   * `accept_reconciled_outcome` is gated on `reconciliation_required` and on the owning run's
   * cancellation generation -- so proving what happened never changes what the run may do.
   *
   * Required; a shutdown that drains without first asking anything to stop is waiting for work that
   * has no reason to end.
   */
  std::function<void()> request_stop_;
  std::function<void()> stop_serving_; /**< Close the listener and unbind the socket. Run only on the drained path. */
  std::function<void()> terminate_;    /**< Graceful process end. Run only on the drained path. */
  /**
   * @brief End the process immediately, without running destructors.
   *
   * Handed to the watchdog and to nothing else. It must not be a graceful teardown: at the force
   * deadline a native handler is by definition still inside a live handler object, and unwinding
   * through the objects it is executing in is a use-after-free rather than a shutdown.
   */
  std::function<void()> force_terminate_;
  /** @brief Re-read the durable work being left behind. Empty reports *unknown*; see `unresolved_work`. */
  std::function<std::expected<unresolved_work, std::string>()> observe_unresolved_;
};

/** @brief How a bounded shutdown ended. */
enum class shutdown_outcome {
  drained, /**< Every lease was released within the graceful deadline and the ordered retirement ran to completion. */
  forced,  /**< The graceful deadline elapsed with work in flight. No success is claimed for anything. */
};

/**
 * @brief Render a shutdown outcome as its stable lower-case name.
 * @param outcome Outcome to name.
 * @return Stable diagnostic name.
 */
[[nodiscard]] auto shutdown_outcome_name(shutdown_outcome outcome) -> std::string_view;

/**
 * @brief What a bounded shutdown actually did, and what it could not finish.
 *
 * `outcome_` is *derived* from `drain_.outcome_` rather than set independently, so there is no
 * arrangement of this code in which a timed-out drain reports `drained`. That is the whole of
 * scenario 2673's "bounded termination does not claim success": the report cannot claim it, because
 * the claim is not a field anyone assigns.
 */
struct shutdown_report {
  shutdown_outcome outcome_{};        /**< Derived from the drain; never assigned independently. */
  bool             stop_requested_{}; /**< Whether cooperative cancellation was actually requested. */
  drain_result     drain_{};          /**< What the bounded drain observed. */
  bool             retracted_{};      /**< Whether the endpoint record was removed, so no further caller joins. */
  bool             watchdog_armed_{}; /**< Whether the independent process deadline is running. */
  unresolved_work  unresolved_{};     /**< Durable work re-observed after the drain. */
  /**
   * @brief The ordered retirement, populated **only** on the drained path.
   *
   * Empty `steps_` on a forced shutdown is the point rather than an omission: `retire_host` stops
   * serving, releases ownership and terminates, and none of those may run while a handler is still
   * executing. A forced shutdown that filled this in would be claiming a sequence it did not
   * perform.
   */
  retirement_report retirement_{};
  std::string       detail_; /**< Bounded diagnostic, `; `-joined across every failure; empty on a clean shutdown. */
};

/**
 * @brief Shut this host down under explicit limits, claiming nothing it did not achieve.
 *
 * The sequence, and why each step sits where it does:
 *
 * 1. **Arm the watchdog** for `graceful_ + force_grace_`. First, so every step below is inside the
 *    process deadline -- including step 2, which calls into caller code that may itself block.
 * 2. **Request cooperative stop.** Native handler cancellation is cooperative and a library cannot
 *    make an in-process method return; this asks, and moves the authoritative cancellation fence.
 * 3. **Drain, bounded** by `graceful_`.
 * 4. **Re-observe durable work**, closing ADR-0050's un-rechecked window by reporting rather than by
 *    reversing a decision the operator already made.
 * 5. Then the paths diverge, and the divergence is the safety property:
 *
 * On **`quiesced`**: nothing this host admitted is still running, so `retire_host` runs unchanged --
 * retract, stop serving, release ownership, terminate -- and the watchdog is disarmed. This is the
 * only path that claims success, and it claims exactly what `retirement_report` says it did.
 *
 * On **`timed_out`**: a handler is still executing, and the only correct actions are the ones that
 * touch nothing it is inside of. The record is retracted, so no further caller joins a host that is
 * about to die. Then this function **stops**:
 *
 * - `stop_serving_` is **not** run. Closing the listener destroys objects an in-flight call may
 *   still be executing inside.
 * - Ownership is **not** released, and the session is deliberately leaked so its destructor cannot
 *   release it either. ADR-0049's rule is that a released lock must never advertise a host that is
 *   still answering; on this path the socket is still bound, so releasing the claim would publish a
 *   free identity against a live process -- the `indeterminate` state that refuses to resolve
 *   itself. The kernel releases both the `flock` and the socket when the watchdog ends the process,
 *   which is the one release that cannot be misordered.
 * - `terminate_` is **not** run, because a graceful terminator unwinds the process the same way
 *   `stop_serving_` unwinds the listener. The armed watchdog owns the ending from here.
 *
 * Forced exit interrupts every run in this host. Nothing about them is recorded as succeeded,
 * failed, or cancelled by this function: each is left in the durable status it was in, so recovery
 * classifies every interrupted attempt from its own committed evidence (ADR-0046) and a surviving
 * external descendant is reconciled rather than assumed dead.
 *
 * @param gate Gate to drain.
 * @param session Session whose ownership is being given up; consumed, and released only on the drained path.
 * @param endpoint_path Record path published for this identity.
 * @param hooks Embedding-host actions.
 * @param policy Graceful and force deadlines.
 * @param watchdog Caller-owned process deadline. It must outlive this call, because on the forced
 *        path it is what ends the process *after* this function has returned.
 * @return What was done and what was left.
 */
[[nodiscard]] auto shutdown_host(admission_gate& gate, host_session session, const std::filesystem::path& endpoint_path,
                                 const shutdown_hooks& hooks, const shutdown_policy& policy, force_deadline_watchdog& watchdog)
    -> shutdown_report;

} // namespace centurion::host

// Not exported: module linkage only, so `host.cpp` and `retirement.cpp` -- both implementation
// units of this primary module -- share one UTF-8-safe truncation instead of each hand-rolling it.
// A consumer importing `centurion.host` cannot name this.
namespace centurion::host {

/**
 * @brief Truncate `text` to at most `limit` bytes without ever splitting a UTF-8 sequence.
 *
 * Backs off from `limit` only while the first *dropped* byte is a continuation byte, which is
 * exactly when the cut would land inside a multi-byte character. Any diagnostic detail that may
 * carry non-ASCII text -- a filesystem path, in particular -- must route through this rather than
 * `std::string::resize`, which cuts at a raw byte offset and can hand back invalid UTF-8.
 * @param text Candidate diagnostic text; consumed.
 * @param limit Maximum byte length of the result.
 * @return `text`, truncated to at most `limit` bytes on a UTF-8 character boundary.
 */
[[nodiscard]] auto bounded(std::string text, std::size_t limit) -> std::string;

} // namespace centurion::host
