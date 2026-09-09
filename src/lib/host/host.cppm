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
 * This module owns startup only. Idle retirement is task 6475 and drain/shutdown is task 6476;
 * `lifecycle_state` is the vocabulary they build on and gates nothing in `run_service` today.
 * @see docs/adr/0049-on-demand-shared-host-ownership.md
 * @see docs/adr/0046-effect-evidence-admission-and-outcome-identity.md
 * @see docs/library-consumption.md
 * @see host.cpp
 */
export module centurion.host;

import centurion.config;
import centurion.extension;
import centurion.store;
import std;

export namespace centurion::host {

/** @brief Grammar version of a published endpoint record; a reader refuses any other value. */
inline constexpr std::uint32_t endpoint_record_schema_version = 1U;

/** @brief Canonical wire-contract identity every party to a host must agree on. */
inline constexpr std::string_view canonical_protocol_version = "centurion.v1";

/** @brief Proposed initial idle-retirement default (`docs/library-consumption.md`); task 6475 acts on it. */
inline constexpr std::chrono::milliseconds default_idle_retirement{60'000};

/** @brief Fixed byte ceiling on a diagnostic detail, so no diagnostic can be grown by its input. */
inline constexpr std::size_t max_diagnostic_bytes = 240U;

/**
 * @brief The lifecycle a host moves through (`docs/library-consumption.md`, "On-demand lifecycle").
 *
 * Declared here so tasks 6475 and 6476 share one vocabulary. Nothing in `run_service` consults it
 * today. When one of them adds a refusal that reads this state, ADR-0048's positional rule binds:
 * the refusal must sit *after* `bundle_repository::replay_start`, or be supplied through
 * `create_run`'s `deterministic_failure` parameter, which is consulted after the replay inside the
 * same `BEGIN IMMEDIATE`. A mutable-state refusal placed ahead of the replay permanently strands a
 * caller whose start already committed.
 */
enum class lifecycle_state {
  starting,  /**< Initializing; not yet published, and no caller may join. */
  accepting, /**< Ready and published; joins and submissions are admitted. */
  draining,  /**< Retracted; owned work finishes but no new caller joins (task 6476). */
  stopped,   /**< Released; the identity is free for the next startup owner. */
};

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
  std::string  socket_target_;                                       /**< Canonical `unix:/absolute/path` target now serving. */
  std::string  catalog_digest_;                                      /**< Catalog digest observed at readiness. */
  std::int64_t idle_retirement_ms_{default_idle_retirement.count()}; /**< Idle policy the host will apply (task 6475). */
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
  std::int64_t              idle_retirement_ms_{default_idle_retirement.count()}; /**< Idle policy to publish (task 6475). */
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

} // namespace centurion::host
