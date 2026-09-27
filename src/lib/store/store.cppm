/**
 * @file
 * @brief Defines Centurion's complete typed persistence contract.
 *
 * This module exposes SQLite-backed repositories and state-machine values to workflow workers and daemon application
 * services; callers request legal transitions rather than issuing SQL or mutating durable rows directly.
 * @see centurion.activity
 * @see centurion.workflow
 */
export module centurion.store;

import etc.error;
import centurion.identity;
import std;

namespace centurion::store {

/** @brief SQLite synchronous durability applied to store connections. */
export enum class durability {
  normal, /**< Sync at critical WAL checkpoints; the local development default. */
  full,   /**< Sync every committed transaction for stronger durability. */
};

/** @brief Stable classification for store and migration failures. */
export enum class error_code {
  invalid_configuration, /**< A connection option is invalid. */
  sqlite,                /**< SQLite rejected an operation. */
  io,                    /**< A migration file or directory could not be read. */
  invalid_migration,     /**< A migration filename, pair, or script is invalid. */
  sequence_gap,          /**< Sequential migration versions contain a gap. */
  checksum_mismatch,     /**< An applied migration differs from its source file. */
  missing_migration,     /**< An applied migration is absent from the source. */
  dirty_migration,       /**< SQLx metadata records a failed partial migration. */
  closed,                /**< An operation requires an open database. */
  not_found,             /**< A requested durable record does not exist. */
  already_exists,        /**< A unique durable identity or version already exists. */
  conflict,              /**< Optimistic state or sequence expectations are stale. */
  invalid_state,         /**< A requested workflow state transition is illegal. */
  invalid_data,          /**< Durable input violates a schema invariant. */
  exhausted,             /**< A frozen run budget cannot admit the request; the run's condition, not a store fault. */
};

/** @brief Classified error returned by the durable store API. */
export using error = etc::basic_error<error_code>;

/** @brief Configuration applied whenever a durable SQLite database is opened. */
export struct options {
  std::filesystem::path     path_{"centurion.db"};           /**< Database path or `:memory:`. */
  std::chrono::milliseconds busy_timeout_{5000};             /**< Lock wait before failure. */
  durability                durability_{durability::normal}; /**< Sync policy. */
  bool                      create_{true};                   /**< Create the database when absent. */
};

export class migrator;
export class workflow_repository;
export class activity_repository;
export class run_control_repository;
export class interaction_repository;
export class console_repository;
export class model_registry_repository;
export class workspace_repository;
export class tool_registry_repository;
export class tool_call_repository;
export class agent_turn_repository;
export class rpc_request_repository;
export class rpc_audit_repository;
export class artifact_repository;
export class bundle_repository;
export class command_execution_repository;
export struct command_execution_record;
export class command_policy_repository;

/** @brief Move-only owner of one configured SQLite connection. */
export class database {
  struct impl;
  std::unique_ptr<impl> _impl;

  explicit database(std::unique_ptr<impl> implementation);
  friend class migrator;
  friend class workflow_repository;
  friend class activity_repository;
  friend class run_control_repository;
  friend class interaction_repository;
  friend class console_repository;
  friend class model_registry_repository;
  friend class workspace_repository;
  friend class tool_registry_repository;
  friend class tool_call_repository;
  friend class agent_turn_repository;
  friend class rpc_request_repository;
  friend class rpc_audit_repository;
  friend class artifact_repository;
  friend class bundle_repository;
  friend class command_execution_repository;
  friend class command_policy_repository;

public:
  /** @brief Destroy the connection, closing it when still open. */
  ~database();

  /**
   * @brief Move ownership from another database handle.
   * @param other Database whose connection is transferred.
   */
  database(database&& other) noexcept;

  /**
   * @brief Replace this connection with another database handle.
   * @param other Database whose connection is transferred.
   * @return This database after replacement.
   */
  auto operator=(database&& other) noexcept -> database&;

  /** @brief Database handles cannot be copied. */
  database(const database&) = delete;

  /** @brief Database handles cannot be copy-assigned. */
  auto operator=(const database&) -> database& = delete;

  /**
   * @brief Open and configure a SQLite connection.
   * @param configuration Path, timeout, creation, and durability settings.
   * @return Open database or a classified error.
   */
  [[nodiscard]] static auto open(options configuration) -> std::expected<database, error>;

  /**
   * @brief Report whether this handle still owns an open connection.
   * @return `true` while the connection is open.
   */
  [[nodiscard]] auto is_open() const noexcept -> bool;

  /**
   * @brief Return the configured database path.
   * @return Path owned by the connection state.
   */
  [[nodiscard]] auto path() const noexcept -> const std::filesystem::path&;

  /**
   * @brief Close the connection explicitly.
   * @return Success, or a SQLite close error.
   */
  auto close() -> std::expected<void, error>;
};

/**
 * @brief Edge-owned recipe for minting configured SQLite connections.
 *
 * The composition edge owns migration; its migration connection closes when
 * that operation returns. Daemon consumers use this factory to mint separately
 * owned writer and read-side connections against the migrated database.
 */
export class database_connection_factory {
  std::filesystem::path                           _database_path;
  std::function<std::expected<database, error>()> _open;

public:
  /**
   * @brief Construct a factory with the canonical database path and mint operation.
   * @param database_path Canonical path used by every connection the factory mints.
   * @param open Operation that opens one configured, independently owned connection.
   */
  database_connection_factory(std::filesystem::path database_path, std::function<std::expected<database, error>()> open)
      : _database_path(std::move(database_path)), _open(std::move(open)) {
  }

  /**
   * @brief Mint one independently owned configured SQLite connection.
   * @return The opened connection, or an invalid-configuration or store error.
   */
  [[nodiscard]] auto open() const -> std::expected<database, error> {
    if (!_open)
      return std::unexpected(error(error_code::invalid_configuration, "database connection factory is empty"));
    return _open();
  }

  /**
   * @brief Return the canonical path shared by every minted connection.
   * @return Immutable reference to the canonical database path.
   */
  [[nodiscard]] auto database_path() const noexcept -> const std::filesystem::path& {
    return _database_path;
  }
};

/** @brief Application state for one migration known to the runner. */
export struct migration_status {
  std::int64_t version_;     /**< Positive sequential migration version. */
  std::string  description_; /**< SQLx description with underscores as spaces. */
  bool         applied_;     /**< Whether matching metadata exists in the database. */
};

/** @brief Checked runner for paired SQLx-style SQLite migrations. */
export class migrator {
  struct impl;
  std::unique_ptr<impl> _impl;

  explicit migrator(std::unique_ptr<impl> implementation);

public:
  /** @brief Destroy the loaded migration set. */
  ~migrator();

  /**
   * @brief Move a loaded migration set.
   * @param other Migrator whose source state is transferred.
   */
  migrator(migrator&& other) noexcept;

  /**
   * @brief Replace this migration set with another.
   * @param other Migrator whose source state is transferred.
   * @return This migrator after replacement.
   */
  auto operator=(migrator&& other) noexcept -> migrator&;

  /** @brief Migrators cannot be copied. */
  migrator(const migrator&) = delete;

  /** @brief Migrators cannot be copy-assigned. */
  auto operator=(const migrator&) -> migrator& = delete;

  /**
   * @brief Load and validate paired sequential migrations from a directory.
   * @param source Directory containing `NNNN_name.up.sql` and matching down files.
   * @return Validated migrator or a classified source error.
   */
  [[nodiscard]] static auto load(std::filesystem::path source) -> std::expected<migrator, error>;

  /**
   * @brief Apply every pending up migration in ascending order.
   * @param target Open database to migrate.
   * @return Number of newly applied migrations, or a validation/execution error.
   */
  auto run(database& target) const -> std::expected<std::size_t, error>;

  /**
   * @brief Revert the latest applied migration using its paired down script.
   * @param target Open database to migrate.
   * @return Reverted version, empty when nothing is applied, or an error.
   */
  auto revert(database& target) const -> std::expected<std::optional<std::int64_t>, error>;

  /**
   * @brief Compare loaded migrations with the target's SQLx metadata.
   * @param target Open database to inspect.
   * @return Ordered migration application states, or a consistency error.
   */
  [[nodiscard]] auto status(database& target) const -> std::expected<std::vector<migration_status>, error>;

  /**
   * @brief Return the canonical migration source directory.
   * @return Directory owned by the loaded migration set.
   */
  [[nodiscard]] auto source() const noexcept -> const std::filesystem::path&;
};

/** @brief Millisecond-resolution UTC time stored by the durable repository. */
export using timestamp = std::chrono::sys_time<std::chrono::milliseconds>;

/** @brief How an immutable workflow definition entered Centurion. */
export enum class workflow_origin {
  builtin,   /**< Shipped with Centurion. */
  file,      /**< Loaded from an operator-owned file. */
  generated, /**< Proposed by a model and adopted after validation. */
  imported,  /**< Imported from another Centurion installation. */
};

/** @brief Durable lifecycle state of one workflow run. */
export enum class run_status {
  pending,          /**< Created but not yet eligible for evaluation. */
  runnable,         /**< Eligible for workflow evaluation. */
  running,          /**< Currently being evaluated. */
  waiting_activity, /**< Waiting for a durable activity result. */
  waiting_retry,    /**< Waiting for a durable retry timer. */
  waiting_user,     /**< Waiting for an operator response. */
  paused,           /**< Explicitly paused by an operator or policy. */
  suspended,        /**< Suspended after an infrastructure interruption. */
  completed,        /**< Successfully completed terminal state. */
  failed,           /**< Failed terminal state. */
  cancelled,        /**< Cancelled terminal state. */
  nondeterministic, /**< Replay disagreed with committed history. */
};

/** @brief Durable operator intent held independently from run execution status. */
export enum class run_control_intent {
  pause,  /**< Stop new admission and converge to a safe paused boundary. */
  cancel, /**< Fence owned work and converge the owned tree to cancellation. */
};

/** @brief Typed mutation accepted by the durable run-control repository. */
export enum class run_control_operation {
  pause,  /**< Record or replay pause intent. */
  resume, /**< Release a safely paused propagated set. */
  cancel, /**< Cancel and fence a complete owned subtree. */
};

/** @brief Immutable workflow definition persisted for deterministic replay. */
export struct workflow_definition {
  std::string                id_;                    /**< Definition-version identifier. */
  std::string                name_;                  /**< Human-readable workflow name. */
  std::uint64_t              version_;               /**< Monotonic version within the name. */
  std::string                source_;                /**< Exact frozen Lua source. */
  std::string                source_sha256_;         /**< Lowercase hexadecimal source digest. */
  std::string                lua_version_;           /**< Compatible Lua runtime version. */
  std::string                engine_version_;        /**< Compatible Centurion replay version. */
  std::string                capabilities_json_;     /**< Declared host capabilities as JSON. */
  std::string                default_policy_json_;   /**< Definition-owned policy defaults as JSON. */
  workflow_origin            origin_;                /**< Definition provenance. */
  std::optional<std::string> created_by_session_id_; /**< Optional authoring session identifier. */
  timestamp                  created_at_;            /**< Definition creation time. */
  /**
   * @brief Capabilities this definition is GRANTED, sorted and unique (ADR-0068).
   *
   * Distinct from `capabilities_json_`, which describes what the workflow
   * uses. Written only by bundle installation; empty, the default, grants
   * nothing, so a contract requiring any capability is refused to this
   * definition at resolution.
   */
  std::vector<std::string> capability_grants_{};
};

/**
 * @brief Whether `capability` is in the gap register's vocabulary (docs/gap-analysis.md, GAP-005).
 *
 * The fixed capabilities, plus `secret.use:<name>` with a non-empty name of
 * lowercase letters, digits, `.`, `_` and `-`. A grant outside the register
 * is refused wherever grants are written (ADR-0068).
 */
export [[nodiscard]] auto registered_capability(std::string_view capability) noexcept -> bool;

/** @brief Bounded workflow-definition metadata safe for discovery pages. */
export struct workflow_definition_summary {
  std::string     id_;             /**< Definition-version identifier. */
  std::string     name_;           /**< Human-readable workflow name. */
  std::uint64_t   version_;        /**< Monotonic version within the name. */
  std::string     source_sha256_;  /**< Lowercase hexadecimal source digest. */
  std::string     lua_version_;    /**< Compatible Lua runtime version. */
  std::string     engine_version_; /**< Compatible Centurion replay version. */
  workflow_origin origin_;         /**< Definition provenance. */
  timestamp       created_at_;     /**< Definition creation time. */
};

/** @brief Authenticated operation identity admitted with a domain mutation. */
export struct rpc_request_identity {
  std::string principal_;      /**< Stable opaque authenticated principal; never a credential secret. */
  std::string request_id_;     /**< Client idempotency identifier within the principal namespace. */
  std::string api_version_;    /**< Versioned application API package. */
  std::string service_;        /**< Fully qualified application service. */
  std::string method_;         /**< Mutating method name. */
  std::string request_sha256_; /**< Canonical semantic request SHA-256. */
};

/** @brief Stable redacted terminal failure reconstructed from the RPC ledger. */
export struct rpc_failure_outcome {
  std::string error_code_;    /**< Canonical application error code. */
  std::string error_message_; /**< Redacted client-safe message. */
};

/** @brief Admission state for a daemon mutation coordinated through the durable RPC ledger. */
export struct rpc_request_admission {
  std::int64_t                       row_id_{};       /**< Internal ledger row identifier. */
  std::optional<std::string>         replay_payload_; /**< Exact bounded response payload for a completed request. */
  std::optional<rpc_failure_outcome> replay_failure_; /**< Stable redacted failure for a failed request. */
  bool                               executed_{};     /**< Whether this call atomically executed new domain work. */
};

/** @brief Exact successful outcome produced inside one request-ledger transaction. */
export struct rpc_success_outcome {
  std::string response_type_;    /**< Stable response type discriminator. */
  std::string response_payload_; /**< Exact bounded payload retained for replay. */
};

/** @brief Non-suspending domain mutation run under the request-ledger transaction. */
export using rpc_mutation = std::function<std::expected<rpc_success_outcome, rpc_failure_outcome>()>;

/** @brief Generic durable request-ledger coordinator for daemon application services. */
export class rpc_request_repository {
  database* _database;

public:
  /** @brief Attach to an open database. @param target Database that outlives this repository. */
  explicit rpc_request_repository(database& target) noexcept;

  /**
   * @brief Atomically admit, execute, and record one domain mutation or replay its exact prior outcome.
   * @param identity Authenticated principal-scoped request identity and semantic hash.
   * @param executed_at Shared admission and terminal decision time.
   * @param mutation Non-suspending domain mutation executed inside the ledger transaction.
   * @return Exact success/failure replay or the newly executed durable outcome.
   */
  auto execute(const rpc_request_identity& identity, timestamp executed_at, const rpc_mutation& mutation)
      -> std::expected<rpc_request_admission, error>;
};

/** @brief Transport identity recorded on a redacted RPC audit entry (ADR-0032). */
export enum class rpc_audit_transport { embedded, loopback, grpc_in_process, unix, tls };

/** @brief Whether the recorded authorization decision admitted or refused the call. */
export enum class rpc_audit_authorization { allowed, denied };

/** @brief Attribution of a recorded deadline outcome. */
export enum class rpc_audit_deadline_class { none, client, server };

/** @brief Attribution of a recorded cancellation relative to the durable commit boundary. */
export enum class rpc_audit_cancellation_class { none, pre_commit, post_commit };

/** @brief Canonical terminal classification for a recorded server stream. */
export enum class rpc_audit_stream_termination {
  completed,
  cancelled,
  deadline_exceeded,
  resource_exhausted,
  transport_closed,
};

/**
 * @brief One append-only redacted RPC authorization/termination audit entry (ADR-0032).
 *
 * Every field is already redacted by the caller before it reaches the store:
 * `principal_` is a stable reference or digest and never a raw credential or
 * token, `target_id_` is a durable entity reference and never a filesystem path
 * or artifact content, and `peer_json_` is bounded redacted metadata. The store
 * persists the entry verbatim into the append-only `rpc_audit_entries` table and
 * derives no sensitive value of its own; redaction is the recorder's contract.
 */
export struct rpc_audit_entry {
  std::string                                 id_;                 /**< Caller-supplied canonical UUIDv7 identity. */
  std::optional<std::int64_t>                 rpc_request_id_;     /**< Related idempotent ledger row, when present. */
  std::string                                 principal_;          /**< Redacted principal reference; never a raw credential. */
  rpc_audit_transport                         transport_;          /**< Transport the call arrived on. */
  std::string                                 service_;            /**< Fully qualified service name. */
  std::string                                 method_;             /**< Invoked method name. */
  std::optional<std::string>                  target_kind_;        /**< Authorized resource kind, when scoped to one. */
  std::optional<std::string>                  target_id_;          /**< Redacted resource reference; never a path. */
  rpc_audit_authorization                     authorization_;      /**< Allow/deny outcome of the authorization decision. */
  std::string                                 peer_json_{"{}"};    /**< Bounded redacted peer metadata JSON object. */
  std::string                                 status_code_;        /**< Canonical lowercase terminal status token. */
  std::optional<rpc_audit_deadline_class>     deadline_class_;     /**< Deadline attribution, when a deadline governed. */
  std::optional<rpc_audit_cancellation_class> cancellation_class_; /**< Cancellation attribution, when cancelled. */
  std::optional<rpc_audit_stream_termination> stream_termination_; /**< Stream terminal classification, for stream calls. */
  timestamp                                   created_at_;         /**< Decision time. */
};

/**
 * @brief Append-only durable writer and reader for redacted RPC audit evidence (ADR-0032).
 *
 * The table is immutable and non-deletable by trigger; `record` only ever inserts
 * one already-redacted entry, and `entries` is a bounded operator/audit read that
 * returns every recorded entry in decision order. No sensitive value is ever
 * derived here — the recorder that constructs the entry owns redaction.
 */
export class rpc_audit_repository {
  database* _database;

public:
  /** @brief Attach to an open database. @param target Database that must outlive this repository. */
  explicit rpc_audit_repository(database& target) noexcept;

  /**
   * @brief Append one already-redacted audit entry to the immutable audit log.
   * @param entry Fully redacted authorization/termination evidence.
   * @return Nothing, or a classified error (including a constraint failure when a
   *         column bound — a malformed identity or a non-canonical status token — is violated).
   */
  auto record(const rpc_audit_entry& entry) -> std::expected<void, error>;

  /**
   * @brief Read every recorded audit entry in decision order for operator audit.
   * @return Entries ordered by `created_at` then `id`, or a classified error.
   */
  [[nodiscard]] auto entries() const -> std::expected<std::vector<rpc_audit_entry>, error>;
};

/** @brief Non-console bundle admission committed with the run and ledger row it authorizes. */
export struct new_bundle_admission {
  std::string bundle_id_; /**< Frozen host-installed bundle that admitted the run. */
  std::string principal_; /**< Authenticated principal the admitting request was made under. */
};

/** @brief Durable record of one workflow run admitted through a host-installed bundle. */
export struct bundle_run_admission {
  std::string  run_id_;         /**< Admitted workflow run. */
  std::string  bundle_id_;      /**< Frozen bundle that admitted the run. */
  std::string  principal_;      /**< Authenticated admitting principal. */
  std::int64_t rpc_request_id_; /**< Owning durable request-ledger row. */
  timestamp    admitted_at_;    /**< Admission commit time. */
};

/** @brief Non-suspending builder for the first event payload of an RPC-created run. */
export using started_payload_factory = std::function<std::expected<std::string, error>(const workflow_definition& definition)>;

/** @brief Input for atomically creating a run and its first history event. */
export struct new_workflow_run {
  std::string                id_;                    /**< New run identifier. */
  std::string                definition_id_;         /**< Frozen definition-version identifier. */
  std::optional<std::string> parent_run_id_;         /**< Optional owning parent run. */
  std::optional<std::string> root_run_id_;           /**< Root run, or empty to derive it from lineage. */
  std::optional<std::string> continued_from_run_id_; /**< Optional preceding history generation. */
  std::uint64_t              history_generation_{};  /**< Generation within the root lineage. */
  std::optional<std::string> parent_command_key_;    /**< Parent command that created this run. */
  std::string                input_json_;            /**< Validated workflow input as JSON. */
  std::string                policy_snapshot_json_;  /**< Immutable effective policy as JSON. */
  std::string                budget_snapshot_json_;  /**< Immutable effective budgets as JSON. */
  bool                       auto_resume_{true};     /**< Whether startup recovery may resume the run. */
  std::string                event_id_;              /**< Identifier for the initial event. */
  std::string                correlation_id_;        /**< Cross-run correlation identifier. */
  std::string                started_payload_json_;  /**< Versioned initial event payload as JSON. */
  timestamp                  created_at_;            /**< Shared run and initial-event creation time. */
};

/** @brief Current durable projection of one workflow run. */
export struct workflow_run {
  std::string                       id_;                      /**< Run identifier. */
  std::string                       definition_id_;           /**< Frozen definition-version identifier. */
  std::optional<std::string>        parent_run_id_;           /**< Optional parent run. */
  std::string                       root_run_id_;             /**< Root run in this execution tree. */
  std::optional<std::string>        continued_from_run_id_;   /**< Optional preceding history generation. */
  std::uint64_t                     history_generation_;      /**< Generation within the root lineage. */
  std::optional<std::string>        parent_command_key_;      /**< Parent command that created this run. */
  run_status                        status_;                  /**< Current durable lifecycle state. */
  std::string                       input_json_;              /**< Validated workflow input as JSON. */
  std::optional<std::string>        result_json_;             /**< Terminal success result as JSON. */
  std::optional<std::string>        error_json_;              /**< Terminal or suspension error as JSON. */
  std::string                       policy_snapshot_json_;    /**< Immutable effective policy as JSON. */
  std::string                       budget_snapshot_json_;    /**< Immutable effective budgets as JSON. */
  bool                              auto_resume_;             /**< Whether startup recovery may resume the run. */
  std::optional<run_control_intent> control_intent_;          /**< Current durable operator intent. */
  std::uint64_t                     control_generation_;      /**< Monotonic accepted-control generation. */
  std::optional<std::string>        control_origin_run_id_;   /**< Directly controlled root that propagated intent. */
  std::optional<timestamp>          control_requested_at_;    /**< Current control acceptance time. */
  std::uint64_t                     cancellation_generation_; /**< Authoritative cancellation fence. */
  std::uint64_t                     replay_count_;            /**< Completed deterministic replay evaluations. */
  std::uint64_t                     resume_count_;            /**< Completed interruption recoveries. */
  std::uint64_t                     last_event_sequence_;     /**< Latest committed history sequence. */
  std::optional<timestamp>          started_at_;              /**< First transition to running. */
  std::optional<timestamp>          suspended_at_;            /**< Most recent suspension time. */
  std::optional<timestamp>          completed_at_;            /**< Terminal transition time. */
  timestamp                         created_at_;              /**< Run creation time. */
  timestamp                         updated_at_;              /**< Latest projection update time. */
};

/** @brief Safe operational projection of a workflow run linked to an authorized console. */
export struct console_linked_run {
  std::string                id_;                  /**< Run identifier. */
  std::string                definition_id_;       /**< Frozen definition-version identifier. */
  std::optional<std::string> parent_run_id_;       /**< Optional parent run. */
  std::string                root_run_id_;         /**< Root run in this execution tree. */
  run_status                 status_;              /**< Current durable lifecycle state. */
  bool                       auto_resume_;         /**< Whether startup recovery may resume the run. */
  std::uint64_t              last_event_sequence_; /**< Latest committed history sequence. */
  std::optional<timestamp>   started_at_;          /**< First transition to running. */
  std::optional<timestamp>   completed_at_;        /**< Terminal transition time. */
  timestamp                  created_at_;          /**< Run creation time. */
  timestamp                  updated_at_;          /**< Latest projection update time. */
};

/**
 * @brief Console-lineage reachability facts for one run, independent of any supplied session identifier.
 *
 * Answers the question a run-scoped authorization check must ask when the
 * caller names no console: is this run owned by *some* console lineage, and is
 * any of those lineages the caller's? A run with `linked_` false is a bare
 * run that no console claims; a run with `linked_` true and `owned_` false is
 * another principal's run and must project as absent.
 */
export struct console_run_lineage {
  bool linked_{}; /**< The run is linked to at least one console session. */
  bool owned_{};  /**< At least one linking console session is owned by the queried principal. */
};

/** @brief One immutable event in a workflow run's ordered history. */
export struct workflow_event {
  std::string                id_;                 /**< Event identifier. */
  std::string                run_id_;             /**< Owning run identifier. */
  std::uint64_t              sequence_;           /**< Strictly increasing per-run sequence. */
  std::string                event_type_;         /**< Stable event discriminator. */
  std::optional<std::string> command_key_;        /**< Related deterministic command key. */
  std::optional<std::string> activity_id_;        /**< Related durable activity identifier. */
  std::optional<std::string> interaction_id_;     /**< Related durable interaction identifier. */
  std::optional<std::string> causation_event_id_; /**< Direct causal event identifier. */
  std::string                correlation_id_;     /**< Cross-run correlation identifier. */
  std::string                payload_json_;       /**< Versioned event payload as JSON. */
  timestamp                  created_at_;         /**< Event commit time. */
};

/** @brief Optimistic request to change a run and append its corresponding event. */
export struct run_transition {
  std::string                run_id_;             /**< Run to transition. */
  run_status                 expected_status_;    /**< State the caller observed. */
  std::uint64_t              expected_sequence_;  /**< Latest sequence the caller observed. */
  run_status                 target_status_;      /**< Requested next state. */
  std::optional<std::string> result_json_;        /**< Optional terminal success result as JSON. */
  std::optional<std::string> error_json_;         /**< Optional terminal or suspension error as JSON. */
  std::string                event_id_;           /**< New event identifier. */
  std::string                event_type_;         /**< Stable event discriminator. */
  std::optional<std::string> command_key_;        /**< Related deterministic command key. */
  std::optional<std::string> activity_id_;        /**< Related durable activity identifier. */
  std::optional<std::string> causation_event_id_; /**< Direct causal event identifier. */
  std::string                correlation_id_;     /**< Cross-run correlation identifier. */
  std::string                payload_json_;       /**< Versioned event payload as JSON. */
  bool                       record_replay_{};    /**< Increment the completed evaluation counter. */
  timestamp                  created_at_;         /**< Projection and event update time. */
};

/**
 * @brief Request to append one immutable history event without changing a run's status.
 *
 * Every other append in this repository rides a status transition, because until now every durable
 * decision *was* a status change. A journaled liveness-hold decision is not: the run keeps running,
 * and what it records is a fact about who retains the host, not about where the run has got to
 * (ADR-0054). `transition_run` cannot express it -- `transition_allowed` refuses `from == to` by
 * construction, and weakening that rule to admit a self-transition would open every state machine
 * in the store to a no-op edge for the sake of one caller.
 *
 * The append is optimistic on exactly the same terms as a transition: the caller states the status
 * and sequence it observed, and the commit fails with `conflict` when either moved. A run carrying
 * durable control intent is refused outright, so an append can never slip past a pause or a cancel
 * that a control transaction is in the middle of applying.
 */
export struct run_event_append {
  std::string   run_id_;            /**< Run whose history is appended to. */
  run_status    expected_status_;   /**< Non-terminal status the caller observed. */
  std::uint64_t expected_sequence_; /**< Latest sequence the caller observed. */
  std::string   event_id_;          /**< New event identifier. */
  std::string   event_type_;        /**< Stable event discriminator. */
  std::string   correlation_id_;    /**< Cross-run correlation identifier. */
  std::string   payload_json_;      /**< Versioned event payload as JSON. */
  timestamp     created_at_;        /**< Event commit time. */
};

/** @brief Store-owned event values supplied without suspending a control transaction. */
export struct run_control_event_values {
  std::string id_;           /**< Canonical UUIDv7 event identifier. */
  std::string payload_json_; /**< Versioned event payload as JSON. */
};

/** @brief Non-suspending factory for dynamically discovered control events. */
export using run_control_event_factory = std::function<std::expected<run_control_event_values, error>(
    std::string_view run_id, std::string_view event_type, std::optional<std::string_view> activity_id,
    std::uint64_t control_generation, std::uint64_t cancellation_generation)>;

/** @brief Authenticated request for one durable root run-control mutation. */
export struct run_control_request {
  run_control_operation     operation_;               /**< Pause, resume, or cancel. */
  std::string               console_session_id_;      /**< Selected console proving target lineage. */
  std::string               run_id_;                  /**< Directly controlled run. */
  std::uint64_t             expected_event_sequence_; /**< Optimistic root event cursor. */
  std::string               correlation_id_;          /**< Correlation identifier shared by emitted events. */
  std::string               reason_;                  /**< Bounded redacted cancellation reason. */
  timestamp                 requested_at_;            /**< Control admission time. */
  rpc_request_identity      rpc_request_;             /**< Principal-scoped idempotency identity. */
  run_control_event_factory event_factory_;           /**< Values for every event discovered in-transaction. */
};

/** @brief Request to advance pause intent to safe durable quiescence. */
export struct run_quiescence_request {
  std::string                     run_id_;                    /**< Controlled root whose propagated pause is reconciled. */
  std::string                     correlation_id_;            /**< Correlation identifier shared by paused events. */
  timestamp                       quiesced_at_;               /**< Safe-point commit time. */
  std::unordered_set<std::string> evaluator_drained_run_ids_; /**< Runs positively observed without a live evaluator. */
  run_control_event_factory       event_factory_;             /**< Values for each newly paused event. */
};

/** @brief Stable first-delivery or replayed control outcome. */
export struct run_control_result {
  workflow_run                      run_;                     /**< Root projection at original decision time. */
  std::optional<run_control_intent> intent_;                  /**< Durable intent after the operation. */
  std::uint64_t                     control_generation_;      /**< Root control generation. */
  std::uint64_t                     cancellation_generation_; /**< Root cancellation fence. */
  bool                              replayed_;                /**< Whether the request ledger supplied this result. */
  bool                              achieved_state_;          /**< Whether no new domain event was required. */
  bool                              quiesced_;                /**< Whether the root is safely paused or terminal. */
};

/** @brief Durable run plus its independent control lineage for recovery scans. */
export struct controlled_run {
  workflow_run run_;   /**< Current controlled projection. */
  std::size_t  depth_; /**< Owned-tree depth from its root. */
};

/** @brief Frozen durable interaction kind. */
export enum class interaction_type {
  question, /**< Bounded non-empty free-form string answer. */
  approval, /**< Exact `approve` or `reject` answer. */
  choice,   /**< Exact member of the frozen option array. */
};

/** @brief Durable interaction lifecycle state. */
export enum class interaction_status {
  pending,   /**< Waiting for answer, expiry, or cancellation. */
  answered,  /**< One immutable response was committed. */
  expired,   /**< The absolute deadline won terminal ordering. */
  cancelled, /**< Owning run cancellation won terminal ordering. */
};

/** @brief Complete normalized durable interaction used for deterministic replay. */
export struct interaction {
  std::string                  id_;                       /**< Canonical interaction identifier. */
  std::string                  run_id_;                   /**< Owning workflow run. */
  std::string                  command_key_;              /**< Stable command identity within the run. */
  std::optional<std::string>   activity_id_;              /**< Optional requesting activity. */
  std::optional<std::string>   session_id_;               /**< Optional requesting agent session. */
  std::uint64_t                interaction_version_;      /**< Frozen specification version. */
  interaction_type             type_;                     /**< Question, approval, or choice. */
  interaction_status           status_;                   /**< Current terminal or pending state. */
  std::string                  prompt_;                   /**< Bounded operator-facing prompt. */
  std::optional<std::string>   options_json_;             /**< Frozen canonical choice array. */
  std::string                  spec_json_;                /**< Frozen canonical specification. */
  std::string                  spec_sha256_;              /**< Specification digest. */
  std::optional<std::string>   response_json_;            /**< Immutable canonical answered string. */
  std::optional<std::string>   response_sha256_;          /**< Answer digest. */
  std::uint64_t                requested_event_sequence_; /**< Owning requested-event sequence. */
  std::optional<std::uint64_t> terminal_event_sequence_;  /**< Owning terminal-event sequence. */
  timestamp                    requested_at_;             /**< Creation time. */
  std::optional<timestamp>     resolved_at_;              /**< Terminal decision time. */
  std::optional<timestamp>     expires_at_;               /**< Frozen absolute expiry deadline. */
};

/** @brief Redacted interaction projection safe for an authorized operator page. */
export struct interaction_summary {
  std::string                  id_;                       /**< Interaction identifier. */
  std::string                  run_id_;                   /**< Owning workflow run. */
  std::uint64_t                interaction_version_;      /**< Frozen public contract version. */
  interaction_type             type_;                     /**< Question, approval, or choice. */
  interaction_status           status_;                   /**< Current lifecycle state. */
  std::string                  prompt_;                   /**< Operator-facing prompt. */
  std::optional<std::string>   options_json_;             /**< Choice array only when applicable. */
  std::optional<std::string>   response_json_;            /**< Answer only for an answered authorized row. */
  std::uint64_t                requested_event_sequence_; /**< Owning requested-event sequence. */
  std::optional<std::uint64_t> terminal_event_sequence_;  /**< Owning terminal-event sequence. */
  timestamp                    requested_at_;             /**< Request ordering time. */
  std::optional<timestamp>     resolved_at_;              /**< Terminal decision time. */
  std::optional<timestamp>     expires_at_;               /**< Frozen absolute deadline. */
};

/** @brief Stable interaction page boundary. */
export struct interaction_cursor {
  timestamp   requested_at_; /**< Last returned ordering timestamp. */
  std::string id_;           /**< Last returned interaction identity. */
};

/** @brief Input for one deterministic interaction command admission. */
export struct interaction_admission {
  interaction   value_;                       /**< Frozen normalized pending interaction. */
  std::uint64_t expected_event_sequence_;     /**< Evaluator-observed run cursor. */
  std::uint64_t expected_control_generation_; /**< Evaluator-observed control generation. */
  std::string   event_id_;                    /**< Requested-event UUIDv7. */
  std::string   correlation_id_;              /**< Cross-run correlation identity. */
};

/** @brief Result of first interaction admission or deterministic replay. */
export struct interaction_admission_result {
  interaction value_;    /**< Original normalized interaction. */
  bool        replayed_; /**< Whether an existing command row supplied the result. */
};

/** @brief Authorized stable-page query for interactions linked to one console. */
export struct interaction_page_request {
  std::string                       principal_;          /**< Authenticated console principal. */
  std::string                       console_session_id_; /**< Selected console lineage authority. */
  interaction_status                status_;             /**< Exact normalized status filter. */
  std::optional<interaction_cursor> after_;              /**< Optional verified boundary. */
  std::size_t                       limit_;              /**< Requested row count from one through 101. */
};

/** @brief Atomic authenticated answer and run-release request. */
export struct interaction_answer_request {
  std::string                  console_session_id_;    /**< Selected console proving target lineage. */
  std::string                  interaction_id_;        /**< Target interaction. */
  std::string                  response_json_;         /**< Canonical JSON string answer. */
  std::string                  response_sha256_;       /**< Lowercase answer digest. */
  std::optional<std::uint64_t> expected_run_sequence_; /**< Optional optimistic run cursor. */
  std::string                  event_id_;              /**< Answered-event UUIDv7. */
  std::string                  correlation_id_;        /**< Cross-boundary correlation identity. */
  timestamp                    answered_at_;           /**< Durable resolution time. */
  rpc_request_identity         rpc_request_;           /**< Principal-scoped idempotency identity. */
};

/** @brief Stable answer, achieved-state, or request-ledger replay outcome. */
export struct interaction_answer_result {
  interaction   value_;              /**< Immutable answered interaction. */
  std::uint64_t run_event_sequence_; /**< Owning run cursor at decision time. */
  bool          replayed_;           /**< Whether the request ledger supplied the outcome. */
  bool          achieved_state_;     /**< Whether an identical answer was already committed. */
  bool          released_;           /**< Whether this transaction made the run runnable. */
};

/** @brief Non-suspending event-identity source for expiry convergence. */
export using interaction_event_factory =
    std::function<std::expected<std::string, error>(const interaction& value, std::string_view event_type)>;

/**
 * @brief Post-commit callback invoked after a successful event append.
 *
 * Called synchronously on the committing thread immediately after a
 * transaction that appended run events commits successfully.  Must be
 * non-blocking and must never re-enter the store.
 *
 * @note @p run_id is valid only for the duration of the call.
 */
export using event_hook = std::function<void(std::string_view run_id, std::uint64_t sequence)>;

/** @brief Observation hook invoked whenever a workflow definition lookup is performed. */
export using definition_lookup_hook = std::function<void()>;

/** @brief Atomic run-control, safe-point, propagation, and replay operations. */
export class run_control_repository {
  database*          _database;
  mutable std::mutex _hook_mutex;
  event_hook         _hook;

public:
  /**
   * @brief Attach run-control operations to an open database.
   * @param target Database that must outlive this repository.
   * @param hook Optional post-commit event notification hook.
   */
  explicit run_control_repository(database& target, event_hook hook = {}) noexcept;

  /** @brief Verify that the migrated run-control schema is executable with bounded work. @return Success or a schema error. */
  [[nodiscard]] auto probe() const -> std::expected<void, error>;

  /**
   * @brief Admit or replay one authorized pause, resume, or cancellation transaction.
   * @param request Complete authenticated control request and event factory.
   * @return Stable original/achieved result or classified failure.
   */
  auto control(const run_control_request& request) -> std::expected<run_control_result, error>;

  /**
   * @brief Pause every currently safe member of one propagated pause set bottom-up.
   * @param request Controlled root, commit time, and event factory.
   * @return Number of newly quiesced runs or a classified failure.
   */
  auto quiesce(const run_quiescence_request& request) -> std::expected<std::size_t, error>;

  /**
   * @brief Read all durable control intents in stable tree order for startup recovery.
   * @return Controlled runs ordered by root, depth, and identifier.
   */
  [[nodiscard]] auto controlled_runs() const -> std::expected<std::vector<controlled_run>, error>;

  /** @brief Detach the post-commit event hook. */
  auto clear_event_hook() noexcept -> void;
};

/** @brief Atomic durable interaction admission, query, answer, expiry, and recovery operations. */
export class interaction_repository {
  database*          _database;
  mutable std::mutex _hook_mutex;
  event_hook         _hook;

public:
  /**
   * @brief Attach interaction operations to an open database.
   * @param target Database that must outlive this repository.
   * @param hook Optional post-commit event notification hook.
   */
  explicit interaction_repository(database& target, event_hook hook = {}) noexcept;

  /**
   * @brief Admit or deterministically replay one frozen interaction command.
   * @param request Normalized command, optimistic run state, and event identity.
   * @return Original interaction and replay disposition, or a classified failure.
   */
  auto admit(const interaction_admission& request) -> std::expected<interaction_admission_result, error>;

  /**
   * @brief Read one complete interaction by durable identity for trusted replay.
   * @param id Interaction identifier.
   * @return Matching normalized row, empty when absent, or a classified error.
   */
  [[nodiscard]] auto get(std::string_view id) const -> std::expected<std::optional<interaction>, error>;

  /**
   * @brief Read a bounded safe page through selected-console run lineage.
   * @param request Principal, selected console, exact status, boundary, and bound.
   * @return Ordered redacted summaries, an authorized empty page, or a classified error.
   */
  [[nodiscard]] auto page(const interaction_page_request& request) const
      -> std::expected<std::vector<interaction_summary>, error>;

  /**
   * @brief Commit or replay one answer with its event, run release, and ledger outcome.
   * @param request Authenticated answer and optimistic run cursor.
   * @return Stable original, achieved-state, or ledger-replayed answer result.
   */
  auto answer(const interaction_answer_request& request) -> std::expected<interaction_answer_result, error>;

  /**
   * @brief Expire a bounded due prefix through one transaction per interaction.
   * @param now Injected UTC deadline boundary and resolution time.
   * @param limit Maximum due rows to converge, from one through 100.
   * @param event_factory Non-suspending UUIDv7 source for terminal events.
   * @return Newly expired rows in deadline and identity order.
   */
  auto expire_due(timestamp now, std::size_t limit, interaction_event_factory event_factory)
      -> std::expected<std::vector<interaction>, error>;

  /**
   * @brief Read and validate a bounded pending prefix for startup recovery.
   * @param limit Maximum rows to inspect, from one through 100.
   * @return Stable pending interactions or a projection/lineage failure.
   */
  [[nodiscard]] auto pending_for_recovery(std::size_t limit) const -> std::expected<std::vector<interaction>, error>;

  /** @brief Detach the post-commit event hook. */
  auto clear_event_hook() noexcept -> void;
};

/** @brief Typed access to workflow definitions, run projections, and history. */
export class workflow_repository {
  database*              _database;
  mutable std::mutex     _hook_mutex;
  event_hook             _hook;
  definition_lookup_hook _definition_lookup_hook;

public:
  /**
   * @brief Attach a repository to an open database handle.
   * @param target Database that must outlive this repository.
   * @param hook   Optional post-commit callback; invoked after each successful event append.
   * @param definition_hook Optional observation callback invoked for each definition lookup.
   */
  explicit workflow_repository(database& target, event_hook hook = {}, definition_lookup_hook definition_hook = {}) noexcept;

  /**
   * @brief One page of a run's supervised launches, oldest first (decision 1157).
   *
   * Delegates to `command_execution_repository::list_for_run` on this
   * repository's connection, so a service holding a workflow repository can
   * inspect a run without a second handle.
   */
  [[nodiscard]] auto executions(std::string_view run_id, std::optional<std::string_view> after_id, std::size_t limit) const
      -> std::expected<std::vector<command_execution_record>, error>;

  /**
   * @brief Persist one immutable workflow definition.
   * @param definition Complete frozen definition record.
   * @return Success or a classified uniqueness, validation, or SQLite error.
   */
  auto insert_definition(const workflow_definition& definition) -> std::expected<void, error>;

  /**
   * @brief Look up a workflow definition by identifier.
   * @param id Definition-version identifier.
   * @return Matching record, empty when absent, or a classified store error.
   */
  [[nodiscard]] auto definition(std::string_view id) const -> std::expected<std::optional<workflow_definition>, error>;

  /**
   * @brief Read a bounded stable page of workflow-definition summaries.
   * @param after_id Optional exclusive cursor identifying the prior page's final definition.
   * @param limit Maximum rows, from one through 101.
   * @return Summaries ordered by name, version, and identifier, or a classified error.
   *
   * The query deliberately excludes source, policy, capability, and authoring-session
   * columns so discovery cannot allocate or expose definition bodies.
   */
  [[nodiscard]] auto definitions_page(std::optional<std::string_view> after_id, std::size_t limit) const
      -> std::expected<std::vector<workflow_definition_summary>, error>;

  /**
   * @brief Atomically create a pending run and its `workflow.started` event.
   * @param request Frozen run input and initial event metadata.
   * @param rpc_request Optional authenticated RPC identity whose replay decision
   *                    and terminal outcome share this transaction.
   * @param payload_factory Optional non-suspending payload builder invoked after
   *                        definition validation while the transaction is held.
   * @param deterministic_failure Optional canonical validation failure to commit
   *                              instead of creating domain rows.
   * @param bundle_admission Optional non-console bundle admission committed in the
   *                         same transaction as the run and its ledger row; it
   *                         requires an authenticated request identity.
   * @return Created projection or a classified store error.
   */
  auto create_run(const new_workflow_run& request, std::optional<rpc_request_identity> rpc_request = std::nullopt,
                  started_payload_factory             payload_factory       = {},
                  std::optional<rpc_failure_outcome>  deterministic_failure = std::nullopt,
                  std::optional<new_bundle_admission> bundle_admission      = std::nullopt) -> std::expected<workflow_run, error>;

  /**
   * @brief Atomically transition a run and append the corresponding event.
   * @param request Optimistic state, sequence, projection, and event values.
   * @return Updated projection or a conflict, invalid-state, or store error.
   */
  auto transition_run(const run_transition& request) -> std::expected<workflow_run, error>;

  /**
   * @brief Atomically append one history event to a running run, leaving its status unchanged.
   * @param request Optimistic status/sequence and the event values to commit.
   * @return Updated projection, or a conflict, invalid-state, or store error.
   */
  auto append_run_event(const run_event_append& request) -> std::expected<workflow_run, error>;

  /**
   * @brief Look up the current projection of a workflow run.
   * @param id Run identifier.
   * @return Matching projection, empty when absent, or a classified store error.
   */
  [[nodiscard]] auto run(std::string_view id) const -> std::expected<std::optional<workflow_run>, error>;

  /**
   * @brief List every non-terminal workflow projection for startup recovery.
   * @return Runs ordered by creation time and identifier, or a store error.
   */
  [[nodiscard]] auto non_terminal_runs() const -> std::expected<std::vector<workflow_run>, error>;

  /**
   * @brief List runnable workflow projections for deterministic worker admission.
   * @return Runnable runs ordered by creation time and identifier, or a store error.
   */
  [[nodiscard]] auto runnable_runs() const -> std::expected<std::vector<workflow_run>, error>;

  /**
   * @brief Read committed run events after an exclusive sequence cursor.
   * @param run_id Owning run identifier.
   * @param after_sequence Exclusive lower sequence bound.
   * @return Ordered matching events or a classified store error.
   */
  [[nodiscard]] auto events(std::string_view run_id, std::uint64_t after_sequence = 0) const
      -> std::expected<std::vector<workflow_event>, error>;

  /**
   * @brief Detach the post-commit event hook.
   *
   * Prevents new invocations from starting: after this call returns, threads
   * that do not already hold a snapshot of the hook will not begin invoking it.
   * However, this call does NOT wait for in-flight invocations to complete.
   * Any thread that snapshotted the hook before clear_event_hook was called may
   * still invoke it after this returns.
   *
   * Thread-safe with respect to concurrent write operations: a per-repository
   * mutex serialises the snapshot copy in each commit path against this detach
   * call, so this is safe to call while commits are in flight on other threads.
   * Intended for use during shutdown before quiescing the notifier.
   */
  auto clear_event_hook() noexcept -> void;
};

/**
 * @brief Frozen identity and admission policy of one host-installed workflow bundle.
 *
 * The whole tuple is what a host installs and what a start is admitted against.
 * `authorized_principals_` is canonicalized (sorted, de-duplicated) by the
 * repository before it is frozen, so two hosts declaring the same set in a
 * different order install the same bundle rather than colliding.
 */
export struct workflow_bundle_identity {
  std::string              name_;                  /**< Host-chosen bundle name. */
  std::uint64_t            version_{};             /**< Monotonic version within the name; greater than zero. */
  std::string              input_contract_json_;   /**< Canonical bounded declared input contract as a JSON object. */
  std::string              input_contract_sha256_; /**< Lowercase hexadecimal digest of `input_contract_json_`. */
  std::vector<std::string> authorized_principals_; /**< Exactly the principals allowed to start this bundle. */

  /** @brief Compare two frozen identities field by field. @param other Identity to compare against. @return True when every frozen field is equal. */
  [[nodiscard]] auto operator==(const workflow_bundle_identity& other) const -> bool = default;
};

/** @brief One immutable installed bundle row. */
export struct workflow_bundle {
  std::string              id_;             /**< Stable bundle identity. */
  workflow_bundle_identity identity_;       /**< Frozen name, version, input contract, and authorized principals. */
  std::string              qualified_name_; /**< Canonical `name@version` selector. */
  std::string              definition_id_;  /**< Frozen workflow definition this bundle starts. */
  timestamp                installed_at_;   /**< First installation time. */
};

/** @brief Host request to install one bundle together with the definition it starts. */
export struct install_workflow_bundle_request {
  std::string              id_;           /**< Proposed bundle identity, used only when the bundle is new. */
  workflow_bundle_identity identity_;     /**< Frozen bundle identity and admission policy. */
  workflow_definition      definition_;   /**< Immutable definition installed with the bundle. */
  timestamp                installed_at_; /**< Installation time recorded for a new bundle. */
};

/** @brief Outcome of one bundle installation. */
export struct installed_workflow_bundle {
  workflow_bundle bundle_;        /**< The durable bundle row, newly written or already present. */
  bool            reinstalled_{}; /**< True when an identical bundle already existed. */
};

/**
 * @brief Mutable admission lifecycle state of one installed bundle version.
 *
 * The immutable row says what a bundle *is*; this says whether the host still
 * offers it. The two are separate because a bundle row can never be rewritten,
 * so retirement and selection are state alongside it rather than columns on it.
 */
export enum class bundle_admission_state : std::uint8_t {
  installed, /**< Startable by name and version, but not the name's current selection. */
  published, /**< The single version a start selects when it names no version. */
  retired,   /**< Admits no new run under any selector; existing runs are unaffected. */
};

/** @brief One installed bundle joined to its mutable admission lifecycle state. */
export struct bundle_catalog_entry {
  workflow_bundle        bundle_;  /**< The immutable installed row. */
  bundle_admission_state state_{}; /**< Whether the host still offers it, and whether it is the name's selection. */
};

/**
 * @brief Typed access to immutable host-installed bundles and their non-console run admissions.
 *
 * Installation is a host-process capability: nothing on the service plane writes
 * these rows. Selection is by `name` and `version`, which must resolve to exactly
 * one row, so reinstalling a changed bundle under an installed name and version
 * is a refused redefinition rather than a second ambiguous row.
 *
 * The lifecycle operations — `publish`, `retire`, and `uninstall` — are host-process
 * capabilities for the same reason (ADR-0048). They write the mutable
 * `workflow_bundle_lifecycle` state that decides what still admits new runs and
 * which version a name selects; they never rewrite an installed row, an
 * admission, or a run.
 */
export class bundle_repository {
  database* _database;

public:
  /** @brief Attach the repository to an open database. @param target Database that must outlive this repository. */
  explicit bundle_repository(database& target) noexcept;

  /**
   * @brief Install one bundle and its definition atomically, idempotently on the whole frozen tuple.
   * @param request Proposed bundle identity, definition, and installation time.
   * @return The installed or already-present bundle, or a classified store error.
   *
   * An identical reinstallation returns the existing row with `reinstalled_` set
   * and writes nothing. A bundle whose name and version are installed but whose
   * frozen tuple or definition differs is refused with `error_code::conflict`;
   * changing anything about an installed bundle requires a new version.
   */
  auto install(const install_workflow_bundle_request& request) -> std::expected<installed_workflow_bundle, error>;

  /**
   * @brief Resolve one installed bundle by its selector.
   * @param name Bundle name.
   * @param version Bundle version.
   * @return The matching bundle, empty when absent, or a classified store error.
   */
  [[nodiscard]] auto find(std::string_view name, std::uint64_t version) const
      -> std::expected<std::optional<workflow_bundle>, error>;

  /**
   * @brief Resolve one installed bundle by its durable identity.
   * @param id Bundle identifier.
   * @return The matching bundle, empty when absent, or a classified store error.
   */
  [[nodiscard]] auto find_by_id(std::string_view id) const -> std::expected<std::optional<workflow_bundle>, error>;

  /**
   * @brief Read a bounded stable page of the bundles one principal may start.
   * @param principal Authenticated caller principal.
   * @param after_id Optional exclusive cursor identifying the prior page's final bundle.
   * @param limit Maximum rows, from one through 101.
   * @return Bundles ordered by name, version, and identifier, or a classified store error.
   *
   * A bundle the principal is not authorized for is absent from the page, so
   * enumeration never discloses a bundle the caller could not start anyway. A
   * retired version is absent for the same reason: the catalog is what the host
   * still offers, and a version that admits no new run is not on offer. Its row
   * and every run it admitted stay readable through the other accessors.
   */
  [[nodiscard]] auto authorized_bundles(std::string_view principal, std::optional<std::string_view> after_id,
                                        std::size_t limit) const -> std::expected<std::vector<bundle_catalog_entry>, error>;

  /**
   * @brief Read the mutable admission lifecycle state of one installed bundle.
   * @param id Bundle identifier.
   * @return The state, empty when no lifecycle row exists, or a classified store error.
   *
   * An empty result is a host defect rather than a permission answer: every
   * installed bundle gets a lifecycle row in its installing transaction, and the
   * schema refuses an admission for a bundle without one.
   */
  [[nodiscard]] auto admission_state(std::string_view id) const -> std::expected<std::optional<bundle_admission_state>, error>;

  /**
   * @brief Resolve the version of one bundle name that a start selecting no version gets.
   * @param name Bundle name.
   * @return The published bundle, empty when the name publishes nothing, or a classified store error.
   *
   * A name with no published version resolves to nothing rather than to its
   * greatest or most recent version: an unselected implementation is explicitly
   * unavailable, never substituted.
   */
  [[nodiscard]] auto published(std::string_view name) const -> std::expected<std::optional<workflow_bundle>, error>;

  /**
   * @brief Atomically make one installed version the name's selection for new starts.
   * @param name Bundle name.
   * @param version Bundle version to publish.
   * @param selected_at Decision time recorded on every row the publication touches.
   * @return The published bundle, or a classified store error.
   *
   * Publication is a host-process capability, exactly as installation is: no RPC
   * reaches it. Demotion of the previous selection and promotion of the new one
   * commit in one transaction guarded by a partial unique index, so a name never
   * has two published versions and never briefly has none. Publishing the
   * already-published version is idempotent. A version that is absent or retired
   * is refused and the previous selection is left exactly as it was, so an
   * invalid publication never empties a working catalog.
   */
  auto publish(std::string_view name, std::uint64_t version, timestamp selected_at) -> std::expected<workflow_bundle, error>;

  /**
   * @brief Stop one installed version from admitting new runs, permanently.
   * @param name Bundle name.
   * @param version Bundle version to retire.
   * @param retired_at Decision time.
   * @return The retired bundle, or a classified store error.
   *
   * Retirement withdraws admission and nothing else. The immutable bundle row,
   * its definition, and every `bundle_run_admissions` row referencing it are
   * retained, so a run admitted before retirement keeps its frozen source and
   * contract and stays readable by the principal that started it. Retiring the
   * published version leaves the name publishing nothing. Retirement is terminal
   * at the schema, and retiring an already-retired version is idempotent.
   */
  auto retire(std::string_view name, std::uint64_t version, timestamp retired_at) -> std::expected<workflow_bundle, error>;

  /**
   * @brief Retire every installed version of one bundle name in a single transaction.
   * @param name Bundle name.
   * @param retired_at Decision time.
   * @return The number of versions this call retired, or a classified store error.
   *
   * This is uninstall: the host stops offering the workflow and stops admitting
   * new runs of it, while every durable trace of what already ran is preserved.
   * Nothing is deleted and no retention sweep is triggered. A name with no
   * installed versions retires nothing and succeeds, because an empty catalog is
   * a valid catalog.
   */
  auto uninstall(std::string_view name, timestamp retired_at) -> std::expected<std::size_t, error>;

  /**
   * @brief Commit or replay one deterministic bundle-admission refusal through the request ledger.
   * @param rpc_request Authenticated operation identity.
   * @param failure Stable redacted refusal.
   * @param completed_at Decision time.
   * @return The durable refusal as an error, so a retry of the same identity replays it verbatim.
   *
   * Every deterministic refusal of a well-formed identified start commits here —
   * an unknown bundle, an unauthorized principal, and an input the bundle does
   * not accept alike — so a lost acknowledgement replays the same answer and a
   * changed input under that identity conflicts instead of being re-decided.
   */
  auto fail_request(const rpc_request_identity& rpc_request, const rpc_failure_outcome& failure, timestamp completed_at)
      -> std::expected<void, error>;

  /**
   * @brief Read the run that one already-committed start admitted under this identity.
   * @param rpc_request Authenticated operation identity.
   * @return The admitted run identifier, empty when the identity has committed no success, or a classified store error.
   *
   * A committed admission is never re-decided. This read runs ahead of every
   * refusal predicate that is a function of mutable host state, so a caller that
   * lost its acknowledgement recovers its run identifier even after the version
   * that admitted it was withdrawn: withdrawal narrows which starts a host
   * admits and never reopens one it already admitted. An identity recorded
   * against a different operation or a different semantic hash conflicts here
   * exactly as it would at admission. A committed refusal reports empty, so the
   * refusal path replays it verbatim rather than reclassifying it here, and so
   * does an identity malformed enough that it could never have been admitted.
   */
  [[nodiscard]] auto replay_start(const rpc_request_identity& rpc_request) const
      -> std::expected<std::optional<std::string>, error>;

  /**
   * @brief Read the bundle admission that authorized one run, when it has one.
   * @param run_id Workflow run identifier.
   * @return The admission, empty when the run was not bundle-admitted, or a classified store error.
   */
  [[nodiscard]] auto admission(std::string_view run_id) const -> std::expected<std::optional<bundle_run_admission>, error>;
};

/** @brief Authority that owns registration visibility for a workspace root. */
export enum class workspace_registration_mode { host_native, installed_stack };

/** @brief Process-visible workspace mount mode, independent of model capability. */
export enum class workspace_mount_mode { read_only, read_write };

/** @brief Durable registered-root lifecycle. */
export enum class workspace_status { registering, active, unavailable, disabling, disabled };

/** @brief Safe and sensitive durable state for one registered workspace root. */
export struct workspace {
  std::string                 id_;                    /**< Stable workspace identity. */
  std::string                 workspace_key_;         /**< Stable server-side selector. */
  std::optional<std::string>  display_name_;          /**< Optional operator-facing name. */
  std::string                 canonical_host_path_;   /**< Sensitive operator-approved host root. */
  std::string                 canonical_daemon_path_; /**< Sensitive daemon-visible root. */
  workspace_mount_mode        mount_mode_;            /**< Process visibility only. */
  workspace_registration_mode registration_mode_;     /**< Registration authority. */
  std::uint64_t               revision_;              /**< Monotonic selection fence. */
  workspace_status            status_;                /**< Durable lifecycle. */
  timestamp                   created_at_;            /**< Creation time. */
  timestamp                   updated_at_;            /**< Last lifecycle change. */
  std::optional<timestamp>    released_at_;           /**< Final disable time. */
};

/** @brief Owner authorization for one registered workspace. */
export struct workspace_grant {
  std::string              id_;           /**< Stable grant identity. */
  std::string              workspace_id_; /**< Authorized workspace. */
  std::string              principal_;    /**< Authenticated owner principal. */
  std::uint64_t            revision_;     /**< Monotonic authorization fence. */
  bool                     active_;       /**< Whether selection may use the grant. */
  timestamp                created_at_;   /**< Creation time. */
  std::optional<timestamp> expires_at_;   /**< Optional expiry. */
  std::optional<timestamp> revoked_at_;   /**< Revocation time. */
};

/** @brief Input for atomically creating one registered root and owner grant. */
export struct workspace_registration {
  std::string                 id_;                    /**< Fresh or replayed workspace identity. */
  std::string                 grant_id_;              /**< Fresh or replayed owner-grant identity. */
  std::string                 workspace_key_;         /**< Stable server-side selector. */
  std::optional<std::string>  display_name_;          /**< Optional operator-facing name. */
  std::string                 canonical_host_path_;   /**< Canonical host root. */
  std::string                 canonical_daemon_path_; /**< Canonical daemon-visible root. */
  workspace_mount_mode        mount_mode_;            /**< Exact process mount mode. */
  workspace_registration_mode registration_mode_;     /**< Host-native or installed-stack authority. */
  std::string                 owner_principal_;       /**< Authenticated owner. */
  timestamp                   created_at_;            /**< Shared creation time. */
};

/** @brief Registered root plus its exact owner authorization. */
export struct registered_workspace {
  workspace       workspace_; /**< Registered root. */
  workspace_grant grant_;     /**< Owner read grant. */
};

/** @brief One current or released explicit console workspace selection. */
export struct console_workspace_selection {
  std::string              console_session_id_; /**< Authorized console. */
  std::string              workspace_id_;       /**< Explicit selected root. */
  std::uint64_t            workspace_revision_; /**< Frozen root revision. */
  std::string              workspace_grant_id_; /**< Frozen owner grant. */
  std::uint64_t            grant_revision_;     /**< Frozen grant revision. */
  timestamp                selected_at_;        /**< Initial selection time. */
  timestamp                updated_at_;         /**< Last selection change. */
  std::optional<timestamp> released_at_;        /**< Release time, when not active. */
};

/** @brief Typed transactional access to registered roots and console selection. */
export class workspace_repository {
  database* _database;

public:
  /** @brief Attach to an open database. @param target Database that outlives this repository. */
  explicit workspace_repository(database& target) noexcept;

  /**
   * @brief Probe that the workspace registry schema this repository queries is present and current.
   *
   * Compiles a `LIMIT 0` projection over `workspaces` and `workspace_grants`
   * against the live schema. A database migrated below `0011` — or one whose
   * registry columns have drifted — fails at prepare time, so a capability
   * advertiser can refuse to advertise the registry instead of admitting calls
   * that would fail later at their first statement. The probe reads no row, so
   * it costs one prepare and never contends with a writer.
   * @return Success when the registry schema is queryable, otherwise a classified store error.
   */
  [[nodiscard]] auto probe_registry() const -> std::expected<void, error>;

  /**
   * @brief Probe that the console workspace-selection schema is present and current.
   *
   * The selection surface is a distinct executable layer from the registry — it
   * lives in its own table with its own authority triggers — so it carries its
   * own probe rather than being inferred from @ref probe_registry.
   * @return Success when the selection schema is queryable, otherwise a classified store error.
   */
  [[nodiscard]] auto probe_selection() const -> std::expected<void, error>;

  /** @brief Create or exactly replay one root and owner grant. @param request Canonical registration values. @return Registered root and grant, or a conflict/error. */
  auto register_root(const workspace_registration& request) -> std::expected<registered_workspace, error>;

  /** @brief Read one workspace only when the principal owns its grant. @param principal Authenticated principal. @param id Workspace identity. @return Authorized workspace, empty when absent or unauthorized. */
  [[nodiscard]] auto get(std::string_view principal, std::string_view id) const -> std::expected<std::optional<workspace>, error>;

  /** @brief List a bounded authorized workspace page. @param principal Authenticated principal. @param offset Stable row offset. @param limit Row limit from one through 101. @return Workspaces ordered by update time and identity. */
  [[nodiscard]] auto list(std::string_view principal, std::size_t offset, std::size_t limit) const
      -> std::expected<std::vector<workspace>, error>;

  /** @brief Select one exact active revision for an owned idle console. @param principal Authenticated owner. @param console_session_id Console identity. @param workspace_id Workspace identity. @param expected_revision Required root revision. @param selected_at Mutation time. @return Created, changed, or exactly replayed selection. */
  auto select(std::string_view principal, std::string_view console_session_id, std::string_view workspace_id,
              std::uint64_t expected_revision, timestamp selected_at) -> std::expected<console_workspace_selection, error>;

  /** @brief Release an owned console selection while no turn is active. @param principal Authenticated owner. @param console_session_id Console identity. @param released_at Mutation time. @return Released selection, empty when absent or unauthorized. */
  auto release_selection(std::string_view principal, std::string_view console_session_id, timestamp released_at)
      -> std::expected<std::optional<console_workspace_selection>, error>;

  /** @brief Advance an owned workspace through one legal lifecycle transition. @param principal Authenticated owner. @param id Workspace identity. @param expected_revision Required current revision. @param target Target lifecycle. @param changed_at Mutation time. @return Updated root; removal fencing rejects active selections. */
  auto transition(std::string_view principal, std::string_view id, std::uint64_t expected_revision, workspace_status target,
                  timestamp changed_at) -> std::expected<workspace, error>;
};

/** @brief Closed effect classification for the first compiled tool registry. */
export enum class tool_effect_class { idempotent_read };

/** @brief Frozen version-1 ceilings for one workspace read tool definition or snapshot. */
export struct workspace_read_tool_limits {
  std::uint64_t             maximum_path_bytes_{4096};             /**< Canonical relative-path byte ceiling. */
  std::uint64_t             maximum_read_bytes_{262144};           /**< Bytes returned by one read. */
  std::uint64_t             maximum_result_bytes_{393216};         /**< Serialized canonical-result ceiling. */
  std::uint64_t             maximum_sequential_calls_per_turn_{8}; /**< Sequential calls admitted per turn. */
  std::uint64_t             maximum_continuations_per_turn_{8};    /**< Model continuations admitted per turn. */
  std::chrono::milliseconds read_deadline_{10000};                 /**< Filesystem read deadline. */
  std::chrono::milliseconds blocking_queue_admission_{1000};       /**< Blocking-pool admission deadline. */

  /** @brief Compare every frozen ceiling. @return Whether every ceiling matches. */
  auto operator==(const workspace_read_tool_limits&) const -> bool = default;
};

/** @brief One immutable compiled tool definition reconciled at daemon startup. */
export struct tool_definition {
  std::string                id_;                     /**< Stable compiled definition identity. */
  std::string                name_;                   /**< Provider-visible versioned tool name. */
  std::uint64_t              version_;                /**< Definition version. */
  tool_effect_class          effect_class_;           /**< Durable effect classification. */
  std::string                capability_;             /**< Canonical authorization capability. */
  std::string                arguments_schema_json_;  /**< Canonical JSON input schema. */
  std::string                result_schema_json_;     /**< Canonical JSON result schema. */
  std::string                implementation_version_; /**< Compiled executor contract version. */
  std::string                definition_sha256_;      /**< Canonical metadata/implementation digest. */
  workspace_read_tool_limits limits_;                 /**< Frozen startup ceilings. */
  timestamp                  created_at_;             /**< First successful reconciliation time. */
};

/** @brief Immutable authority evidence attached to one agent tool snapshot. */
export struct tool_snapshot_authority {
  std::string   workspace_id_;       /**< Selected workspace identity. */
  std::uint64_t workspace_revision_; /**< Frozen workspace revision. */
  std::string   workspace_grant_id_; /**< Authorizing owner grant. */
  std::uint64_t grant_revision_;     /**< Frozen grant revision. */

  /** @brief Compare the complete frozen workspace and grant lineage. @return Whether every lineage field matches. */
  auto operator==(const tool_snapshot_authority&) const -> bool = default;
};

/** @brief Internal snapshot request used only after daemon-owned admission proves context-console authority. */
struct new_agent_tool_snapshot {
  std::string                            id_;                     /**< Fresh snapshot UUIDv7. */
  std::string                            session_id_;             /**< Owning durable agent session. */
  std::optional<tool_snapshot_authority> authority_;              /**< Optional selected workspace authority. */
  workspace_read_tool_limits             limits_;                 /**< Effective limits, never above defaults. */
  bool                                   include_workspace_read_; /**< Whether ordinal one freezes the read tool. */
  timestamp                              created_at_;             /**< Admission time. */
};

/** @brief One ordered immutable entry in an agent tool snapshot. */
export struct agent_tool_snapshot_entry {
  std::size_t ordinal_;            /**< Stable one-based presentation order. */
  std::string tool_definition_id_; /**< Exact compiled definition identity. */
  std::string definition_sha256_;  /**< Exact compiled definition digest. */
};

/** @brief Durable immutable tool set and authority frozen for one agent session. */
export struct agent_tool_snapshot {
  std::string                            id_;              /**< Snapshot identity. */
  std::string                            session_id_;      /**< Owning agent session. */
  std::optional<tool_snapshot_authority> authority_;       /**< Frozen selected workspace/grant evidence. */
  workspace_read_tool_limits             limits_;          /**< Effective bounded limits. */
  std::string                            snapshot_sha256_; /**< Authority and ordered-entry digest. */
  timestamp                              created_at_;      /**< Admission time. */
  std::vector<agent_tool_snapshot_entry> entries_;         /**< Ordered frozen definition evidence. */
};

/** @brief Stable compiled identity for the only version-1 workspace tool definition. */
export constexpr std::string_view workspace_read_file_definition_id = "019e0000-0000-7000-8000-000000000001";
/** @brief Provider-visible name of the only version-1 workspace tool. */
export constexpr std::string_view workspace_read_file_tool_name = "workspace.read_file.v1";
/** @brief Canonical capability authorizing the version-1 workspace tool. */
export constexpr std::string_view workspace_read_file_capability = "filesystem.workspace.read";
/** @brief SHA-256 of the canonical version-1 schemas, limits, classification, and implementation version. */
export constexpr std::string_view workspace_read_file_definition_sha256 =
    "0f8c2b74f6bf751b40a81c8e1251b30004fe17d0c06f0fadcb671cbc28099874";

/** @brief Construct the exact compiled workspace-read definition. @param created_at First reconciliation time. @return Canonical definition metadata and digest. */
export auto compiled_workspace_read_file_definition(timestamp created_at) -> tool_definition;

/** @brief Typed access to compiled tool definitions and immutable agent snapshots. */
export class tool_registry_repository {
  database* _database;

public:
  /** @brief Attach to an open database. @param target Database that outlives this repository. */
  explicit tool_registry_repository(database& target) noexcept;

  /** @brief Reconcile the complete one-definition compiled registry. @param definition Exact compiled definition. @return Exact replay or classified drift/error. */
  auto reconcile(const tool_definition& definition) -> std::expected<void, error>;

  /** @brief Read one compiled definition by identity. @param id Stable definition identity. @return Definition, empty if absent, or store error. */
  [[nodiscard]] auto definition(std::string_view id) const -> std::expected<std::optional<tool_definition>, error>;

  /** @brief Read the immutable snapshot owned by one agent session. @param session_id Durable agent session. @return Snapshot, empty if absent, or store error. */
  [[nodiscard]] auto snapshot_for_session(std::string_view session_id) const
      -> std::expected<std::optional<agent_tool_snapshot>, error>;
};

/** @brief Durable lifecycle of one provider-neutral logical tool call. */
export enum class tool_call_status { accepted, pending, dispatched, succeeded, failed };

/** @brief Explicit retention lifecycle for one terminal canonical tool result. */
export enum class tool_call_retention { retained, archive_eligible, archived };

/** @brief Durable dispatch lifecycle of one bounded tool-call attempt. */
export enum class tool_call_attempt_state { prepared, dispatched, ambiguous, completed };

/** @brief Stable terminal classification for one tool-call attempt. */
export enum class tool_call_attempt_outcome { succeeded, failed, cancelled, ambiguous };

/** @brief Canonical typed arguments admitted for `workspace.read_file.v1`. */
export struct workspace_read_arguments {
  std::string                  normalized_path_; /**< Already-normalized UTF-8 relative path. */
  std::uint64_t                offset_{};        /**< Requested starting byte offset. */
  std::optional<std::uint64_t> length_;          /**< Optional requested byte count. */

  /** @brief Compare the complete normalized byte-range request. @return Whether the path and range match. */
  auto operator==(const workspace_read_arguments&) const -> bool = default;
};

/** @brief Request to admit one provider-neutral logical workspace-read call. */
export struct new_tool_call {
  std::string                id_;                         /**< Fresh logical-call UUIDv7. */
  std::string                session_id_;                 /**< Owning durable agent session. */
  std::string                model_attempt_id_;           /**< Concrete model attempt that requested the call. */
  std::string                call_key_;                   /**< Stable call key unique within the agent session. */
  std::string                tool_snapshot_id_;           /**< Frozen tool and authority snapshot. */
  workspace_read_arguments   arguments_;                  /**< Canonical typed workspace-read arguments. */
  std::optional<std::string> provider_call_id_;           /**< Optional provider provenance, never logical identity. */
  std::string                authorization_json_;         /**< Canonical bounded authorization evidence. */
  std::string                reconciliation_policy_json_; /**< Canonical bounded ambiguous-effect policy. */
  timestamp                  started_at_;                 /**< Durable admission time. */
  std::optional<std::string> turn_id_{};                  /**< Generalized owning turn, absent for legacy calls. */
  std::optional<std::string> input_checkpoint_id_{};      /**< Generalized accepted input boundary. */
  std::optional<std::size_t> batch_ordinal_{};            /**< Generalized one-based batch ordinal. */
  std::optional<std::size_t> batch_position_{};           /**< Stable one-based position within the batch. */
};

/** @brief Durable provider-neutral logical tool call with exact lineage and terminal authority. */
export struct tool_call {
  std::string                id_;                         /**< Logical-call identity. */
  std::string                session_id_;                 /**< Owning agent session. */
  std::string                model_attempt_id_;           /**< Requesting concrete model attempt. */
  std::string                call_key_;                   /**< Session-scoped idempotency key. */
  std::string                tool_definition_id_;         /**< Immutable compiled definition identity. */
  std::string                tool_snapshot_id_;           /**< Immutable frozen snapshot identity. */
  std::string                tool_name_;                  /**< Normalized registered tool name. */
  std::string                workspace_id_;               /**< Authorized workspace identity. */
  std::uint64_t              workspace_revision_;         /**< Frozen workspace revision. */
  std::string                workspace_grant_id_;         /**< Authorizing grant identity. */
  std::uint64_t              grant_revision_;             /**< Frozen grant revision. */
  tool_effect_class          effect_class_;               /**< Durable effect classification. */
  std::string                capability_;                 /**< Canonical granular capability. */
  tool_call_status           status_;                     /**< Logical-call lifecycle. */
  std::string                arguments_json_;             /**< Canonical normalized arguments. */
  std::string                arguments_sha256_;           /**< SHA-256 of exact canonical arguments. */
  std::uint64_t              generation_;                 /**< Authoritative cancellation/completion fence. */
  std::optional<std::string> provider_call_id_;           /**< Optional provider provenance. */
  std::optional<std::string> dispatch_evidence_json_;     /**< Bounded redacted dispatch evidence. */
  std::optional<std::string> result_json_;                /**< Exact canonical successful result. */
  std::optional<std::string> result_sha256_;              /**< SHA-256 of the exact result. */
  std::optional<std::string> error_json_;                 /**< Stable bounded terminal failure. */
  std::string                authorization_json_;         /**< Frozen authorization evidence. */
  std::string                reconciliation_policy_json_; /**< Frozen ambiguous-effect policy. */
  tool_call_retention        retention_;                  /**< Explicit retention/archive state. */
  bool                       audit_hold_;                 /**< Whether explicit audit retention fences deletion. */
  timestamp                  started_at_;                 /**< Admission time. */
  std::optional<timestamp>   completed_at_;               /**< Terminal commitment time. */
  std::size_t                record_version_{1U};         /**< Durable shape version; version 2 carries batch lineage. */
  std::optional<std::string> turn_id_{};                  /**< Generalized owning turn, absent for legacy calls. */
  std::optional<std::string> input_checkpoint_id_{};      /**< Generalized accepted input boundary. */
  std::optional<std::size_t> batch_ordinal_{};            /**< Generalized one-based batch ordinal. */
  std::optional<std::size_t> batch_position_{};           /**< Stable one-based position within the batch. */
};

/** @brief Request to atomically record one dispatch attempt and advance its logical call. */
export struct new_tool_call_attempt {
  std::string                id_;                     /**< Fresh attempt UUIDv7. */
  std::string                tool_call_id_;           /**< Owning logical call. */
  std::uint64_t              expected_generation_;    /**< Required current logical-call generation. */
  std::optional<std::string> worker_id_;              /**< Optional bounded worker provenance. */
  std::string                evidence_json_;          /**< Redacted bounded attempt evidence. */
  std::string                dispatch_evidence_json_; /**< Redacted bounded logical dispatch evidence. */
  timestamp                  started_at_;             /**< Dispatch time. */
};

/** @brief Durable bounded dispatch or reconciliation attempt. */
export struct tool_call_attempt {
  std::string                              id_;                  /**< Attempt identity. */
  std::string                              tool_call_id_;        /**< Owning logical call. */
  std::size_t                              ordinal_;             /**< Gap-free one-based attempt ordinal. */
  std::uint64_t                            captured_generation_; /**< Captured logical-call generation. */
  tool_call_attempt_state                  state_;               /**< Attempt dispatch lifecycle. */
  std::optional<std::string>               worker_id_;           /**< Optional worker provenance. */
  std::string                              evidence_json_;       /**< Bounded redacted evidence. */
  std::optional<tool_call_attempt_outcome> outcome_;             /**< Stable terminal outcome. */
  std::optional<std::string>               error_class_;         /**< Optional stable error classification. */
  timestamp                                started_at_;          /**< Attempt start time. */
  std::optional<timestamp>                 completed_at_;        /**< Terminal attempt time. */
};

/** @brief Typed repository for logical tool calls, fenced attempts, and exact terminal results. */
export class tool_call_repository {
  database* _database;

public:
  /** @brief Attach to an open database. @param target Database that outlives this repository. */
  explicit tool_call_repository(database& target) noexcept;

  /** @brief Admit or exactly replay one normalized logical call. @param request Agent/model/snapshot identity and typed arguments. @return Durable call or classified lineage/replay error. */
  auto admit(const new_tool_call& request) -> std::expected<tool_call, error>;

  /** @brief Atomically admit one non-empty generalized ordered batch. @param requests Calls carrying one turn/checkpoint/batch and contiguous positions. @return Durable calls in batch order, or an error with no partial admission. */
  auto admit_batch(std::span<const new_tool_call> requests) -> std::expected<std::vector<tool_call>, error>;

  /** @brief Read one logical call by identity. @param id Logical-call identity. @return Call, empty when absent, or store error. */
  [[nodiscard]] auto get(std::string_view id) const -> std::expected<std::optional<tool_call>, error>;

  /** @brief List one agent session's logical calls in admission order. @param session_id Durable agent session identity. @return Bounded durable calls ordered by admission time and identity, or store error. */
  [[nodiscard]] auto for_session(std::string_view session_id) const -> std::expected<std::vector<tool_call>, error>;

  /** @brief Advance an accepted call to pending at one generation. @param id Logical-call identity. @param expected_generation Required current generation. @return Updated call or stale/illegal-state error. */
  auto mark_pending(std::string_view id, std::uint64_t expected_generation) -> std::expected<tool_call, error>;

  /** @brief Atomically record dispatch and its first bounded attempt. @param request Attempt identity, evidence, and generation. @return Durable attempt or stale/illegal-state error. */
  auto record_dispatch(const new_tool_call_attempt& request) -> std::expected<tool_call_attempt, error>;

  /** @brief Advance the authoritative generation and classify any dispatched attempt as ambiguous. @param id Logical-call identity. @param expected_generation Required prior generation. @param fenced_at Ambiguity classification time. @return Updated call or stale/terminal error. */
  auto fence_generation(std::string_view id, std::uint64_t expected_generation, timestamp fenced_at)
      -> std::expected<tool_call, error>;

  /** @brief Commit one exact successful result and terminal attempt atomically. @param id Logical-call identity. @param attempt_id Dispatch attempt identity. @param expected_generation Required captured generation. @param result_json Canonical result JSON. @param completed_at Terminal time. @return Single-assignment terminal call or stale/conflict error. */
  auto succeed(std::string_view id, std::string_view attempt_id, std::uint64_t expected_generation, std::string_view result_json,
               timestamp completed_at) -> std::expected<tool_call, error>;

  /** @brief Commit one stable logical failure and optional terminal attempt atomically. @param id Logical-call identity. @param attempt_id Optional dispatch attempt identity. @param expected_generation Required current generation. @param error_json Canonical bounded error JSON. @param outcome Stable attempt outcome when an attempt exists. @param error_class Optional stable attempt error class. @param completed_at Terminal time. @return Single-assignment terminal call or stale/conflict error. */
  auto fail(std::string_view id, std::optional<std::string_view> attempt_id, std::uint64_t expected_generation,
            std::string_view error_json, tool_call_attempt_outcome outcome, std::optional<std::string_view> error_class,
            timestamp completed_at) -> std::expected<tool_call, error>;

  /** @brief List bounded attempts in ordinal order. @param id Logical-call identity. @return Durable attempt history or store error. */
  [[nodiscard]] auto attempts(std::string_view id) const -> std::expected<std::vector<tool_call_attempt>, error>;

  /** @brief Advance one terminal call through the explicit retention lifecycle. @param id Logical-call identity. @param expected Current retention state. @param target Next retention state. @return Updated call or protected/illegal-state error. */
  auto advance_retention(std::string_view id, tool_call_retention expected, tool_call_retention target)
      -> std::expected<tool_call, error>;

  /** @brief Set or clear explicit terminal audit retention. @param id Logical-call identity. @param held New audit-hold value. @return Updated call or non-terminal/not-found error. */
  auto set_audit_hold(std::string_view id, bool held) -> std::expected<tool_call, error>;
};

/** @brief Durable lifecycle of an operator console session. */
export enum class console_session_status { open, closed };

/** @brief Kind of one committed console transcript entry. */
export enum class console_entry_kind { user_input, assistant_output, command_request, command_result, daemon_notice };

/** @brief Durable projection state for one conversational turn. */
export enum class console_turn_status { accepted, running, waiting, completed, failed, cancelled };

/** @brief Relationship between a console entry and a workflow run. */
export enum class console_run_relationship { chat_turn, workflow_command };

/** @brief Durable operator console session. */
export struct console_session {
  std::string                id_;                  /**< Canonical UUIDv7 identifier. */
  std::string                owner_principal_;     /**< Authorized owner principal. */
  std::optional<std::string> title_;               /**< Optional display title. */
  console_session_status     status_;              /**< Lifecycle state. */
  std::uint64_t              last_entry_sequence_; /**< Latest committed cursor. */
  timestamp                  created_at_;          /**< Creation time. */
  timestamp                  updated_at_;          /**< Latest update time. */
  std::optional<timestamp>   closed_at_;           /**< Terminal close time. */
};

/** @brief One append-only committed console transcript entry. */
export struct console_entry {
  std::string                 id_;                 /**< Canonical UUIDv7 identifier. */
  std::string                 console_session_id_; /**< Owning session. */
  std::uint64_t               sequence_;           /**< Gap-free session cursor. */
  console_entry_kind          kind_;               /**< Structured entry kind. */
  std::optional<std::int64_t> rpc_request_id_;     /**< Internal ledger row reference. */
  std::optional<std::string>  commit_key_;         /**< Stable response or notice key. */
  std::string                 content_json_;       /**< Normalized JSON content. */
  timestamp                   created_at_;         /**< Commit time. */
};

/** @brief Append-only console-to-run relationship. */
export struct console_run_link {
  std::string              console_session_id_; /**< Owning session. */
  std::string              run_id_;             /**< Linked workflow run. */
  std::string              source_entry_id_;    /**< Entry creating the link. */
  console_run_relationship relationship_;       /**< Link relationship. */
  timestamp                created_at_;         /**< Commit time. */
};

/** @brief Durable conversational turn projection. */
export struct console_turn {
  std::string                id_;                         /**< Canonical UUIDv7 identifier. */
  std::string                console_session_id_;         /**< Owning session. */
  std::string                input_entry_id_;             /**< Accepted input entry. */
  std::string                run_id_;                     /**< Authoritative workflow run. */
  std::optional<std::string> response_entry_id_;          /**< Committed response entry. */
  std::optional<std::string> terminal_notice_entry_id_;   /**< Optional terminal notice. */
  std::string                response_commit_key_;        /**< Stable response key. */
  std::string                terminal_notice_commit_key_; /**< Stable notice key. */
  console_turn_status        status_;                     /**< Projection state. */
  timestamp                  created_at_;                 /**< Admission time. */
  timestamp                  updated_at_;                 /**< Latest update time. */
  std::optional<timestamp>   completed_at_;               /**< Terminal time. */
};

/** @brief Input for creating one console session. */
export struct new_console_session {
  std::string                id_;              /**< Canonical UUIDv7 identifier. */
  std::string                owner_principal_; /**< Authenticated owner. */
  std::optional<std::string> title_;           /**< Optional title. */
  timestamp                  created_at_;      /**< Creation time. */
};

/** @brief Input for appending one console entry. */
export struct new_console_entry {
  std::string                id_;                 /**< Canonical UUIDv7 identifier. */
  std::string                console_session_id_; /**< Owning session. */
  console_entry_kind         kind_;               /**< Entry kind. */
  std::optional<std::string> commit_key_;         /**< Stable response or notice key. */
  std::string                content_json_;       /**< Normalized JSON content. */
  timestamp                  created_at_;         /**< Commit time. */
};

/** @brief Atomic conversational admission request. */
export struct console_turn_admission {
  std::string       principal_;                  /**< Authenticated owner. */
  new_console_entry input_entry_;                /**< User entry to append. */
  std::string       turn_id_;                    /**< New UUIDv7 turn identifier. */
  std::string       response_commit_key_;        /**< Stable future response key. */
  std::string       terminal_notice_commit_key_; /**< Stable future notice key. */
  new_workflow_run  run_;                        /**< Root chat workflow run. */
};

/** @brief Atomic workflow-start command admission request. */
export struct console_workflow_admission {
  std::string       principal_;     /**< Authenticated session owner. */
  new_console_entry request_entry_; /**< Durable command request entry. */
  new_console_entry result_entry_;  /**< Durable structured command result entry. */
  new_workflow_run  run_;           /**< Root workflow run created by the command. */
};

/** @brief Committed workflow-start command and linked durable work. */
export struct console_workflow_admission_result {
  console_entry    request_entry_; /**< Committed request entry. */
  console_entry    result_entry_;  /**< Committed result entry. */
  workflow_run     run_;           /**< Pending run projection. */
  console_run_link link_;          /**< Console/run lineage. */
};

/** @brief Atomic transcript-only daemon command admission request. */
export struct console_command_admission {
  std::string       principal_;     /**< Authenticated session owner. */
  new_console_entry request_entry_; /**< Durable normalized command request. */
  new_console_entry result_entry_;  /**< Durable structured command result. */
};

/** @brief Committed transcript-only daemon command request and result. */
export struct console_command_admission_result {
  console_entry request_entry_; /**< Committed request entry. */
  console_entry result_entry_;  /**< Committed result entry. */
};

/** @brief Atomic assistant-response commitment request. */
export struct console_response_commit {
  std::string       turn_id_;      /**< Turn receiving the response. */
  std::string       run_id_;       /**< Authoritative run. */
  new_console_entry response_;     /**< Assistant response entry. */
  timestamp         completed_at_; /**< Terminal time. */
};

/** @brief Durable activity proof required to commit one final assistant response. */
export struct console_response_activity_commit {
  std::string             response_activity_id_; /**< Running `console.response.commit` activity. */
  std::string             agent_activity_id_;    /**< Completed upstream `agent.run` activity. */
  std::string             model_effect_id_;      /**< Completed model effect cited by the agent result. */
  std::string             agent_result_json_;    /**< Exact durable result passed between the activities. */
  console_response_commit response_;             /**< Transcript mutation performed after proof validation. */
};

/** @brief Committed response activity outcome, including its publishable transcript cursor. */
export struct console_response_activity_result {
  console_turn  turn_;  /**< Completed turn projection. */
  console_entry entry_; /**< Exact committed or replayed assistant entry. */
};

/** @brief Atomic failed or cancelled turn commitment request. */
export struct console_terminal_commit {
  std::string                      turn_id_;      /**< Turn receiving the outcome. */
  std::string                      run_id_;       /**< Authoritative run. */
  console_turn_status              status_;       /**< Failed or cancelled status. */
  std::optional<new_console_entry> notice_;       /**< Optional idempotent notice. */
  timestamp                        completed_at_; /**< Terminal time. */
};

/** @brief Bounded durable console replay page. */
export struct console_watch_page {
  console_session            session_;    /**< Authorized session snapshot. */
  std::vector<console_entry> entries_;    /**< Increasing entries after the cursor. */
  bool                       has_more_{}; /**< Whether more committed entries exist. */
};

/** @brief Startup projection reconciliation counts. */
export struct console_reconciliation {
  std::size_t                inspected_{};    /**< Non-terminal turns examined. */
  std::size_t                updated_{};      /**< Projections changed. */
  std::size_t                noticed_{};      /**< Terminal notices appended. */
  std::vector<console_entry> notice_entries_; /**< Newly committed notices safe to publish as hints. */
};

/** @brief Frozen bounds applied while selecting one agent turn's console context. */
export struct agent_context_limits {
  std::size_t maximum_entries_; /**< Maximum selected committed entries. */
  std::size_t maximum_bytes_;   /**< Maximum canonical rendered UTF-8 bytes. */
  std::size_t maximum_tokens_;  /**< Maximum deterministic estimated tokens. */
};

/** @brief Durable authority source for one immutable agent context snapshot. */
export enum class agent_context_kind {
  interactive_turn, /**< Bounded authoritative console transcript through one chat turn. */
  workflow_run,     /**< Exact activity-input context from a console-linked workflow run. */
};

/** @brief Immutable reference to one authoritative entry selected into a context snapshot. */
export struct agent_context_entry_ref {
  std::string        entry_id_;       /**< Authoritative console entry identity. */
  std::uint64_t      sequence_;       /**< Session-local transcript order. */
  console_entry_kind kind_;           /**< User or assistant role source. */
  std::string        content_sha256_; /**< Digest of exact authoritative content JSON bytes. */
};

/** @brief Durable metadata for one deterministic agent-context compilation. */
export struct agent_context_snapshot {
  std::string                          id_;                    /**< Snapshot identity. */
  agent_context_kind                   context_kind_;          /**< Interactive-turn or console-linked workflow authority. */
  std::string                          console_session_id_;    /**< Authorized transcript authority. */
  std::optional<std::string>           turn_id_;               /**< Conversational turn for interactive context only. */
  std::string                          run_id_;                /**< Owning workflow run. */
  std::string                          activity_id_;           /**< Unique owning `agent.run` activity. */
  std::optional<std::string>           workflow_input_sha256_; /**< Exact workflow activity-input digest, when applicable. */
  std::string                          model_profile_;         /**< Frozen logical model profile. */
  std::string                          compiler_name_;         /**< Stable compiler implementation name. */
  std::string                          compiler_version_;      /**< Frozen compiler behavior version. */
  std::string                          tokenizer_version_;     /**< Frozen deterministic estimator version. */
  agent_context_limits                 limits_;                /**< Frozen selection ceilings. */
  std::size_t                          selected_bytes_;        /**< Exact canonical rendered byte count. */
  std::size_t                          selected_tokens_;       /**< Deterministic estimated token count. */
  bool                                 truncated_;             /**< Whether older eligible history was omitted. */
  std::string                          snapshot_sha256_;       /**< Canonical compilation manifest digest. */
  timestamp                            created_at_;            /**< First successful compilation time. */
  std::vector<agent_context_entry_ref> entries_;               /**< Ordered immutable authority references. */
};

/** @brief Input for compiling or replaying one durable `agent.run` context. */
export struct prepare_agent_context_request {
  std::string                snapshot_id_;        /**< Fresh UUIDv7 used only on first compilation. */
  agent_context_kind         context_kind_;       /**< Required lineage and prompt source kind. */
  std::string                principal_;          /**< Invocation-time authorized console owner. */
  std::string                console_session_id_; /**< Target console session. */
  std::optional<std::string> turn_id_;            /**< Target chat turn for interactive context only. */
  std::string                activity_id_;        /**< Owning durable `agent.run` activity. */
  std::string                model_profile_;      /**< Frozen logical routing profile. */
  std::string                compiler_name_;      /**< Stable compiler name. */
  std::string                compiler_version_;   /**< Stable compiler version. */
  std::string                tokenizer_version_;  /**< Stable estimator version. */
  agent_context_limits       limits_;             /**< Frozen entry, byte, and token limits. */
  timestamp                  created_at_;         /**< First-compilation timestamp. */
};

/** @brief Rehydrated context ready for the durable `agent.run` input seam. */
export struct prepared_agent_context {
  agent_context_snapshot     snapshot_;              /**< Durable verified lineage metadata. */
  std::vector<console_entry> entries_;               /**< Authorized authoritative entry values. */
  std::string                rendered_context_json_; /**< Canonical ephemeral model context. */
};

/** @brief Durable logical lifecycle of one chat-owned agent session. */
export enum class agent_session_status { running, completed, failed, cancelled };

/** @brief Durable outcome of one concrete provider/model attempt. */
export enum class model_attempt_status { running, completed, failed, cancelled, ambiguous };

/** @brief Stable reason why a concrete model attempt followed its predecessor. */
export enum class model_routing_reason { initial, retry, failover, repair };

/** @brief Lifecycle of one Centurion-owned trusted model registry entry. */
export enum class model_registry_status { active, retired };

/** @brief Reviewed interactive-chat support classification. */
export enum class model_chat_support { supported, unsupported };

/** @brief Reviewed interaction modality. */
export enum class model_interaction_mode { text_chat, image };

/** @brief Reviewed support fact for one model capability. */
export enum class model_capability_review {
  not_reviewed, /**< No compatibility evidence has established support. */
  supported,    /**< Reviewed compatibility evidence established support. */
  unsupported   /**< Reviewed compatibility evidence established absence. */
};

/** @brief Origin of a bounded model discovery attempt. */
export enum class model_discovery_source { startup, manual };

/** @brief Durable outcome of one model discovery attempt. */
export enum class model_discovery_status { running, succeeded, failed };

/** @brief Trust qualification assigned to one discovered identity. */
export enum class model_qualification_status { qualified, unqualified };

/** @brief One immutable Centurion-owned trusted capability seed. */
export struct model_registry_entry {
  std::string                id_;                  /**< Stable registry entry identity. */
  std::string                provider_;            /**< Exact provider identity. */
  std::string                model_;               /**< Exact model identity. */
  std::string                registry_generation_; /**< Compiled seed generation. */
  std::string                entry_version_;       /**< Compiled entry version. */
  std::string                endpoint_adapter_;    /**< Compiled adapter allowlist name. */
  bool                       streaming_chat_;      /**< Whether streaming chat is trusted. */
  bool                       tool_calls_;          /**< Whether tool calls are supported. */
  bool                       structured_output_;   /**< Whether structured output is supported. */
  model_capability_review    streaming_review_{model_capability_review::not_reviewed};         /**< Reviewed streaming fact. */
  model_capability_review    tool_calls_review_{model_capability_review::not_reviewed};        /**< Reviewed tool-call fact. */
  model_capability_review    structured_output_review_{model_capability_review::not_reviewed}; /**< Reviewed output fact. */
  std::optional<std::size_t> context_limit_;                                       /**< Optional trusted context-token limit. */
  std::optional<std::size_t> output_limit_;                                        /**< Optional trusted output-token limit. */
  std::size_t                priority_;                                            /**< Deterministic fallback priority. */
  model_registry_status      status_;                                              /**< Active or retired lifecycle. */
  model_chat_support         chat_support_status_{model_chat_support::supported};  /**< Reviewed chat eligibility. */
  model_interaction_mode     interaction_mode_{model_interaction_mode::text_chat}; /**< Reviewed modality. */
  std::string                model_family_;                                        /**< Stable reviewed family label. */
  std::string                support_reason_;                                      /**< Stable reviewed classification reason. */
  std::string                seed_digest_;                                         /**< Canonical SHA-256 seed digest. */
  timestamp                  created_at_;                                          /**< First reconciliation time. */
  std::optional<timestamp>   retired_at_;                                          /**< Retirement time when retired. */
};

/** @brief Immutable bounded record of one startup or manual discovery attempt. */
export struct model_discovery_snapshot {
  std::string                id_;                /**< Discovery attempt identity. */
  model_discovery_source     source_;            /**< Startup or authenticated manual source. */
  std::optional<std::string> principal_;         /**< Manual caller identity. */
  std::optional<std::string> request_id_;        /**< Manual idempotency identity. */
  model_discovery_status     status_;            /**< Running, succeeded, or failed result. */
  std::optional<std::string> failure_class_;     /**< Stable redacted failure classification. */
  std::optional<std::string> catalog_digest_;    /**< Canonical successful catalog digest. */
  std::size_t                discovered_count_;  /**< Bounded accepted identity count. */
  std::size_t                qualified_count_;   /**< Exact qualified identity count. */
  std::size_t                unqualified_count_; /**< Exact unqualified identity count. */
  timestamp                  started_at_;        /**< Attempt start time. */
  std::optional<timestamp>   completed_at_;      /**< Terminal time. */
};

/** @brief One exact identity from a successful bounded discovery snapshot. */
export struct model_discovery_entry {
  std::string                snapshot_id_;          /**< Owning successful snapshot. */
  std::size_t                ordinal_;              /**< Deterministic catalog order. */
  std::string                provider_;             /**< Exact discovered provider. */
  std::string                model_;                /**< Exact discovered model. */
  model_qualification_status qualification_status_; /**< Qualified or unqualified state. */
  std::string                qualification_reason_; /**< Stable bounded reason. */
};

/** @brief One immutable qualified-route generation. */
export struct model_route_generation {
  std::string              id_;                       /**< Generation identity. */
  std::string              snapshot_id_;              /**< Exact successful discovery snapshot. */
  std::string              registry_generation_;      /**< Exact trusted seed generation. */
  std::string              qualification_version_;    /**< Qualification algorithm version. */
  std::string              qualification_set_digest_; /**< Canonical ordered-set digest. */
  bool                     active_;                   /**< Whether admission currently uses it. */
  timestamp                created_at_;               /**< Generation creation time. */
  std::optional<timestamp> activated_at_;             /**< Activation time when active. */
};

/** @brief One deterministic route in a qualified generation. */
export struct model_qualified_route {
  std::string generation_id_;           /**< Owning qualified generation. */
  std::size_t ordinal_;                 /**< Deterministic route order. */
  std::string registry_entry_id_;       /**< Exact trusted registry entry. */
  std::size_t discovery_entry_ordinal_; /**< Exact discovery evidence ordinal. */
  std::string provider_;                /**< Frozen provider identity. */
  std::string model_;                   /**< Frozen model identity. */
  std::string endpoint_adapter_;        /**< Frozen compiled adapter name. */
  std::string qualification_hash_;      /**< Canonical qualification SHA-256. */
};

/** @brief Complete successful refresh state committed as one writer transaction. */
export struct successful_model_refresh {
  model_discovery_snapshot           snapshot_;   /**< Successful bounded attempt. */
  std::vector<model_discovery_entry> entries_;    /**< Complete discovery inventory. */
  model_route_generation             generation_; /**< Complete activated generation. */
  std::vector<model_qualified_route> routes_;     /**< Deterministically ordered qualified routes. */
};

/** @brief Frozen trusted qualification provenance copied into an admitted model attempt. */
export struct model_route_provenance {
  std::string registry_entry_version_; /**< Exact trusted entry version. */
  std::string registry_generation_;    /**< Exact trusted seed generation. */
  std::string discovery_snapshot_id_;  /**< Exact successful discovery snapshot. */
  std::string qualification_hash_;     /**< Canonical qualification digest. */
};

/** @brief Durable console-scoped model-selection mode. */
export enum class console_model_selection_mode { automatic, pinned };

/** @brief One append-only console model-selection revision. */
export struct console_model_selection {
  std::string                  id_;                         /**< Selection UUIDv7. */
  std::string                  console_session_id_;         /**< Owning durable console. */
  std::size_t                  revision_;                   /**< Gap-free console-local revision. */
  console_model_selection_mode mode_;                       /**< Auto or exact pin. */
  std::optional<std::string>   provider_;                   /**< Exact pinned provider. */
  std::optional<std::string>   model_;                      /**< Exact pinned model. */
  std::optional<std::string>   selected_registry_entry_id_; /**< Mutation-time reviewed entry. */
  std::string                  principal_;                  /**< Authorized owner. */
  timestamp                    created_at_;                 /**< Commit time. */
  bool                         replayed_;                   /**< Whether the request ledger supplied this projection. */
};

/** @brief Request to append one revision-fenced console selection. */
export struct select_console_model_request {
  std::string                  selection_id_;       /**< Fresh UUIDv7 selection identity. */
  std::string                  console_session_id_; /**< Authorized target console. */
  std::size_t                  expected_revision_;  /**< Current revision fence. */
  console_model_selection_mode mode_;               /**< Auto or exact pin. */
  std::optional<std::string>   provider_;           /**< Exact provider for pinned mode. */
  std::optional<std::string>   model_;              /**< Exact model for pinned mode. */
  timestamp                    created_at_;         /**< Shared mutation timestamp. */
};

/** @brief Immutable route candidate frozen below one admitted turn. */
export struct console_turn_route_candidate {
  std::size_t ordinal_;                 /**< Stable candidate order. */
  std::string qualified_generation_id_; /**< Exact qualified generation. */
  std::size_t qualified_route_ordinal_; /**< Exact source route ordinal. */
  std::string registry_entry_id_;       /**< Exact trusted entry. */
  std::string provider_;                /**< Frozen provider. */
  std::string model_;                   /**< Frozen model. */
  std::string endpoint_adapter_;        /**< Frozen compiled adapter. */
  std::string registry_entry_version_;  /**< Frozen entry version. */
  std::string registry_generation_;     /**< Frozen registry generation. */
  std::string discovery_snapshot_id_;   /**< Frozen discovery evidence. */
  std::string qualification_hash_;      /**< Frozen qualification digest. */
};

/**
 * @brief Compute the SHA-256 of the canonical complete ordered candidate set.
 * @param candidates Candidates in exact frozen order.
 * @return Lowercase SHA-256 over length-prefixed fields and decimal ordinals.
 */
export auto console_turn_route_candidate_set_digest(std::span<const console_turn_route_candidate> candidates) -> std::string;

/** @brief Immutable selection and candidate-set evidence for one turn. */
export struct console_turn_routing_snapshot {
  std::string                               id_;                     /**< Snapshot UUIDv7. */
  std::string                               turn_id_;                /**< Unique admitted console turn. */
  std::string                               selection_id_;           /**< Exact selection revision identity. */
  std::size_t                               selection_revision_;     /**< Frozen selection revision. */
  console_model_selection_mode              selection_mode_;         /**< Frozen Auto or pin. */
  std::string                               route_generation_id_;    /**< Exact active generation. */
  std::string                               routing_policy_version_; /**< Frozen policy version. */
  std::string                               candidate_set_digest_;   /**< Canonical ordered-set digest. */
  timestamp                                 created_at_;             /**< Admission time. */
  std::vector<console_turn_route_candidate> candidates_;             /**< Complete ordered candidates. */
};

/** @brief Frozen interactive requirements used to derive candidate compatibility. */
export struct model_route_requirements {
  bool                       tools_required_{};          /**< Whether the turn requires tool calls. */
  std::size_t                context_tokens_{};          /**< Required prompt/context capacity. */
  std::size_t                output_tokens_{};           /**< Required output capacity. */
  std::vector<std::string>   allowed_endpoint_adapters_; /**< Exact compiled adapters allowed by the profile. */
  std::optional<std::string> pinned_provider_;           /**< Exact provider restriction for a pin. */
  std::optional<std::string> pinned_model_;              /**< Exact model restriction for a pin. */
};

/** @brief Stable operator-visible union catalog state. */
export enum class model_catalog_state { qualified, unavailable, inventory_only, unsupported, retired };

/** @brief One bounded historical frozen-use fact authorized for explain. */
export struct model_catalog_frozen_use {
  std::string                  turn_id_;                /**< Historical console turn. */
  std::size_t                  selection_revision_;     /**< Selection revision frozen by the turn. */
  console_model_selection_mode selection_mode_;         /**< Auto or pin frozen by the turn. */
  std::string                  route_generation_id_;    /**< Frozen qualified generation. */
  std::string                  registry_entry_id_;      /**< Frozen trusted entry. */
  std::string                  registry_entry_version_; /**< Frozen trusted entry version. */
  std::string                  registry_generation_;    /**< Frozen trusted generation. */
  std::string                  discovery_snapshot_id_;  /**< Frozen discovery evidence. */
  std::string                  qualification_hash_;     /**< Frozen qualification proof. */
};

/** @brief One bounded exact identity projection from registry plus discovery. */
export struct model_catalog_entry {
  std::string                                 provider_;                       /**< Exact provider. */
  std::string                                 model_;                          /**< Exact model. */
  model_catalog_state                         state_;                          /**< Trust/readiness state. */
  std::string                                 reason_;                         /**< Stable redacted reason. */
  bool                                        availability_stale_;             /**< Last-successful evidence is stale. */
  std::optional<std::string>                  registry_entry_id_;              /**< Trusted entry when present. */
  std::optional<std::string>                  discovery_snapshot_id_;          /**< Inventory evidence when present. */
  std::optional<std::string>                  model_family_;                   /**< Reviewed display family when trusted. */
  std::optional<model_chat_support>           chat_support_status_;            /**< Reviewed chat classification. */
  std::optional<model_interaction_mode>       interaction_mode_;               /**< Reviewed interaction modality. */
  std::optional<model_capability_review>      streaming_review_;               /**< Reviewed streaming fact. */
  std::optional<model_capability_review>      tool_calls_review_;              /**< Reviewed tool-call fact. */
  std::optional<model_capability_review>      structured_output_review_;       /**< Reviewed structured-output fact. */
  std::optional<std::size_t>                  context_limit_;                  /**< Reviewed context limit. */
  std::optional<std::size_t>                  output_limit_;                   /**< Reviewed output limit. */
  std::optional<std::size_t>                  priority_;                       /**< Stable reviewed priority. */
  bool                                        selection_eligible_{};           /**< Whether a new exact pin may be persisted. */
  std::string                                 selection_reason_;               /**< Stable redacted selection reason. */
  std::optional<std::string>                  registry_generation_;            /**< Trusted registry generation. */
  std::optional<std::string>                  registry_entry_version_;         /**< Trusted entry version. */
  std::optional<std::string>                  discovery_provider_;             /**< Exact discovered provider evidence. */
  std::optional<std::string>                  discovery_model_;                /**< Exact discovered model evidence. */
  std::optional<model_qualification_status>   discovery_qualification_status_; /**< Discovery qualification result. */
  std::optional<std::string>                  discovery_qualification_reason_; /**< Stable qualification reason. */
  std::optional<std::string>                  route_generation_id_;    /**< Current qualified generation when executable. */
  std::optional<std::string>                  qualification_hash_;     /**< Current qualification proof. */
  bool                                        selected_in_console_{};  /**< Authorized console currently selects this identity. */
  std::optional<console_model_selection_mode> console_selection_mode_; /**< Authorized current selection mode. */
  std::optional<std::size_t>                  console_selection_revision_; /**< Authorized current selection revision. */
  std::vector<model_catalog_frozen_use>       historical_frozen_uses_;     /**< Authorized bounded historical use. */
};

/** @brief Optional authorization context for selection and frozen-use explain evidence. */
export struct model_catalog_explain_context {
  std::string console_session_id_;       /**< Console whose owner-scoped evidence is requested. */
  std::string principal_;                /**< Authenticated principal. */
  bool        include_historical_use_{}; /**< Whether bounded historical frozen uses are requested. */
  std::size_t historical_use_limit_{32}; /**< Maximum historical rows, from one through 128. */
};

/** @brief Source of one durable catalog change cursor. */
export enum class model_catalog_revision_source { manifest_reconciled, refresh_succeeded, refresh_failed };

/** @brief Atomic authority and inventory boundary shared by catalog list and explain results. */
export struct model_catalog_snapshot {
  std::uint64_t                 catalog_revision_{}; /**< Current durable catalog cursor. */
  model_catalog_revision_source catalog_source_{model_catalog_revision_source::manifest_reconciled}; /**< Cursor source. */
  std::string                   registry_generation_;           /**< Reviewed generation at that cursor. */
  std::optional<std::string>    catalog_discovery_snapshot_id_; /**< Discovery attempt named by that cursor. */
  std::uint64_t                 refresh_revision_{};            /**< Latest terminal refresh cursor, or zero. */
  model_catalog_revision_source refresh_outcome_{model_catalog_revision_source::manifest_reconciled}; /**< Refresh outcome. */
  std::optional<std::string>    refresh_discovery_snapshot_id_;         /**< Latest terminal refresh attempt. */
  std::optional<std::string>    last_successful_discovery_snapshot_id_; /**< Inventory projected by this result. */
  std::string                   readiness_state_;                       /**< Current stable readiness state. */
  std::string                   readiness_reason_;                      /**< Current stable redacted reason. */
};

/** @brief Snapshot-bound bounded catalog page. */
export struct model_catalog_page {
  std::vector<model_catalog_entry> entries_;         /**< Deterministically ordered exact identities. */
  std::optional<std::string>       next_page_token_; /**< Opaque same-snapshot continuation. */
  model_catalog_snapshot           snapshot_;        /**< Atomic authority and inventory boundary. */
};

/** @brief One exact model projection with the atomic catalog boundary that produced it. */
export struct model_catalog_explanation {
  model_catalog_entry    entry_;    /**< Exact bounded identity projection. */
  model_catalog_snapshot snapshot_; /**< Same boundary returned by catalog list. */
};

/** @brief One append-only durable catalog watch cursor. */
export struct model_catalog_revision {
  std::uint64_t                 sequence_;              /**< Monotonic durable cursor. */
  model_catalog_revision_source source_;                /**< Manifest or refresh result. */
  std::string                   registry_generation_;   /**< Projected trusted generation. */
  std::optional<std::string>    discovery_snapshot_id_; /**< Null only for manifest-only revisions. */
  std::optional<std::string>    route_generation_id_;   /**< Active route generation on success. */
  std::string                   readiness_state_;       /**< Stable redacted readiness state. */
  std::string                   reason_;                /**< Stable redacted reason. */
  timestamp                     created_at_;            /**< Commit time. */
};

/**
 * @brief Post-commit wake-up hint for one durable model-catalog revision.
 *
 * The callback is invoked synchronously only after the transaction containing
 * the named revision commits. Consumers must replay from SQLite; the callback
 * is not an authoritative delivery channel.
 *
 * @note The callback must be non-blocking and must not re-enter the store.
 */
export using catalog_revision_hook = std::function<void(std::uint64_t sequence)>;

/** @brief Redacted durable fact emitted while executing one model request. */
export enum class model_effect_kind { request_dispatched, request_failed, response_complete, response_ambiguous };

/** @brief Logical agent session uniquely owned by one durable `agent.run` activity. */
export struct agent_session {
  std::string                id_;                     /**< Logical session identity. */
  std::string                run_id_;                 /**< Owning chat workflow run. */
  std::string                activity_id_;            /**< Unique owning `agent.run` activity. */
  std::string                context_snapshot_id_;    /**< Immutable authority-preserving prompt context. */
  std::string                model_profile_;          /**< Frozen logical routing profile. */
  agent_session_status       status_;                 /**< Logical lifecycle state. */
  std::size_t                maximum_model_attempts_; /**< Frozen concrete-attempt ceiling. */
  std::size_t                maximum_model_tokens_;   /**< Frozen input-plus-output token ceiling. */
  std::optional<std::string> terminal_code_;          /**< Stable redacted terminal classification. */
  timestamp                  started_at_;             /**< Lifecycle start. */
  std::optional<timestamp>   completed_at_;           /**< Terminal time. */
};

/** @brief Input for starting one logical chat agent session. */
export struct new_agent_session {
  std::string id_;                     /**< Fresh logical session identity. */
  std::string activity_id_;            /**< Owning durable `agent.run` activity. */
  std::string context_snapshot_id_;    /**< Prepared context snapshot. */
  std::string model_profile_;          /**< Frozen logical routing profile. */
  std::size_t maximum_model_attempts_; /**< Frozen concrete-attempt ceiling. */
  std::size_t maximum_model_tokens_;   /**< Frozen input-plus-output token ceiling. */
  timestamp   started_at_;             /**< Lifecycle start. */
};

/** @brief Daemon-owned generalized-turn identity and provider-neutral routing authority admitted with a session. */
export struct new_generalized_agent_turn_admission {
  std::string                turn_id_;                /**< Fresh generalized turn UUIDv7. */
  std::string                initial_checkpoint_id_;  /**< Fresh authoritative input-checkpoint UUIDv7. */
  std::optional<std::string> console_turn_id_;        /**< Conversational lineage, absent for workflow agents. */
  std::string                routing_authority_json_; /**< Canonical exact candidates and adapter requirements. */
  std::string                budget_json_;            /**< Canonical frozen global budget. */
  std::string                budget_sha256_;          /**< Digest of exact frozen budget JSON. */
  std::optional<timestamp>   deadline_at_;            /**< Frozen logical deadline. */
};

/** @brief Daemon-owned request to atomically admit one agent session and its immutable tool snapshot. */
export struct new_agent_admission {
  new_agent_session          session_;          /**< Logical session and frozen model budgets. */
  std::string                principal_;        /**< Authorized owner of the context snapshot's console. */
  std::string                tool_snapshot_id_; /**< Fresh immutable tool-snapshot UUIDv7. */
  workspace_read_tool_limits tool_limits_;      /**< Effective tool ceilings, never above compiled defaults. */
  std::optional<new_generalized_agent_turn_admission>
      generalized_turn_; /**< Version-2 turn contract for generalized definitions. */
};

/** @brief One ordered concrete provider/model attempt. */
export struct model_attempt {
  std::string                           id_;                  /**< Concrete attempt identity. */
  std::string                           session_id_;          /**< Owning logical session. */
  std::size_t                           ordinal_;             /**< Gap-free session-local order. */
  std::string                           provider_;            /**< Resolved provider identifier. */
  std::string                           model_;               /**< Resolved concrete model. */
  std::string                           endpoint_adapter_;    /**< Frozen endpoint adapter version. */
  model_routing_reason                  routing_reason_;      /**< Initial/retry/failover/repair rationale. */
  model_attempt_status                  status_;              /**< Attempt lifecycle state. */
  std::optional<std::string>            failure_class_;       /**< Stable redacted failure classification. */
  std::optional<std::string>            provider_request_id_; /**< Provider/proxy correlation identity. */
  timestamp                             started_at_;          /**< Dispatch preparation time. */
  std::optional<timestamp>              completed_at_;        /**< Terminal time. */
  std::optional<model_route_provenance> provenance_{};        /**< Frozen qualified route evidence, when registry-admitted. */
  std::optional<std::string>
      turn_routing_snapshot_id_{}; /**< Interactive turn-routing snapshot, absent for workflow-owned routing. */
  std::optional<std::size_t>
      turn_route_candidate_ordinal_{}; /**< Exact frozen candidate ordinal, absent for workflow-owned routing. */
};

/** @brief Input for atomically starting an attempt and recording dispatch. */
export struct start_model_attempt_request {
  std::string                           attempt_id_;          /**< Fresh concrete attempt identity. */
  std::string                           dispatch_effect_id_;  /**< Fresh initial effect identity. */
  std::string                           session_id_;          /**< Running logical session. */
  std::string                           provider_;            /**< Resolved provider identifier. */
  std::string                           model_;               /**< Resolved concrete model. */
  std::string                           endpoint_adapter_;    /**< Frozen endpoint adapter version. */
  model_routing_reason                  routing_reason_;      /**< Initial/retry/failover/repair rationale. */
  std::optional<std::string>            provider_request_id_; /**< Known provider correlation identity. */
  timestamp                             started_at_;          /**< Shared attempt/effect start time. */
  std::optional<model_route_provenance> provenance_{};        /**< Qualified route evidence to freeze atomically. */
  std::optional<std::string>
      turn_routing_snapshot_id_{}; /**< Interactive turn-routing snapshot, absent for workflow-owned routing. */
  std::optional<std::size_t>
      turn_route_candidate_ordinal_{}; /**< Exact frozen candidate ordinal, absent for workflow-owned routing. */
};

/** @brief Durable lifecycle of one generalized logical agent turn. */
export enum class agent_turn_status {
  prepared,
  model_pending,
  model_streaming,
  tool_calls_pending,
  tool_results_recorded,
  response_complete,
  response_partial,
  response_ambiguous,
  failed,
  cancelled,
  deadline_exceeded,
};

/** @brief Accepted provider-neutral boundary represented by a turn checkpoint. */
export enum class agent_turn_checkpoint_kind { input, tool_results, handoff, response };

/** @brief Durable generalized logical turn projection. */
export struct agent_turn {
  std::string                id_;                       /**< Turn UUIDv7. */
  std::string                session_id_;               /**< Owning logical agent session. */
  std::size_t                ordinal_;                  /**< Gap-free session-local order. */
  std::string                run_id_;                   /**< Owning workflow run. */
  std::string                activity_id_;              /**< Owning `agent.run` activity. */
  std::optional<std::string> console_turn_id_;          /**< Conversational publication lineage when present. */
  agent_turn_status          status_;                   /**< Current generation-fenced lifecycle. */
  std::uint64_t              generation_;               /**< Current turn mutation generation. */
  std::string                initial_checkpoint_id_;    /**< Immutable authoritative input boundary. */
  std::string                current_checkpoint_id_;    /**< Latest accepted append-only boundary. */
  std::string                budget_json_;              /**< Canonical frozen global budget. */
  std::string                budget_sha256_;            /**< Digest of exact frozen budget JSON. */
  std::optional<std::string> accepted_response_sha256_; /**< Digest only for a complete response. */
  std::optional<std::string> accepted_response_ref_;    /**< Authoritative publication reference. */
  std::optional<std::string> failure_class_;            /**< Classified non-complete terminal outcome. */
  std::uint64_t              run_control_generation_;   /**< Captured owning-run control fence. */
  std::uint64_t              cancellation_generation_;  /**< Captured cancellation fence. */
  std::optional<timestamp>   deadline_at_;              /**< Frozen logical deadline. */
  timestamp                  created_at_;               /**< Admission time. */
  timestamp                  updated_at_;               /**< Latest committed transition time. */
  std::optional<timestamp>   completed_at_;             /**< Single terminal commitment time. */
};

/** @brief Atomic logical-agent admission result shared by interactive and workflow-started agents. */
export struct admitted_agent_session {
  agent_session             session_;          /**< Created or exactly replayed logical session. */
  agent_tool_snapshot       tool_snapshot_;    /**< Empty or exact one-read-tool frozen authority. */
  std::optional<agent_turn> generalized_turn_; /**< Atomic generalized turn, absent on retained legacy definitions. */
};

/** @brief Input for one immutable provider-neutral checkpoint. */
export struct new_agent_turn_checkpoint {
  std::string                id_;                      /**< Fresh checkpoint UUIDv7. */
  agent_turn_checkpoint_kind kind_;                    /**< Accepted boundary kind. */
  std::string                checkpoint_json_;         /**< Canonical provider-neutral content. */
  std::string                content_sha256_;          /**< Digest of exact checkpoint JSON. */
  std::string                source_reference_sha256_; /**< Digest of the canonical source-reference manifest. */
  std::vector<std::string>   context_references_;      /**< Ordered immutable context authorities. */
  std::vector<std::string>   entry_references_;        /**< Ordered accepted transcript authorities. */
  std::vector<std::string>   tool_call_references_;    /**< Ordered terminal generalized tool calls. */
  std::vector<std::string>   artifact_references_;     /**< Ordered authorized published artifacts. */
  std::string                remaining_budget_json_;   /**< Canonical remaining projection of the frozen budget. */
  timestamp                  created_at_;              /**< Append time. */
};

/**
 * @brief Compute the canonical digest binding all ordered checkpoint source references.
 * @param context_references Ordered immutable context authorities.
 * @param entry_references Ordered accepted transcript authorities.
 * @param tool_call_references Ordered terminal generalized tool calls.
 * @param artifact_references Ordered authorized published artifacts.
 * @return Lowercase SHA-256 of the canonical source-reference manifest.
 */
export auto agent_turn_checkpoint_source_digest(std::span<const std::string> context_references,
                                                std::span<const std::string> entry_references,
                                                std::span<const std::string> tool_call_references,
                                                std::span<const std::string> artifact_references) -> std::string;

/** @brief Atomic generalized turn and authoritative input-checkpoint admission. */
export struct new_agent_turn_admission {
  std::string                id_;                      /**< Fresh turn UUIDv7. */
  std::string                session_id_;              /**< Running owning agent session. */
  std::optional<std::string> console_turn_id_;         /**< Conversational lineage when applicable. */
  std::string                budget_json_;             /**< Canonical frozen global budget. */
  std::string                budget_sha256_;           /**< Digest of exact budget JSON. */
  std::uint64_t              run_control_generation_;  /**< Current owning-run control fence. */
  std::uint64_t              cancellation_generation_; /**< Current cancellation fence. */
  std::optional<timestamp>   deadline_at_;             /**< Frozen logical deadline. */
  new_agent_turn_checkpoint  initial_checkpoint_;      /**< Required input checkpoint committed atomically. */
  timestamp                  created_at_;              /**< Shared turn/checkpoint admission time. */
};

/** @brief Durable append-only generalized-turn checkpoint. */
export struct agent_turn_checkpoint {
  std::string                id_;                      /**< Checkpoint UUIDv7. */
  std::string                turn_id_;                 /**< Owning logical turn. */
  std::size_t                ordinal_;                 /**< Gap-free turn-local order. */
  agent_turn_checkpoint_kind kind_;                    /**< Accepted boundary kind. */
  std::string                checkpoint_json_;         /**< Canonical provider-neutral content. */
  std::string                content_sha256_;          /**< Digest of exact checkpoint JSON. */
  std::string                source_reference_sha256_; /**< Digest of the canonical reference manifest. */
  std::vector<std::string>   context_references_;      /**< Ordered immutable context authorities. */
  std::vector<std::string>   entry_references_;        /**< Ordered accepted transcript authorities. */
  std::vector<std::string>   tool_call_references_;    /**< Ordered terminal generalized tool calls. */
  std::vector<std::string>   artifact_references_;     /**< Ordered authorized published artifacts. */
  std::string                remaining_budget_json_;   /**< Canonical remaining budget projection. */
  timestamp                  created_at_;              /**< Append time. */
};

/** @brief Generation-fenced request to append one accepted turn checkpoint. */
export struct append_agent_turn_checkpoint_request {
  std::string               turn_id_;                          /**< Owning non-terminal logical turn. */
  std::uint64_t             expected_generation_;              /**< Required current turn generation. */
  std::uint64_t             expected_run_control_generation_;  /**< Required live owning-run control fence. */
  std::uint64_t             expected_cancellation_generation_; /**< Required live owning-run cancellation fence. */
  new_agent_turn_checkpoint checkpoint_;                       /**< Accepted provider-neutral boundary. */
};

/** @brief Complete immutable executable interpretation frozen for one generalized attempt. */
export struct model_attempt_adapter_snapshot {
  std::size_t record_version_;           /**< Snapshot schema version; version 2 carries reconstructable response schema. */
  std::string id_;                       /**< Snapshot UUIDv7. */
  std::string attempt_id_;               /**< Unique owning generalized attempt. */
  std::string turn_id_;                  /**< Owning logical turn. */
  std::string provider_;                 /**< Exact provider identity. */
  std::string model_;                    /**< Exact model identity. */
  std::string adapter_profile_;          /**< Compiled adapter profile. */
  std::string adapter_version_;          /**< Compiled adapter version. */
  std::string adapter_manifest_json_;    /**< Canonical compiled adapter authority. */
  std::string adapter_sha256_;           /**< Compiled adapter digest. */
  std::string capabilities_json_;        /**< Canonical executable capability set. */
  std::string capabilities_sha256_;      /**< Digest of exact capability JSON. */
  std::string prompt_compiler_version_;  /**< Frozen prompt compiler. */
  std::string tokenizer_version_;        /**< Frozen tokenizer. */
  std::string tool_presentation_json_;   /**< Canonical rendered tool contract. */
  std::string tool_presentation_sha256_; /**< Frozen rendered tool-contract digest. */
  std::string response_schema_json_;     /**< Canonical bounded response schema. */
  std::string response_schema_sha256_;   /**< Frozen response-schema digest. */
  std::string identity_rules_json_;      /**< Canonical identity-validation rules. */
  std::string identity_rules_sha256_;    /**< Digest of exact identity rules. */
  std::string routing_snapshot_id_;      /**< Frozen route-candidate set. */
  std::size_t route_candidate_ordinal_;  /**< Exact selected candidate. */
  std::string input_checkpoint_sha256_;  /**< Exact input checkpoint digest. */
  timestamp   created_at_;               /**< Freeze time before dispatch. */
  std::string routing_authority_kind_{"console_turn"}; /**< Frozen authority discriminator. */
};

/** @brief Input for atomically creating a generalized attempt and its adapter snapshot. */
export struct freeze_model_attempt_adapter_request {
  std::string            attempt_id_;                             /**< Fresh generalized attempt UUIDv7. */
  std::string            snapshot_id_;                            /**< Fresh adapter-snapshot UUIDv7. */
  std::string            turn_id_;                                /**< Owning non-terminal turn. */
  std::uint64_t          expected_generation_;                    /**< Required current turn generation. */
  std::uint64_t          expected_run_control_generation_;        /**< Required owning-run control fence. */
  std::uint64_t          expected_cancellation_generation_;       /**< Required cancellation fence. */
  std::size_t            continuation_ordinal_;                   /**< Gap-free turn continuation ordinal. */
  std::string            provider_;                               /**< Exact frozen provider. */
  std::string            model_;                                  /**< Exact frozen model. */
  std::string            endpoint_adapter_;                       /**< Existing endpoint-adapter lineage. */
  model_routing_reason   routing_reason_;                         /**< Initial/retry/failover/repair reason. */
  model_route_provenance provenance_;                             /**< Frozen qualified-route evidence. */
  std::string            routing_snapshot_id_;                    /**< Frozen candidate set. */
  std::size_t            route_candidate_ordinal_;                /**< Exact selected candidate. */
  std::string            routing_authority_kind_{"console_turn"}; /**< `console_turn` or `workflow_profile`. */
  std::string            input_checkpoint_id_;                    /**< Accepted input checkpoint. */
  std::string            adapter_profile_;                        /**< Compiled adapter profile. */
  std::string            adapter_version_;                        /**< Compiled adapter version. */
  std::string            adapter_manifest_json_;                  /**< Canonical compiled adapter authority. */
  std::string            adapter_sha256_;                         /**< Compiled adapter digest. */
  std::string            capabilities_json_;                      /**< Canonical executable capability set. */
  std::string            capabilities_sha256_;                    /**< Digest of exact capability JSON. */
  std::string            prompt_compiler_version_;                /**< Frozen prompt compiler. */
  std::string            tokenizer_version_;                      /**< Frozen tokenizer. */
  std::string            tool_presentation_json_;                 /**< Canonical rendered tool contract. */
  std::string            tool_presentation_sha256_;               /**< Frozen tool-presentation digest. */
  std::string            response_schema_json_;                   /**< Canonical bounded response schema. */
  std::string            response_schema_sha256_;                 /**< Frozen response-schema digest. */
  std::string            identity_rules_json_;                    /**< Canonical identity-validation rules. */
  std::string            identity_rules_sha256_;                  /**< Digest of exact identity rules. */
  std::string            input_checkpoint_sha256_;                /**< Exact input checkpoint digest. */
  timestamp              created_at_;                             /**< Shared attempt/snapshot freeze time. */
};

/** @brief Append-only token and latency accounting for one terminal request effect. */
export struct model_usage {
  std::string id_;            /**< Usage identity. */
  std::string attempt_id_;    /**< Owning concrete attempt. */
  std::string effect_id_;     /**< Terminal effect being accounted. */
  std::size_t input_tokens_;  /**< Provider-reported or adapter-counted input tokens. */
  std::size_t output_tokens_; /**< Provider-reported or adapter-counted output tokens. */
  std::size_t cached_tokens_; /**< Cached subset of input tokens. */
  std::size_t latency_ms_;    /**< Request latency. */
  timestamp   created_at_;    /**< Accounting time. */
};

/** @brief Durable dispatch authority observed for a frozen model attempt. */
export enum class model_attempt_dispatch_authority {
  pending,   /**< No request-dispatched effect has committed. */
  dispatched /**< The unique request-dispatched effect has committed. */
};

/** @brief Generalized attempt plus immutable adapter interpretation. */
export struct frozen_model_attempt {
  model_attempt                    attempt_;              /**< Attempt row paired with its durable dispatch classification. */
  std::size_t                      continuation_ordinal_; /**< Turn-local continuation order. */
  std::string                      input_checkpoint_id_;  /**< Accepted dispatch input. */
  model_attempt_adapter_snapshot   adapter_snapshot_;     /**< Complete executable interpretation. */
  model_attempt_dispatch_authority dispatch_authority_;   /**< Dispatch classification from the durable effect ledger. */
  bool                             usage_overflow_;       /**< Whether more than the bounded usage projection can be loaded. */
  std::vector<model_usage>         usage_;                /**< Durable per-effect usage in request order. */
};

/** @brief Generation-fenced dispatch fact for an already frozen generalized attempt. */
export struct dispatch_frozen_model_attempt_request {
  std::string   attempt_id_;                       /**< Frozen generalized attempt UUIDv7. */
  std::string   adapter_snapshot_id_;              /**< Exact immutable adapter snapshot UUIDv7. */
  std::string   dispatch_effect_id_;               /**< Fresh durable request-dispatch effect UUIDv7. */
  std::string   provider_request_id_;              /**< Provider request identity sent on the wire. */
  std::uint64_t expected_generation_;              /**< Required current turn generation. */
  std::uint64_t expected_run_control_generation_;  /**< Required owning-run control fence. */
  std::uint64_t expected_cancellation_generation_; /**< Required owning-run cancellation fence. */
  timestamp     dispatched_at_;                    /**< Dispatch-admission time before provider I/O. */
};

/** @brief Generation-fenced non-terminal turn transition. */
export struct agent_turn_transition {
  std::string       turn_id_;                          /**< Target logical turn. */
  agent_turn_status expected_status_;                  /**< Required current non-terminal state. */
  agent_turn_status target_status_;                    /**< Legal next non-terminal state. */
  std::uint64_t     expected_generation_;              /**< Required current turn generation. */
  std::uint64_t     expected_run_control_generation_;  /**< Required owning-run control fence. */
  std::uint64_t     expected_cancellation_generation_; /**< Required cancellation fence. */
  timestamp         transitioned_at_;                  /**< Commit observation time. */
};

/** @brief Generation-fenced single-assignment terminal turn commitment. */
export struct agent_turn_terminal_commit {
  std::string                turn_id_;                          /**< Target logical turn. */
  agent_turn_status          expected_status_;                  /**< Required current non-terminal state. */
  agent_turn_status          status_;                           /**< Required terminal state. */
  std::uint64_t              expected_generation_;              /**< Required current turn generation. */
  std::uint64_t              expected_run_control_generation_;  /**< Required owning-run control fence. */
  std::uint64_t              expected_cancellation_generation_; /**< Required cancellation fence. */
  std::optional<std::string> accepted_response_sha256_;         /**< Complete-response digest only. */
  std::optional<std::string> accepted_response_ref_;            /**< Complete-response authority only. */
  std::optional<std::string> failure_class_;                    /**< Non-complete terminal classification only. */
  timestamp                  completed_at_;                     /**< Single terminal commitment time. */
};

/** @brief Authorized durable generalized-turn aggregate for later service projection. */
export struct agent_turn_aggregate {
  agent_turn                         turn_;        /**< Current logical turn authority. */
  std::vector<agent_turn_checkpoint> checkpoints_; /**< Accepted checkpoints in ordinal order. */
  std::vector<frozen_model_attempt>  attempts_;    /**< Attempts and immutable adapter snapshots in continuation order. */
};

/** @brief Request to compile one provider-neutral handoff from the current committed checkpoint. */
export struct compile_agent_turn_handoff_request {
  std::string   principal_;           /**< Authenticated owner of the turn context. */
  std::string   turn_id_;             /**< Generalized turn to compile. */
  std::string   input_checkpoint_id_; /**< Required current accepted checkpoint. */
  std::string   checkpoint_id_;       /**< Fresh handoff-checkpoint UUIDv7. */
  std::uint64_t expected_generation_; /**< Required current turn generation. */
  timestamp     created_at_;          /**< Deterministic checkpoint creation time. */
};

/** @brief Request to compile one terminal ordered tool-batch checkpoint from durable authority. */
export struct compile_agent_turn_tool_results_request {
  std::string   principal_;           /**< Authenticated owner of the turn context. */
  std::string   turn_id_;             /**< Generalized turn whose accepted calls are checkpointed. */
  std::string   checkpoint_id_;       /**< Fresh tool-results checkpoint UUIDv7. */
  std::uint64_t expected_generation_; /**< Required current turn generation. */
  timestamp     created_at_;          /**< Deterministic checkpoint creation time. */
};

/** @brief Typed repository for generalized turn admission, recovery boundaries, and state fencing. */
export class agent_turn_repository {
  database* _database;

public:
  /** @brief Attach to an open database. @param target Database that outlives this repository. */
  explicit agent_turn_repository(database& target) noexcept;

  /** @brief Atomically admit one turn and its authoritative input checkpoint. @param request Frozen lineage, budget, fences, and input checkpoint. @return Durable admitted turn or classified invariant error. */
  auto admit(const new_agent_turn_admission& request) -> std::expected<agent_turn, error>;

  /** @brief Append one validated gap-free checkpoint under the turn and live owning-run fences. @param request Turn, run-control, cancellation, and accepted-boundary authority. @return Durable appended checkpoint or stale/invariant error. */
  auto append_checkpoint(const append_agent_turn_checkpoint_request& request) -> std::expected<agent_turn_checkpoint, error>;

  /** @brief Compile exact terminal generalized calls in batch order from the current checkpoint authority. @param request Owner, turn generation, fresh checkpoint identity, and creation time. @return A canonical tool-results checkpoint ready for fenced append, or a bounded fail-closed error. */
  [[nodiscard]] auto compile_tool_results(const compile_agent_turn_tool_results_request& request) const
      -> std::expected<new_agent_turn_checkpoint, error>;

  /**
   * @brief Compile a portable handoff exclusively from the current committed authority.
   * @param request Owner, turn/checkpoint fences, fresh identity, and creation time.
   * @return An independently digest-validated handoff ready for append, or a bounded fail-closed error.
   */
  [[nodiscard]] auto compile_handoff(const compile_agent_turn_handoff_request& request) const
      -> std::expected<new_agent_turn_checkpoint, error>;

  /** @brief Atomically freeze one generalized attempt and complete adapter snapshot before dispatch. @param request Exact turn, route, checkpoint, and executable adapter interpretation. @return Frozen attempt or lineage/invariant error. */
  auto freeze_model_attempt(const freeze_model_attempt_adapter_request& request) -> std::expected<frozen_model_attempt, error>;

  /** @brief Validate a frozen generalized attempt and commit its dispatch fact before provider I/O. @param request Exact snapshot, request identity, and live generation fences. @return Running attempt with durable dispatch evidence, or an integrity/fence error. */
  auto dispatch_frozen_model_attempt(const dispatch_frozen_model_attempt_request& request) -> std::expected<model_attempt, error>;

  /** @brief Commit one legal non-terminal transition under all durable generation fences. @param request Expected and target state plus turn/run/cancellation fences. @return Updated turn or stale/illegal-state error. */
  auto transition(const agent_turn_transition& request) -> std::expected<agent_turn, error>;

  /** @brief Commit exactly one terminal outcome under all durable generation fences. @param request Terminal response or classified failure authority. @return Terminal turn or stale/conflicting replay error. */
  auto commit_terminal(const agent_turn_terminal_commit& request) -> std::expected<agent_turn, error>;

  /** @brief Read a complete aggregate through its context console owner. @param principal Authenticated owner principal. @param turn_id Logical turn identity. @param console_session_id Optional exact console authority required by a public request. @return Aggregate, empty for absent or unauthorized lineage, or a fail-closed store error. */
  [[nodiscard]] auto inspect(std::string_view principal, std::string_view turn_id,
                             std::optional<std::string_view> console_session_id = std::nullopt) const
      -> std::expected<std::optional<agent_turn_aggregate>, error>;
};

/** @brief Typed transactional access to trusted model registry and discovery state. */
export class model_registry_repository {
  database*             _database;
  mutable std::mutex    _hook_mutex;
  catalog_revision_hook _hook;

  auto notify_catalog_revision(std::uint64_t sequence) const -> void;

  auto record_failed_refresh_impl(const model_discovery_snapshot& snapshot, const rpc_request_identity* request)
      -> std::expected<model_discovery_snapshot, error>;
  auto activate_refresh_impl(const successful_model_refresh& refresh, const rpc_request_identity* request)
      -> std::expected<model_discovery_snapshot, error>;

public:
  /**
   * @brief Attach to an open database.
   * @param target Database that outlives this repository.
   * @param hook Optional post-commit model-catalog wake-up hint.
   */
  explicit model_registry_repository(database& target, catalog_revision_hook hook = {}) noexcept;

  /** @brief Idempotently insert immutable compiled registry entries. @param entries Complete entries to reconcile. @return Success, including exact replay, or a conflict/error. */
  auto reconcile(std::span<const model_registry_entry> entries) -> std::expected<void, error>;

  /** @brief Read trusted entries for one exact generation in fallback order. @param generation Registry generation. @return Matching entries ordered by priority and identity. */
  [[nodiscard]] auto registry_entries(std::string_view generation) const
      -> std::expected<std::vector<model_registry_entry>, error>;

  /** @brief Inspect a manual refresh request for exact durable replay. @param request Authenticated semantic request identity. @return Prior terminal snapshot, empty for a new identity, or a conflict/error. */
  [[nodiscard]] auto replay_refresh(const rpc_request_identity& request) const
      -> std::expected<std::optional<model_discovery_snapshot>, error>;

  /** @brief Atomically record a failed refresh and disable new admission. @param snapshot Terminal failed attempt. @return Success or a validation/persistence error. */
  auto record_failed_refresh(const model_discovery_snapshot& snapshot) -> std::expected<void, error>;

  /** @brief Atomically record a failed manual refresh, disable admission, and complete its request ledger row. @param snapshot Terminal failed attempt. @param request Authenticated semantic request identity. @return Committed or exactly replayed snapshot. */
  auto record_failed_refresh(const model_discovery_snapshot& snapshot, const rpc_request_identity& request)
      -> std::expected<model_discovery_snapshot, error>;

  /** @brief Atomically persist and activate one complete successful refresh. @param refresh Snapshot, inventory, generation, and routes. @return Success or a validation/persistence error. */
  auto activate_refresh(const successful_model_refresh& refresh) -> std::expected<void, error>;

  /** @brief Atomically activate a complete manual refresh and complete its request ledger row. @param refresh Complete qualified generation. @param request Authenticated semantic request identity. @return Committed or exactly replayed snapshot. */
  auto activate_refresh(const successful_model_refresh& refresh, const rpc_request_identity& request)
      -> std::expected<model_discovery_snapshot, error>;

  /** @brief Read the single currently active generation. @return Active generation or empty when admission is disabled. */
  [[nodiscard]] auto active_generation() const -> std::expected<std::optional<model_route_generation>, error>;

  /** @brief Read the immutable qualified generation for one successful snapshot. @param snapshot_id Discovery snapshot identity. @return Matching generation or empty for a failed/unknown snapshot. */
  [[nodiscard]] auto generation_for_snapshot(std::string_view snapshot_id) const
      -> std::expected<std::optional<model_route_generation>, error>;

  /** @brief Read deterministic routes for one generation. @param generation_id Qualified generation identity. @return Routes ordered by ordinal. */
  [[nodiscard]] auto qualified_routes(std::string_view generation_id) const
      -> std::expected<std::vector<model_qualified_route>, error>;

  /**
   * @brief Read the current owner-authorized console selection.
   * @param principal Authenticated console owner.
   * @param console_session_id Durable console identity.
   * @return Current selection or a classified authorization/store error.
   */
  [[nodiscard]] auto current_console_selection(std::string_view principal, std::string_view console_session_id) const
      -> std::expected<console_model_selection, error>;

  /**
   * @brief Append or exactly replay an owner-authorized revision-fenced selection.
   * @param selection Normalized selection mutation and expected revision.
   * @param request Authenticated durable request-ledger identity.
   * @return Committed or replayed selection, or a classified failure.
   */
  auto select_console_model(const select_console_model_request& selection, const rpc_request_identity& request)
      -> std::expected<console_model_selection, error>;

  /**
   * @brief Persist one complete immutable turn routing snapshot and candidate set atomically.
   * @param snapshot Frozen selection, generation, and ordered candidate lineage.
   * @return Success or a classified validation/persistence error.
   */
  auto create_turn_routing_snapshot(const console_turn_routing_snapshot& snapshot) -> std::expected<void, error>;

  /**
   * @brief Derive compatible ordered candidates from one immutable qualified generation.
   * @param generation_id Exact qualified route-generation identity.
   * @param requirements Frozen interactive route requirements.
   * @return Compatible candidates in stable qualified-route order.
   */
  [[nodiscard]] auto compatible_routes(std::string_view generation_id, const model_route_requirements& requirements) const
      -> std::expected<std::vector<console_turn_route_candidate>, error>;

  /**
   * @brief Read an immutable turn routing snapshot and its ordered candidates.
   * @param turn_id Owning durable console-turn identity.
   * @return Matching snapshot, empty when absent, or a classified store error.
   */
  [[nodiscard]] auto turn_routing_snapshot(std::string_view turn_id) const
      -> std::expected<std::optional<console_turn_routing_snapshot>, error>;

  /**
   * @brief Read a bounded exact-identity union catalog page.
   * @param page_size Maximum rows to return, from one through 256.
   * @param page_token Optional same-generation, same-snapshot continuation.
   * @param provider Optional exact provider filter bound into the continuation.
   * @param state Optional exact projected-state filter bound into the continuation.
   * @return Deterministic catalog page or a classified token/store error.
   */
  [[nodiscard]] auto catalog(std::size_t page_size, std::optional<std::string_view> page_token = std::nullopt,
                             std::optional<std::string_view>    provider = std::nullopt,
                             std::optional<model_catalog_state> state    = std::nullopt) const
      -> std::expected<model_catalog_page, error>;

  /**
   * @brief Explain one exact identity from the current union catalog.
   * @param provider Exact provider identity.
   * @param model Exact model identity.
   * @return Matching bounded projection, empty when absent, or a classified error.
   */
  [[nodiscard]] auto explain_model(std::string_view provider, std::string_view model) const
      -> std::expected<std::optional<model_catalog_explanation>, error>;

  /**
   * @brief Explain one exact identity with owner-authorized console evidence.
   * @param provider Exact provider identity.
   * @param model Exact model identity.
   * @param context Authenticated console scope and bounded history request.
   * @return Matching redacted projection, empty when absent, or a classified error.
   */
  [[nodiscard]] auto explain_model(std::string_view provider, std::string_view model,
                                   const model_catalog_explain_context& context) const
      -> std::expected<std::optional<model_catalog_explanation>, error>;

  /**
   * @brief Replay durable catalog revisions strictly after a cursor.
   * @param sequence Last durably reduced catalog sequence.
   * @param limit Maximum later revisions to return, from one through 1024.
   * @return Later revisions in ascending sequence order.
   */
  [[nodiscard]] auto catalog_revisions_after(std::uint64_t sequence, std::size_t limit) const
      -> std::expected<std::vector<model_catalog_revision>, error>;

  /**
   * @brief Read the highest committed catalog-revision sequence.
   *
   * `catalog_revisions_after` only reads strictly forward from a cursor, so a
   * replay-to-live follower cannot learn the current durable high-water at
   * subscribe time from it. This returns that high-water directly.
   *
   * @return Highest committed catalog-revision sequence, or zero when the
   *         catalog has no revision yet.
   */
  [[nodiscard]] auto latest_catalog_revision_sequence() const -> std::expected<std::uint64_t, error>;

  /**
   * @brief Read the committed catalog revision produced by one refresh snapshot.
   * @param snapshot_id Exact durable discovery snapshot identity.
   * @return Matching refresh revision, empty when absent, or a classified error.
   */
  [[nodiscard]] auto catalog_revision_for_snapshot(std::string_view snapshot_id) const
      -> std::expected<std::optional<model_catalog_revision>, error>;

  /** @brief Detach the post-commit model-catalog wake-up hook. */
  auto clear_catalog_revision_hook() noexcept -> void;
};

/** @brief One append-only redacted model request/response effect. */
export struct model_effect {
  std::string                id_;                  /**< Effect identity. */
  std::string                attempt_id_;          /**< Owning concrete attempt. */
  std::size_t                ordinal_;             /**< Gap-free attempt-local order. */
  model_effect_kind          kind_;                /**< Durable request/response fact. */
  std::optional<std::string> provider_request_id_; /**< Provider/proxy correlation identity. */
  std::optional<std::string> content_sha256_;      /**< Accepted response digest, never response content. */
  std::optional<std::string> finish_reason_;       /**< Provider-neutral terminal reason. */
  std::optional<std::string> failure_class_;       /**< Stable failure class without raw diagnostic. */
  timestamp                  created_at_;          /**< Durable observation time. */
};

/** @brief Atomic terminal effect, usage, and attempt transition. */
export struct finish_model_attempt_request {
  model_effect effect_; /**< Terminal redacted effect to append. */
  model_usage  usage_;  /**< Accounting bound to that effect. */
};

/** @brief One attempt with ordered effects and accounting. */
export struct inspected_model_attempt {
  model_attempt             attempt_; /**< Concrete attempt projection. */
  std::vector<model_effect> effects_; /**< Increasing append-only effects. */
  std::vector<model_usage>  usage_;   /**< Accounting records in effect order. */
};

/** @brief Generic durable execution projection for an `agent.run` activity. */
export struct agent_execution_state {
  std::string                          workflow_definition_id_;      /**< Immutable definition owning the activity's run. */
  std::uint64_t                        workflow_definition_version_; /**< Immutable owning definition version. */
  std::string                          workflow_policy_json_;        /**< Frozen policy of the owning definition. */
  std::optional<std::string>           activity_result_json_;        /**< Exact terminal activity checkpoint, when present. */
  std::optional<agent_session>         session_;                     /**< Logical model lifecycle, when admitted. */
  std::optional<agent_turn>            generalized_turn_;        /**< Current generalized turn, absent for legacy definitions. */
  std::vector<inspected_model_attempt> model_attempts_;          /**< Concrete attempts in exact order. */
  std::size_t                          consumed_model_tokens_{}; /**< Aggregated input plus output tokens. */
};

/** @brief Authorized durable terminal transcript outcome for a chat turn. */
export struct chat_terminal_outcome {
  console_turn_status          status_;         /**< Current or terminal turn projection. */
  std::optional<console_entry> response_entry_; /**< Authoritative committed assistant response. */
  std::optional<console_entry> notice_entry_;   /**< Authoritative terminal notice. */
};

/** @brief Complete authorized audit aggregate for one chat turn. */
export struct chat_agent_activity {
  std::string                id_;            /**< Durable activity identity. */
  std::string                run_id_;        /**< Scheduling workflow run. */
  std::string                command_key_;   /**< Stable chat agent command key. */
  std::string                activity_type_; /**< Registered `agent.run` type. */
  std::string                status_;        /**< Current durable activity state. */
  std::optional<std::string> result_json_;   /**< Authoritative terminal activity result. */
  std::optional<std::string> error_json_;    /**< Authoritative classified activity failure. */
};

/** @brief Complete authorized audit aggregate for one chat turn. */
export struct chat_lineage {
  console_turn                          turn_;                    /**< Console chat-turn projection. */
  console_entry                         input_entry_;             /**< Authoritative accepted user input. */
  workflow_run                          run_;                     /**< Authoritative workflow run. */
  chat_agent_activity                   agent_activity_;          /**< Durable `agent.run` activity. */
  std::optional<agent_context_snapshot> context_snapshot_;        /**< Immutable prompt-context evidence. */
  std::optional<agent_session>          agent_session_;           /**< Logical model lifecycle when started. */
  std::vector<inspected_model_attempt>  model_attempts_;          /**< Concrete attempts in exact order. */
  std::size_t                           consumed_model_tokens_{}; /**< Aggregated input plus output tokens. */
  chat_terminal_outcome                 outcome_;                 /**< Response, notice, or active state. */
  std::vector<std::string>              incomplete_links_;        /**< Expected lifecycle rows not yet present. */
};

/** @brief Non-suspending terminal-notice factory used by reconciliation. */
export using console_notice_factory = std::function<new_console_entry(const console_turn&, console_turn_status, timestamp)>;

/** @brief Typed transactional access to durable console state. */
export class console_repository {
  database* _database;

public:
  /** @brief Attach to an open database. @param target Database that outlives this repository. */
  explicit console_repository(database& target) noexcept;

  /**
   * @brief Create or replay a console session.
   * @param request Session input.
   * @param rpc_request Optional principal-scoped ledger identity.
   * @return Created or replayed session, or an error.
   */
  auto create_session(const new_console_session& request, std::optional<rpc_request_identity> rpc_request = std::nullopt)
      -> std::expected<console_session, error>;

  /** @brief Read an authorized session. @param principal Caller principal. @param id Session id. @return Visible session or empty. */
  [[nodiscard]] auto session(std::string_view principal, std::string_view id) const
      -> std::expected<std::optional<console_session>, error>;

  /** @brief List authorized sessions. @param principal Caller principal. @param include_closed Include terminal rows. @return Sessions or an error. */
  [[nodiscard]] auto sessions(std::string_view principal, bool include_closed = true) const
      -> std::expected<std::vector<console_session>, error>;

  /**
   * @brief Read a bounded authorized session page without an unbounded intermediate allocation.
   * @param principal Caller principal.
   * @param include_open Include open sessions.
   * @param include_closed Include closed sessions.
   * @param offset Ordered visible-row offset.
   * @param limit Maximum rows, from one through 101.
   * @return At most `limit` sessions or a classified error.
   */
  [[nodiscard]] auto sessions_page(std::string_view principal, bool include_open, bool include_closed, std::size_t offset,
                                   std::size_t limit) const -> std::expected<std::vector<console_session>, error>;

  /**
   * @brief Idempotently close a session without cancelling linked runs.
   * @param principal Caller principal.
   * @param id Session id.
   * @param closed_at Requested close time.
   * @param rpc_request Optional ledger identity.
   * @return Closed session, empty for absent or unauthorized targets, or an error.
   */
  auto close_session(std::string_view principal, std::string_view id, timestamp closed_at,
                     std::optional<rpc_request_identity> rpc_request = std::nullopt)
      -> std::expected<std::optional<console_session>, error>;

  /** @brief Append an authorized entry with writer-allocated sequence. @param principal Caller principal. @param request Entry input. @return Committed entry or an error. */
  auto append_entry(std::string_view principal, const new_console_entry& request) -> std::expected<console_entry, error>;

  /**
   * @brief Read one authorized committed entry by session and entry identity.
   * @param principal Caller principal.
   * @param session_id Authorized owning session.
   * @param entry_id Entry identifier.
   * @return Visible entry, empty for absent or unauthorized targets, or an error.
   */
  [[nodiscard]] auto entry(std::string_view principal, std::string_view session_id, std::string_view entry_id) const
      -> std::expected<std::optional<console_entry>, error>;

  /** @brief Read the turn associated with an input, response, or terminal-notice entry. @param entry_id Entry identity. @return Associated turn or empty. */
  [[nodiscard]] auto turn_for_entry(std::string_view entry_id) const -> std::expected<std::optional<console_turn>, error>;

  /** @brief Read every durable run link sourced by an entry. @param entry_id Source entry identity. @return Ordered links. */
  [[nodiscard]] auto run_links_for_entry(std::string_view entry_id) const -> std::expected<std::vector<console_run_link>, error>;

  /**
   * @brief Read one safe run projection through principal-owned console lineage.
   * @param principal Caller principal.
   * @param session_id Selected console session.
   * @param run_id Linked run identifier.
   * @return Projection, or empty for every absent or unauthorized target.
   */
  [[nodiscard]] auto linked_run(std::string_view principal, std::string_view session_id, std::string_view run_id) const
      -> std::expected<std::optional<console_linked_run>, error>;

  /**
   * @brief Prove that a workspace is authoritative for a linked run or is the console's active selection.
   * @param principal Caller principal.
   * @param session_id Selected console session.
   * @param run_id Linked run identifier.
   * @param workspace_id Workspace named by the caller.
   * @return True only for an owned console, its linked run, and an exact authoritative workspace.
   */
  [[nodiscard]] auto authorizes_workspace(std::string_view principal, std::string_view session_id, std::string_view run_id,
                                          std::string_view workspace_id) const -> std::expected<bool, error>;

  /**
   * @brief Summarize a run's console lineage without requiring the caller to name a session.
   *
   * Supports run-scoped authorization for operations whose request carries no
   * `console_session_id`: an identifier alone is never bearer authority
   * (ADR-0032), so a caller who names no console may still only reach runs
   * that no console claims, or runs claimed by a console it owns.
   *
   * @param principal Caller principal.
   * @param run_id Run identifier.
   * @return Lineage facts; both flags false for an unlinked or absent run.
   */
  [[nodiscard]] auto run_lineage(std::string_view principal, std::string_view run_id) const
      -> std::expected<console_run_lineage, error>;

  /**
   * @brief Read a bounded stable page of safe run projections linked to an authorized console.
   * @param principal Caller principal.
   * @param session_id Selected console session.
   * @param after_run_id Optional linked-run cursor boundary.
   * @param limit Maximum rows, from one through 101.
   * @return Ordered projections, empty for an absent or unauthorized console, or an error for an invalid cursor.
   */
  [[nodiscard]] auto linked_runs_page(std::string_view principal, std::string_view session_id,
                                      std::optional<std::string_view> after_run_id, std::size_t limit) const
      -> std::expected<std::vector<console_linked_run>, error>;

  /** @brief Link an existing run to an authorized session. @param principal Caller principal. @param request Link input. @return Committed or matching link. */
  auto link_run(std::string_view principal, const console_run_link& request) -> std::expected<console_run_link, error>;

  /**
   * @brief Atomically admit input, run, history, link, turn, optional frozen routing, and ledger outcome.
   * @param request Admission input.
   * @param rpc_request Required ledger identity.
   * @param routing_snapshot Optional complete interactive routing snapshot; required by new interactive admissions.
   * @return Created or replayed turn.
   */
  auto admit_turn(const console_turn_admission& request, const rpc_request_identity& rpc_request,
                  const console_turn_routing_snapshot* routing_snapshot = nullptr) -> std::expected<console_turn, error>;

  /**
   * @brief Replay a completed chat-turn admission without creating a ledger row.
   * @param rpc_request Principal-scoped ledger identity to inspect.
   * @param console_session_id Expected owning console session.
   * @return Replayed turn, empty when the request id is unused, or an error for conflicting/non-replayable reuse.
   */
  [[nodiscard]] auto replay_turn(const rpc_request_identity& rpc_request, std::string_view console_session_id) const
      -> std::expected<std::optional<console_turn>, error>;

  /**
   * @brief Atomically admit or replay a workflow-start command and linked work.
   * @param request Command entries and root workflow run.
   * @param rpc_request Required principal-scoped ledger identity.
   * @return Committed or replayed entries, run, and link, or an error.
   */
  auto admit_workflow(const console_workflow_admission& request, const rpc_request_identity& rpc_request)
      -> std::expected<console_workflow_admission_result, error>;

  /**
   * @brief Atomically admit or replay a transcript-only daemon command.
   * @param request Structured request and result entries.
   * @param rpc_request Required principal-scoped ledger identity.
   * @return Committed or replayed entries, or an error.
   */
  auto admit_command(const console_command_admission& request, const rpc_request_identity& rpc_request)
      -> std::expected<console_command_admission_result, error>;

  /**
   * @brief Replay a completed transcript-only command before executing its external adapter.
   * @param rpc_request Principal-scoped ledger identity to inspect.
   * @param console_session_id Expected owning console session.
   * @return Replayed entries, empty when unused, or the durable/conflicting outcome.
   */
  [[nodiscard]] auto replay_command(const rpc_request_identity& rpc_request, std::string_view console_session_id) const
      -> std::expected<std::optional<console_command_admission_result>, error>;

  /**
   * @brief Replay-protect a blank submission without transcript or workflow rows.
   * @param principal Caller principal.
   * @param session_id Authorized open session.
   * @param admitted_at Ledger admission time.
   * @param rpc_request Required principal-scoped ledger identity.
   * @return Success or an authorization, state, replay, or persistence error.
   */
  auto admit_noop(std::string_view principal, std::string_view session_id, timestamp admitted_at,
                  const rpc_request_identity& rpc_request) -> std::expected<void, error>;

  /** @brief Commit or replay a deterministic console mutation failure. @param rpc_request Authenticated operation identity. @param failure Stable redacted failure. @param completed_at Decision time. @return The durable failure as an error. */
  auto fail_request(const rpc_request_identity& rpc_request, const rpc_failure_outcome& failure, timestamp completed_at)
      -> std::expected<void, error>;

  /** @brief Commit or replay one final assistant response. @param request Response input. @return Completed turn or an error. */
  auto commit_response(const console_response_commit& request) -> std::expected<console_turn, error>;

  /**
   * @brief Commit or replay a response only after atomically proving its durable activity lineage.
   * @param request Running response activity, completed agent result, and transcript mutation.
   * @return Exact committed/replayed entry and completed turn.
   */
  auto commit_activity_response(const console_response_activity_commit& request)
      -> std::expected<console_response_activity_result, error>;

  /**
   * @brief Commit or replay one failed/cancelled outcome after proving the authoritative run is terminal.
   * @param request Terminal projection and optional durable notice.
   * @return Terminal turn or an error.
   */
  auto commit_terminal(const console_terminal_commit& request) -> std::expected<console_turn, error>;

  /**
   * @brief Read a bounded authorized page after a durable cursor.
   * @param principal Caller principal.
   * @param session_id Target session.
   * @param after_sequence Exclusive cursor.
   * @param limit Entry limit from one through 1000.
   * @return Session snapshot and committed entries.
   */
  [[nodiscard]] auto watch_page(std::string_view principal, std::string_view session_id, std::uint64_t after_sequence,
                                std::size_t limit) const -> std::expected<console_watch_page, error>;

  /** @brief Reconcile startup turn projections. @param now Reconciliation time. @param notice_factory Terminal notice factory. @return Reconciliation counts. */
  auto reconcile(timestamp now, console_notice_factory notice_factory) -> std::expected<console_reconciliation, error>;

  /**
   * @brief Compile or immutably replay authorized committed context for one `agent.run` activity.
   * @param request Principal, turn/activity lineage, compiler versions, and frozen limits.
   * @return Verified durable snapshot plus ephemeral authoritative content, or a fail-closed error.
   */
  auto prepare_agent_context(const prepare_agent_context_request& request) -> std::expected<prepared_agent_context, error>;

  /**
   * @brief Prove that the durable context snapshot schema is present and queryable.
   * @return Success only when both snapshot tables are available.
   */
  [[nodiscard]] auto agent_context_ready() const -> std::expected<void, error>;

  /** @brief Start or exactly replay one logical session after validating its activity/context lineage. @param request Session identity and frozen budgets. @return Created or matching session. */
  auto start_agent_session(const new_agent_session& request) -> std::expected<agent_session, error>;

  /** @brief Atomically admit or replay one session and resolve its tool snapshot from daemon-owned selected-workspace authority. @param request Session, principal, snapshot identity, and lowered limits. @return Session plus empty or exact read-tool snapshot. */
  auto admit_agent_session(const new_agent_admission& request) -> std::expected<admitted_agent_session, error>;

  /** @brief Atomically start the next concrete attempt and append its dispatch effect. @param request Resolved route and dispatch identities. @return Running attempt. */
  auto start_model_attempt(const start_model_attempt_request& request) -> std::expected<model_attempt, error>;

  /**
   * @brief Atomically append a terminal redacted effect and usage then close its running attempt.
   * @param request Terminal effect and accounting.
   * @param activity_result_json Optional exact owning-activity result checkpoint for a completed response effect.
   * @return Terminal attempt. A pre-dispatch request failure may be the first effect; all post-dispatch outcomes are second.
   */
  auto finish_model_attempt(const finish_model_attempt_request& request,
                            std::optional<std::string_view>     activity_result_json = std::nullopt)
      -> std::expected<model_attempt, error>;

  /** @brief Terminally complete a running logical session. @param session_id Session identity. @param status Completed, failed, or cancelled state. @param terminal_code Stable redacted code for failure/cancellation. @param completed_at Terminal time. @return Terminal session. */
  auto finish_agent_session(std::string_view session_id, agent_session_status status,
                            std::optional<std::string_view> terminal_code, timestamp completed_at)
      -> std::expected<agent_session, error>;

  /** @brief Inspect exact authorized chat lineage without exposing duplicated prompts, responses, or raw failures. @param principal Authorized console owner. @param turn_id Chat turn identity. @return Complete or explicitly incomplete lineage, empty when absent/unauthorized. */
  [[nodiscard]] auto inspect_chat_lineage(std::string_view principal, std::string_view turn_id) const
      -> std::expected<std::optional<chat_lineage>, error>;

  /**
   * @brief Inspect generic durable execution state by exact `agent.run` activity identity.
   * @param activity_id Agent activity identity.
   * @return Durable execution state, or empty when the activity has no agent session.
   */
  [[nodiscard]] auto inspect_agent_execution(std::string_view activity_id) const
      -> std::expected<std::optional<agent_execution_state>, error>;
};

/**
 * @brief Stable identity of the builtin `fake.echo` workflow definition every
 * daemon-initialized database seeds (product spec artifact 455, decision 661:
 * "a daemon-initialized database is a CLI precondition").
 *
 * The command-neutral source of this identity is `centurion.identity`; this
 * alias preserves the durable-store API used by repository callers.
 */
export constexpr std::string_view builtin_workflow_definition_id     = identity::builtin_workflow_definition_id;
export constexpr std::string_view builtin_workflow_definition_name   = "builtin.fake-echo";
export constexpr std::string_view builtin_workflow_definition_source = "fake.echo(input)";
export constexpr std::string_view builtin_workflow_definition_sha256 =
    "b14a1f3918e9c9ce468abdcd6d1e8423068b1ae79f54d4f3587a03c6da93ce6d";
export constexpr std::string_view builtin_workflow_definition_engine_version = "fake-1";

/**
 * @brief Idempotently seed the builtin `fake.echo` workflow definition.
 * @param workflows  Repository to seed; a pre-existing definition is left untouched.
 * @param created_at Creation timestamp recorded only when the definition does not yet exist.
 * @return Success (including the already-seeded case) or a classified store error.
 */
export auto ensure_builtin_workflow_definition(workflow_repository& workflows, timestamp created_at)
    -> std::expected<void, error>;

/** @brief Stable identity of the retained zero-tool builtin chat workflow version 1. */
export constexpr std::string_view interactive_chat_workflow_v1_definition_id =
    identity::interactive_chat_workflow_v1_definition_id;
/** @brief Frozen retained version of the zero-tool builtin chat workflow. */
export constexpr std::uint64_t interactive_chat_workflow_v1_version = 1;
/** @brief Frozen zero-tool defaults retained for builtin chat workflow version 1. */
export constexpr std::string_view interactive_chat_workflow_v1_default_policy =
    R"json({"auto_resume":true,"budget":{"max_duration_ms":120000,"max_model_attempts":3,"max_model_tokens":8192,"max_tool_calls":0},"model_profile":"interactive.chat.default","tool_capabilities":[]})json";
/** @brief Stable identity of retained read-tool builtin chat workflow version 2. */
export constexpr std::string_view interactive_chat_workflow_v2_definition_id =
    identity::interactive_chat_workflow_v2_definition_id;
/** @brief Frozen retained version of the read-tool builtin chat workflow. */
export constexpr std::uint64_t interactive_chat_workflow_v2_version = 2;
/** @brief Frozen read-tool defaults retained for builtin chat workflow version 2. */
export constexpr std::string_view interactive_chat_workflow_v2_default_policy =
    R"json({"auto_resume":true,"budget":{"max_duration_ms":120000,"max_model_attempts":3,"max_model_tokens":8192,"max_tool_calls":8},"model_profile":"interactive.chat.default","tool_capabilities":["filesystem.workspace.read"]})json";
/** @brief Stable identity selected for new generalized builtin chat workflow version 3 runs. */
export constexpr std::string_view interactive_chat_workflow_definition_id = identity::interactive_chat_workflow_v3_definition_id;
/** @brief Stable workflow lookup key shared by every chat-turn version. */
export constexpr std::string_view interactive_chat_workflow_name = "interactive.chat.turn";
/** @brief Frozen version selected for new builtin chat workflow runs. */
export constexpr std::uint64_t interactive_chat_workflow_version = 3;
/** @brief Stable command key for the chat workflow's durable agent activity. */
export constexpr std::string_view interactive_chat_agent_command_key = "interactive.chat.turn.agent";
/** @brief Registered activity type required for the chat workflow's durable agent step. */
export constexpr std::string_view interactive_chat_agent_activity_type = "agent.run";
/** @brief Stable command key for the chat workflow's response-commit activity. */
export constexpr std::string_view interactive_chat_response_command_key = "interactive.chat.turn.response";
/** @brief Registered activity type required to commit one console response. */
export constexpr std::string_view interactive_chat_response_activity_type = "console.response.commit";
/** @brief Exact deterministic Lua source shared by frozen `interactive.chat.turn` versions 1 and 2. */
export constexpr std::string_view interactive_chat_workflow_source = "local input = workflow.input()\n"
                                                                     "local agent_result = workflow.activity(\n"
                                                                     "  \"interactive.chat.turn.agent\",\n"
                                                                     "  \"agent.run\",\n"
                                                                     "  input\n"
                                                                     ")\n"
                                                                     "local response_result = workflow.activity(\n"
                                                                     "  \"interactive.chat.turn.response\",\n"
                                                                     "  \"console.response.commit\",\n"
                                                                     "  agent_result\n"
                                                                     ")\n"
                                                                     "workflow.complete(response_result)\n";
/** @brief SHA-256 of `interactive_chat_workflow_source`. */
export constexpr std::string_view interactive_chat_workflow_source_sha256 =
    "aed198afc277af8a442d4a8164912fec2be234a6b899e0216793178c250aa66a";
/** @brief Frozen host capabilities used to validate and audit chat workflow versions 1 and 2. */
export constexpr std::string_view interactive_chat_workflow_capabilities =
    R"json({"activities":[{"activity_type":"agent.run","command_key":"interactive.chat.turn.agent"},{"activity_type":"console.response.commit","command_key":"interactive.chat.turn.response"}],"host_api":"durable_v1"})json";
/** @brief Version-3 generalized defaults frozen below operator ceilings for each new chat turn. */
export constexpr std::string_view interactive_chat_workflow_default_policy =
    R"json({"agent_turn_record_version":2,"auto_resume":true,"budget":{"max_duration_ms":120000,"max_model_attempts":3,"max_model_tokens":8192,"max_tool_calls":8},"model_profile":"interactive.chat.default","tool_capabilities":["filesystem.workspace.read"]})json";

/**
 * @brief Idempotently register and verify builtin `interactive.chat.turn` versions 1 through 3.
 * @param workflows Repository containing immutable workflow definitions.
 * @param created_at Creation time used only on first registration.
 * @return Success when the exact frozen version exists, or a conflict/store error.
 */
export auto ensure_interactive_chat_workflow_definition(workflow_repository& workflows, timestamp created_at)
    -> std::expected<void, error>;

/** @brief Stable definition identity of retained console-bound workflow `agent.run` version 1. */
export constexpr std::string_view workflow_agent_run_v1_definition_id = identity::workflow_agent_run_definition_id;
/** @brief Frozen retained version of the console-bound generic agent workflow. */
export constexpr std::uint64_t workflow_agent_run_v1_version = 1;
/** @brief Frozen retained defaults of console-bound workflow agent version 1. */
export constexpr std::string_view workflow_agent_run_v1_default_policy =
    R"json({"auto_resume":true,"budget":{"max_duration_ms":60000,"max_model_attempts":2,"max_model_tokens":4096,"max_tool_calls":1},"model_profile":"interactive.chat.default","tool_capabilities":["filesystem.workspace.read"]})json";
/** @brief Stable definition identity selected for generalized console-bound workflow `agent.run` version 2. */
export constexpr std::string_view workflow_agent_run_definition_id = identity::workflow_agent_run_v2_definition_id;
/** @brief Stable workflow lookup key for the console-bound generic agent workflow. */
export constexpr std::string_view workflow_agent_run_name = "builtin.workflow-agent";
/** @brief Frozen first version of the console-bound generic agent workflow. */
export constexpr std::uint64_t workflow_agent_run_version = 2;

/** @brief Immutable logical routing profile owned by workflow-agent version 2. */
export constexpr std::string_view workflow_agent_run_model_profile = "workflow.agent.default";
/** @brief Stable command key for its sole durable agent activity. */
export constexpr std::string_view workflow_agent_run_command_key = "workflow.agent.run";
/** @brief Exact deterministic Lua source frozen for the console-bound generic agent workflow. */
export constexpr std::string_view workflow_agent_run_source = "local result = workflow.activity(\n"
                                                              "  \"workflow.agent.run\",\n"
                                                              "  \"agent.run\",\n"
                                                              "  workflow.input()\n"
                                                              ")\n"
                                                              "workflow.complete(result)\n";
/** @brief SHA-256 of `workflow_agent_run_source`. */
export constexpr std::string_view workflow_agent_run_source_sha256 =
    "1b89b8e961738419c3e26b2ec74683d95ed22d67a18f59425f655bc17242b447";
/** @brief Frozen host capabilities of the console-bound generic agent workflow. */
export constexpr std::string_view workflow_agent_run_capabilities =
    R"json({"activities":[{"activity_type":"agent.run","command_key":"workflow.agent.run"}],"host_api":"durable_v1"})json";
/** @brief Definition defaults frozen below the interactive-chat ceilings. */
export constexpr std::string_view workflow_agent_run_default_policy =
    R"json({"agent_turn_record_version":2,"auto_resume":true,"budget":{"max_duration_ms":60000,"max_model_attempts":2,"max_model_tokens":4096,"max_tool_calls":1},"model_profile":"workflow.agent.default","tool_capabilities":["filesystem.workspace.read"]})json";

/**
 * @brief Idempotently register and verify console-bound workflow `agent.run` versions 1 and 2.
 * @param workflows Repository containing immutable workflow definitions.
 * @param created_at Creation time used only on first registration.
 * @return Success when the exact frozen version exists, or a conflict/store error.
 */
export auto ensure_workflow_agent_run_definition(workflow_repository& workflows, timestamp created_at)
    -> std::expected<void, error>;

/** @brief External-effect safety class governing activity recovery. */
export enum class activity_effect {
  pure,         /**< No external effect; always safe to execute again. */
  idempotent,   /**< Repetition is safe under the activity idempotency key. */
  reconcilable, /**< Ambiguous execution requires a type-specific reconciler. */
  at_most_once, /**< Ambiguous execution must not be repeated automatically. */
  unsafe,       /**< Execution has no safe automatic recovery contract. */
};

/** @brief Durable lifecycle state of one logical activity. */
export enum class activity_status {
  pending,                 /**< Durable intent is ready to be claimed. */
  running,                 /**< Owned by one live lease generation. */
  waiting_retry,           /**< Waiting for a durable retry timestamp. */
  waiting_user,            /**< Waiting for explicit operator input. */
  completed,               /**< Successfully completed terminal state. */
  failed,                  /**< Permanently failed terminal state. */
  cancelled,               /**< Cancelled terminal state. */
  abandoned,               /**< Explicitly abandoned terminal state. */
  reconciliation_required, /**< Ambiguous effect requires reconciliation. */
};

/** @brief External dispatch progress recorded for one activity attempt. */
export enum class dispatch_state {
  not_dispatched, /**< No external dispatch has been attempted. */
  dispatched,     /**< Dispatch was attempted without acknowledgement. */
  acknowledged,   /**< The external target acknowledged dispatch. */
  ambiguous,      /**< Dispatch outcome cannot currently be determined. */
};

/** @brief Durable outcome state of one concrete activity attempt. */
export enum class attempt_status {
  running,   /**< Attempt currently owns the activity lease. */
  completed, /**< Attempt successfully completed. */
  failed,    /**< Attempt returned a classified failure. */
  cancelled, /**< Attempt was cancelled. */
  abandoned, /**< Attempt lease expired or its worker disappeared. */
};

/**
 * @brief Frozen implementation-contract tuple an activity was admitted under.
 *
 * Every field participates in identity: two tuples that differ anywhere describe two different
 * contracts, so installing a redefined implementation can never be mistaken for the contract an
 * already-persisted activity resolved.
 */
export struct activity_contract_identity {
  std::string     namespace_;                       /**< Owning integration namespace. */
  std::string     name_;                            /**< Activity name, unique within the namespace. */
  std::uint32_t   version_{1};                      /**< Monotonic contract version. */
  std::string     qualified_name_;                  /**< `namespace.name@version`, equal to the activity type. */
  std::string     input_schema_digest_;             /**< Lowercase hexadecimal accepted-input schema digest. */
  std::string     result_schema_digest_;            /**< Lowercase hexadecimal produced-result schema digest. */
  bool            result_nullable_{};               /**< Whether a null successful result is schema-valid. */
  activity_effect effect_{activity_effect::unsafe}; /**< Frozen external-effect safety class. */
  std::string     required_capabilities_json_;      /**< Canonical sorted JSON array of required capabilities. */
  std::size_t     max_concurrent_attempts_{1};      /**< Live handler-instance ceiling frozen at admission. */

  /**
   * @brief Compare every frozen contract field for exact equality.
   * @param other Contract identity compared against this one.
   * @return `true` when every field matches.
   */
  [[nodiscard]] auto operator==(const activity_contract_identity& other) const -> bool = default;
};

/** @brief Durable immutable contract row referenced by scheduled activities. */
export struct activity_contract {
  std::string                id_;            /**< Contract row identifier. */
  activity_contract_identity identity_;      /**< Frozen contract tuple. */
  timestamp                  recorded_at_{}; /**< First admission time of this exact tuple. */
};

/** @brief Request to record, or recover, one immutable activity contract row. */
export struct record_activity_contract_request {
  std::string                id_;            /**< Identifier used only when this exact tuple is new. */
  activity_contract_identity identity_;      /**< Frozen contract tuple. */
  timestamp                  recorded_at_{}; /**< Admission time used only on first record. */
};

/** @brief One persisted contract that no live implementation can currently resolve. */
export struct unavailable_activity_contract {
  activity_contract contract_;             /**< Persisted contract nothing currently implements. */
  std::size_t       blocked_activities_{}; /**< Non-terminal activities pinned to this contract. */
  std::size_t       blocked_runs_{};       /**< Distinct runs those activities belong to. */
};

/** @brief Current durable projection of one logical activity. */
export struct activity {
  std::string                id_;                         /**< Activity identifier. */
  std::string                run_id_;                     /**< Scheduling workflow run. */
  std::string                command_key_;                /**< Stable replay identity. */
  std::string                activity_type_;              /**< Registered activity type. */
  activity_effect            effect_;                     /**< External-effect safety class. */
  std::optional<std::string> idempotency_key_;            /**< External idempotency key, when supported. */
  std::string                reconciliation_policy_json_; /**< Frozen reconciliation policy as JSON. */
  std::string                late_result_policy_json_;    /**< Frozen late-result policy as JSON. */
  activity_status            status_;                     /**< Current durable lifecycle state. */
  std::string                input_json_;                 /**< Canonical activity input as JSON. */
  std::string                input_sha256_;               /**< Lowercase hexadecimal input digest. */
  std::optional<std::string> result_json_;                /**< Successful result as JSON. */
  std::optional<std::string> error_json_;                 /**< Latest classified error as JSON. */
  std::string                retry_policy_json_;          /**< Frozen retry policy as JSON. */
  std::optional<timestamp>   timeout_at_;                 /**< Overall activity deadline. */
  std::optional<timestamp>   next_attempt_at_;            /**< Earliest durable retry time. */
  std::optional<std::string> lease_owner_;                /**< Current worker identity. */
  std::optional<timestamp>   lease_expires_at_;           /**< Current lease deadline. */
  std::optional<timestamp>   heartbeat_at_;               /**< Latest accepted heartbeat. */
  std::uint64_t              lease_generation_;           /**< Monotonic ownership generation. */
  std::uint64_t              cancellation_generation_;    /**< Owning run fence captured at schedule time. */
  std::uint64_t              attempt_count_;              /**< Number of attempts started. */
  timestamp                  created_at_;                 /**< Durable intent creation time. */
  std::optional<timestamp>   started_at_;                 /**< First claim time. */
  std::optional<timestamp>   completed_at_;               /**< Terminal completion time. */
  std::optional<std::string> contract_id_;                /**< Pinned contract row; empty for legacy builtin activities. */
};

/** @brief Durable record of one concrete activity execution attempt. */
export struct activity_attempt {
  std::string                id_;               /**< Attempt identifier. */
  std::string                activity_id_;      /**< Parent activity identifier. */
  std::uint64_t              ordinal_;          /**< Monotonic attempt number. */
  std::string                worker_id_;        /**< Executing worker identity. */
  std::uint64_t              lease_generation_; /**< Activity generation claimed by this attempt. */
  dispatch_state             dispatch_;         /**< External dispatch progress. */
  attempt_status             status_;           /**< Current attempt outcome. */
  std::optional<std::string> error_class_;      /**< Stable classified failure, when present. */
  std::optional<std::string> error_message_;    /**< Redacted human-readable failure. */
  std::optional<timestamp>   retry_after_at_;   /**< Provider or engine retry time. */
  timestamp                  started_at_;       /**< Attempt start time. */
  std::optional<timestamp>   heartbeat_at_;     /**< Latest accepted heartbeat. */
  std::optional<timestamp>   completed_at_;     /**< Terminal attempt time. */
};

/** @brief Request to atomically schedule one sequential durable activity. */
export struct schedule_activity_request {
  std::string                id_;                         /**< New activity identifier. */
  std::string                run_id_;                     /**< Scheduling workflow run. */
  std::string                command_key_;                /**< Stable replay command key. */
  std::string                activity_type_;              /**< Registered activity type. */
  activity_effect            effect_;                     /**< External-effect safety class. */
  std::optional<std::string> idempotency_key_;            /**< External idempotency key, when supported. */
  std::string                reconciliation_policy_json_; /**< Frozen reconciliation policy as JSON. */
  std::string                late_result_policy_json_;    /**< Frozen late-result policy as JSON. */
  std::string                input_json_;                 /**< Canonical input as JSON. */
  std::string                input_sha256_;               /**< Lowercase hexadecimal input digest. */
  std::string                retry_policy_json_;          /**< Frozen retry policy as JSON. */
  std::optional<timestamp>   timeout_at_;                 /**< Optional overall deadline. */
  run_status                 expected_run_status_;        /**< Scheduling run state observed by the caller. */
  std::uint64_t              expected_run_sequence_;      /**< Latest run event observed by the caller. */
  std::string                event_id_;                   /**< `activity.scheduled` event identifier. */
  std::string                correlation_id_;             /**< Cross-run correlation identifier. */
  std::string                event_payload_json_;         /**< Versioned scheduled-event payload as JSON. */
  timestamp                  created_at_;                 /**< Shared activity and event creation time. */
  std::optional<std::string> contract_id_{};              /**< Pinned contract row; empty schedules a legacy builtin activity. */
};

/** @brief Worker request to claim the next eligible durable activity. */
export struct claim_activity_request {
  std::string                worker_id_;                    /**< Worker acquiring the lease. */
  std::string                attempt_id_;                   /**< Identifier for the new concrete attempt. */
  timestamp                  now_;                          /**< Claim decision time. */
  timestamp                  lease_expires_at_;             /**< Exclusive lease deadline. */
  std::optional<std::size_t> result_bytes_reservation_{};   /**< Bounded canonical result capacity for this attempt. */
  std::optional<std::size_t> evidence_bytes_reservation_{}; /**< Bounded canonical evidence capacity for this attempt. */
  std::optional<std::vector<std::string>>
      resolvable_contracts_{}; /**< Contract rows this worker can resolve; empty filter claims any contract. */
};

/** @brief Frozen or legacy-unbounded budget projection for one root workflow run. */
export struct run_resource_budget {
  std::string                  run_id_;                       /**< Root run owning the shared capacity. */
  std::string                  policy_fingerprint_;           /**< Redacted frozen-policy fingerprint. */
  bool                         legacy_unbounded_{};           /**< Whether this predates durable resource accounting. */
  std::optional<std::size_t>   input_bytes_ceiling_;          /**< Shared canonical input-byte ceiling. */
  std::optional<std::size_t>   result_bytes_ceiling_;         /**< Shared canonical result-byte ceiling. */
  std::optional<std::size_t>   evidence_bytes_ceiling_;       /**< Shared canonical evidence-byte ceiling. */
  std::optional<std::size_t>   activity_concurrency_ceiling_; /**< Shared live-reservation ceiling. */
  std::optional<std::size_t>   attempt_ceiling_;              /**< Shared admitted-attempt ceiling. */
  std::optional<timestamp>     run_deadline_at_;              /**< Absolute root-run admission deadline. */
  std::size_t                  input_bytes_used_{};           /**< Settled input-byte usage. */
  std::size_t                  result_bytes_used_{};          /**< Settled result-byte usage. */
  std::size_t                  evidence_bytes_used_{};        /**< Settled evidence-byte usage. */
  std::size_t                  settled_attempts_{};           /**< Number of fenced settlements. */
  std::optional<std::uint64_t> token_ceiling_{};              /**< Shared token ceiling (ADR-0070); absent is unbounded. */
  std::uint64_t                tokens_used_{};                /**< Settled token usage. */
};

/** @brief Durable per-attempt capacity retained through settlement or uncertainty. */
export struct activity_attempt_resource_reservation {
  std::string attempt_id_;                /**< Concrete attempt identity. */
  std::string run_id_;                    /**< Root run sharing this reservation. */
  std::size_t input_bytes_reserved_{};    /**< Canonical input bytes charged while pending. */
  std::size_t result_bytes_reserved_{};   /**< Canonical result bytes charged while pending. */
  std::size_t evidence_bytes_reserved_{}; /**< Canonical evidence bytes charged while pending. */
  std::string status_;                    /**< `reserved`, `settled`, or `uncertain`. */
  bool        overran_{};                 /**< Settled above its reservation: a proven outcome charged in full (decision 1154). */
};

/** @brief What a settled token reservation charged (ADR-0070). */
export enum class token_settlement_basis {
  reported,         /**< The vendor's own usage, from a trusted terminal object. */
  reserved_maximum, /**< No usage, and the process group is known gone: the reservation in full. */
};

/** @brief Tokens one provider attempt holds against its root run's ceiling (ADR-0070). */
export struct activity_attempt_token_reservation {
  std::string                           attempt_id_;        /**< Concrete attempt identity. */
  std::string                           run_id_;            /**< Root run whose ceiling it is charged against. */
  std::uint64_t                         tokens_reserved_{}; /**< Tokens held while unsettled. */
  std::string                           status_;            /**< `reserved`, `settled`, or `uncertain`. */
  std::optional<std::uint64_t>          tokens_used_;       /**< Charged tokens, once settled. */
  std::optional<token_settlement_basis> basis_;             /**< What the settlement charged, once settled. */
  bool                                  overran_{};         /**< A reported total above the reservation, charged in full. */
};

/** @brief The answer to a token reservation request. */
export enum class token_admission {
  unbounded, /**< The root run has no token ceiling: nothing is reserved. */
  reserved,  /**< The reservation fits and is held (or already was, for this attempt). */
  exhausted, /**< The reservation does not fit what the ceiling has left. */
};

/** @brief Reserve tokens for one attempt against its root run's ceiling. */
export struct token_reservation_request {
  std::string                  attempt_id_; /**< The attempt about to launch. */
  std::optional<std::uint64_t> requested_;  /**< `limits.token_limit`; absent reserves ceiling / activity concurrency. */
  timestamp                    at_;         /**< Reservation time. */
};

/** @brief Reservation outcome, with the amount held when one is. */
export struct token_reservation_result {
  token_admission admission_{token_admission::unbounded}; /**< What happened. */
  std::uint64_t   tokens_reserved_{};                     /**< The amount held, when reserved. */
};

/** @brief Settle one attempt's token reservation exactly once. */
export struct token_settlement_request {
  std::string            attempt_id_;    /**< Attempt whose reservation settles. */
  std::uint64_t          tokens_used_{}; /**< Tokens charged: the reported total, or the reservation for `reserved_maximum`. */
  token_settlement_basis basis_{};       /**< What is being charged. */
  std::string            evidence_json_; /**< Canonical evidence for the charge. */
  timestamp              settled_at_;    /**< Settlement time. */
};

/** @brief Activity and attempt atomically created by one successful claim. */
export struct activity_claim {
  activity                                             activity_;    /**< Claimed logical activity projection. */
  activity_attempt                                     attempt_;     /**< New concrete attempt record. */
  std::optional<activity_attempt_resource_reservation> reservation_; /**< Durable reservation, when the root is budgeted. */
};

/** @brief Authoritative bounded settlement of an uncertain concrete attempt. */
export struct reconcile_activity_resource_request {
  std::string attempt_id_;               /**< Attempt whose unknown consumption was externally verified. */
  std::size_t input_bytes_used_{};       /**< Verified canonical input consumption. */
  std::size_t result_bytes_used_{};      /**< Verified canonical result consumption. */
  std::size_t evidence_bytes_used_{};    /**< Verified canonical evidence consumption. */
  std::string completion_evidence_json_; /**< Canonical evidence for the authoritative finding. */
  timestamp   settled_at_;               /**< Authority observation time. */
};

/** @brief Fenced heartbeat request for one running activity attempt. */
export struct activity_heartbeat {
  std::string   activity_id_;      /**< Running activity identifier. */
  std::string   attempt_id_;       /**< Current attempt identifier. */
  std::string   worker_id_;        /**< Current lease owner. */
  std::uint64_t lease_generation_; /**< Current ownership generation. */
  timestamp     now_;              /**< Heartbeat observation time. */
  timestamp     lease_expires_at_; /**< Extended exclusive lease deadline. */
};

/** @brief Fenced update to one attempt's external dispatch progress. */
export struct activity_dispatch {
  std::string    activity_id_;      /**< Running activity identifier. */
  std::string    attempt_id_;       /**< Current attempt identifier. */
  std::string    worker_id_;        /**< Current lease owner. */
  std::uint64_t  lease_generation_; /**< Current ownership generation. */
  dispatch_state state_;            /**< New forward-only dispatch state. */
  timestamp      observed_at_;      /**< Dispatch observation time. */
};

/** @brief Fenced successful completion request for one activity attempt. */
export struct complete_activity_request {
  std::string   activity_id_;        /**< Running activity identifier. */
  std::string   attempt_id_;         /**< Current attempt identifier. */
  std::string   worker_id_;          /**< Current lease owner. */
  std::uint64_t lease_generation_;   /**< Current ownership generation. */
  std::string   result_json_;        /**< Successful activity result as JSON. */
  std::string   evidence_json_{};    /**< Canonical non-secret completion evidence. */
  std::string   event_id_;           /**< `activity.completed` event identifier. */
  std::string   correlation_id_;     /**< Cross-run correlation identifier. */
  std::string   event_payload_json_; /**< Versioned completed-event payload as JSON. */
  timestamp     completed_at_;       /**< Shared attempt, activity, and event completion time. */
};

/** @brief Fenced failed-attempt request with optional durable retry. */
export struct fail_activity_request {
  std::string                activity_id_;        /**< Running activity identifier. */
  std::string                attempt_id_;         /**< Current attempt identifier. */
  std::string                worker_id_;          /**< Current lease owner. */
  std::uint64_t              lease_generation_;   /**< Current ownership generation. */
  std::string                error_class_;        /**< Stable failure classification. */
  std::string                error_message_;      /**< Redacted human-readable failure. */
  std::string                error_json_;         /**< Canonical structured failure as JSON. */
  std::optional<std::string> timer_id_;           /**< Durable retry timer identifier. */
  std::optional<timestamp>   retry_at_;           /**< Requested retry time, when retryable. */
  std::string                event_id_;           /**< Failure-disposition event identifier. */
  std::string                correlation_id_;     /**< Cross-run correlation identifier. */
  std::string                event_payload_json_; /**< Versioned failure event payload as JSON. */
  timestamp                  failed_at_;          /**< Shared attempt and event failure time. */
  /**
   * Park the activity in `reconciliation_required` instead of asserting a terminal failure.
   *
   * A handler that already admitted an effect and then failed leaves an outcome nobody observed.
   * Recording that as `failed` would claim proof the runtime does not have and would hide a
   * surviving effect, so the caller sets this when the classified failure is real but the effect's
   * outcome is not. The classified failure stays durably inspectable either way; only the terminal
   * assertion and any automatic retry are withheld.
   *
   * The store honours this only where repeating the effect is unsafe (ADR-0046). A `pure` or
   * `idempotent` activity keeps its frozen contract that repetition is safe and is routed by the
   * ordinary retry rules, exactly as `recover_expired` returns one to `pending` on the same durable
   * shape; parking it here would make identical evidence resolve differently depending on whether
   * the worker returned or its host died.
   */
  bool unresolved_{};
};

/** @brief Authoritative request to cancel a non-terminal activity. */
export struct cancel_activity_request {
  std::string activity_id_;        /**< Activity to cancel. */
  std::string reason_;             /**< Operator or policy cancellation reason. */
  std::string event_id_;           /**< `activity.cancelled` event identifier. */
  std::string correlation_id_;     /**< Cross-run correlation identifier. */
  std::string event_payload_json_; /**< Versioned cancelled-event payload as JSON. */
  timestamp   cancelled_at_;       /**< Cancellation commit time. */
};

/** @brief Durable lifecycle state of a retry timer. */
export enum class timer_status {
  pending,   /**< Waiting for its UTC deadline. */
  fired,     /**< Deadline processed and activity made claimable. */
  cancelled, /**< Cancelled because the activity became terminal. */
};

/** @brief Durable retry timer associated with one activity. */
export struct durable_timer {
  std::string              id_;          /**< Timer identifier. */
  std::string              activity_id_; /**< Owning activity identifier. */
  timestamp                fire_at_;     /**< UTC deadline. */
  timer_status             status_;      /**< Current durable timer state. */
  timestamp                created_at_;  /**< Timer creation time. */
  std::optional<timestamp> fired_at_;    /**< Actual processing time. */
};

/** @brief Summary of expired leases reconciled by one recovery scan. */
export struct activity_recovery {
  std::size_t retryable_;               /**< Pure or idempotent activities returned to pending. */
  std::size_t reconciliation_required_; /**< Ambiguous effects stopped for reconciliation. */
  std::size_t proven_{};                /**< Expired attempts whose terminal evidence already proves an outcome. */
  std::size_t admitted_effects_{};      /**< Expired attempts that admitted an effect whose outcome is unknown. */
};

/**
 * @brief Classification of one published durable effect record (ADR-0045).
 *
 * An `intent` commits before its effect starts, which is what makes the absence of one a proof
 * that the effect never started. A `checkpoint` records live progress or process identity for an
 * already-admitted effect, and `evidence` records what that effect actually did.
 */
export enum class effect_record_kind {
  intent,     /**< Declares an effect that is about to start; commits before the effect. */
  checkpoint, /**< Records live progress or process identity for an admitted effect. */
  evidence,   /**< Records the observed outcome of an admitted effect. */
};

/** @brief Whether a published record admitted an effect or only documents a prior one. */
export enum class effect_record_disposition {
  admitted,    /**< Published under a current fence; may admit an effect. */
  documentary, /**< Published under an obsolete fence; documents a prior effect without reviving eligibility. */
};

/**
 * @brief Durable typed identity of a process started for one effect operation.
 *
 * A pid alone is never ownership. The start token separates a reused pid from the original
 * process, the group establishes process-tree ownership, and the record's operation key names the
 * operation the process was started for; ownership requires all of them to agree.
 */
export struct effect_process_identity {
  std::int64_t pid_{};         /**< Operating-system process identifier. */
  std::string  start_token_;   /**< Host-supplied token distinguishing a reused pid. */
  std::string  process_group_; /**< Process-tree ownership evidence. */

  /**
   * @brief Compare every identity component for exact equality.
   * @param other Identity compared against this one.
   * @return `true` when every component matches.
   */
  [[nodiscard]] auto operator==(const effect_process_identity& other) const -> bool = default;
};

/**
 * @brief Immutable durable record of one fenced extension effect operation.
 *
 * Identity is the owning attempt plus the caller-chosen operation key. Keys are attempt-scoped
 * rather than activity-scoped so a retry reusing the same logical key never inherits the previous
 * attempt's intent; cross-attempt reasoning belongs to the reconciler's activity-scoped read.
 */
export struct activity_effect_record {
  std::string                            id_;             /**< Effect record identifier. */
  std::string                            activity_id_;    /**< Owning logical activity. */
  std::string                            attempt_id_;     /**< Concrete publishing attempt. */
  std::string                            operation_key_;  /**< Caller-chosen key, unique within the attempt. */
  effect_record_kind                     kind_;           /**< Intent, checkpoint, or evidence. */
  std::string                            content_json_;   /**< Canonical non-secret record content as JSON. */
  std::string                            content_sha256_; /**< Lowercase hexadecimal digest of the canonical content. */
  std::uint64_t                          cancellation_generation_{}; /**< Run cancellation fence observed at publication. */
  std::uint64_t                          lease_generation_{};        /**< Ownership fence observed at publication. */
  effect_record_disposition              disposition_{};             /**< Whether the publication admitted an effect. */
  bool                                   terminal_{};        /**< Whether this evidence proves the effect's final outcome. */
  std::optional<effect_process_identity> process_identity_;  /**< Process identity, on a process-start checkpoint. */
  std::optional<std::string>             staged_object_key_; /**< Runtime-owned staging this record references. */
  timestamp                              published_at_{};    /**< Durable commit time. */

  /**
   * @brief Compare every published field for exact equality.
   * @param other Record compared against this one.
   * @return `true` when every field matches.
   */
  [[nodiscard]] auto operator==(const activity_effect_record& other) const -> bool = default;
};

/**
 * @brief Fenced request to publish one durable effect record.
 *
 * The two expected generations are compared against the owning activity. A current fence admits
 * the record; an obsolete fence refuses an `intent` or `checkpoint` and records `evidence` as
 * documentary, so late knowledge of a real effect is never discarded to keep the fence tidy.
 */
export struct publish_effect_record_request {
  std::string        id_;                                      /**< Identifier used only when this key is new. */
  std::string        activity_id_;                             /**< Owning logical activity. */
  std::string        attempt_id_;                              /**< Publishing attempt, which must belong to the activity. */
  std::string        operation_key_;                           /**< Caller-chosen key, unique within the attempt. */
  effect_record_kind kind_{};                                  /**< Intent, checkpoint, or evidence. */
  std::string        content_json_;                            /**< Canonical non-secret content as JSON. */
  std::string        content_sha256_;                          /**< Digest that must equal the canonical content's. */
  std::uint64_t      expected_cancellation_generation_{};      /**< Run cancellation fence the caller believes it holds. */
  std::uint64_t      expected_lease_generation_{};             /**< Ownership fence the caller believes it holds. */
  bool               terminal_{};                              /**< Only an `evidence` record may prove a final outcome. */
  std::optional<effect_process_identity> process_identity_{};  /**< Only a `checkpoint` may carry process identity. */
  std::optional<std::string>             staged_object_key_{}; /**< Runtime-owned staging this record references. */
  timestamp                              published_at_{};      /**< Publication time used only on first record. */
};

/** @brief Committed effect record plus whether the publication was an exact repeat. */
export struct published_effect_record {
  activity_effect_record record_;     /**< The durably committed record. */
  bool                   replayed_{}; /**< `true` when an identical record was already committed. */
};

/**
 * @brief Request to accept an outcome that committed evidence already proves (ADR-0045).
 *
 * This is the terminal half of reconciliation, and it is fenced on the activity being parked in
 * `reconciliation_required` rather than on holding a lease: the attempt that produced the proof no
 * longer owns one. Acceptance is deliberately narrow. It never repeats the effect, it refuses to
 * cross the owning run's cancellation fence, and it settles the attempt's retained `uncertain`
 * reservation in the same transaction, so proven capacity is charged exactly once no matter how
 * many times reconciliation runs.
 */
export struct accept_reconciled_outcome_request {
  std::string activity_id_;        /**< Activity parked in `reconciliation_required`. */
  std::string attempt_id_;         /**< Attempt whose terminal evidence proves the outcome. */
  std::string result_json_;        /**< Canonical proven result as JSON. */
  std::string evidence_json_{};    /**< Canonical non-secret evidence backing the acceptance. */
  std::string event_id_;           /**< `activity.completed` event identifier. */
  std::string correlation_id_;     /**< Cross-run correlation identifier. */
  std::string event_payload_json_; /**< Versioned completed-event payload as JSON. */
  timestamp   accepted_at_;        /**< Shared activity, reservation, and event acceptance time. */
};

/** @brief Immutable published-artifact classification (mirrors the schema `kind` check). */
export enum class artifact_kind {
  text,       /**< UTF-8 textual artifact. */
  binary,     /**< Opaque binary artifact. */
  structured, /**< Structured (for example JSON) artifact. */
};

/** @brief Durable staging lifecycle of one artifact upload (mirrors the schema `status` check). */
export enum class artifact_upload_status {
  staging,    /**< Accepting generation-fenced ordered chunks. */
  committing, /**< Generation-fenced publication in progress; a crash here is resolved by startup reconciliation. */
  committed,  /**< Terminal: exactly one immutable artifact was published. */
  aborted,    /**< Terminal: staging was cleaned up by an authorized abort. */
  expired,    /**< Terminal: staging exceeded its bounded TTL and was swept. */
  failed,     /**< Terminal: admission or verification failed closed. */
};

/** @brief Immutable declaration admitted when one upload is begun. */
export struct new_artifact_upload {
  std::string                id_;                 /**< New upload identifier (UUIDv7). */
  std::string                principal_;          /**< Authenticated principal that admitted the declaration. */
  std::string                console_session_id_; /**< Owned console proving lineage. */
  std::string                run_id_;             /**< Linked run the artifact belongs to. */
  std::optional<std::string> workspace_id_;       /**< Optional related workspace. */
  artifact_kind              kind_;               /**< Declared artifact classification. */
  std::string                media_type_;         /**< Declared media type. */
  std::uint64_t              declared_size_;      /**< Declared total content size in bytes. */
  std::string                declared_sha256_;    /**< Declared lowercase-hex content digest. */
  std::string                temp_object_key_;    /**< Confined daemon-owned opaque staging object key. */
  std::uint32_t              chunk_size_;         /**< Fixed transfer chunk size in bytes. */
  timestamp                  created_at_;         /**< Admission time. */
  timestamp                  expires_at_;         /**< Bounded staging TTL boundary. */
};

/** @brief Full durable projection of one artifact upload, including daemon-private staging fields. */
export struct artifact_upload {
  std::string                id_;                 /**< Upload identifier. */
  std::string                principal_;          /**< Admitting principal. */
  std::string                console_session_id_; /**< Console lineage. */
  std::string                run_id_;             /**< Linked run. */
  std::optional<std::string> workspace_id_;       /**< Optional related workspace. */
  artifact_kind              kind_;               /**< Declared classification. */
  std::string                media_type_;         /**< Declared media type. */
  std::uint64_t              declared_size_;      /**< Declared total size. */
  std::string                declared_sha256_;    /**< Declared content digest. */
  std::string                temp_object_key_;    /**< Confined staging object key (never exposed to peers). */
  artifact_upload_status     status_;             /**< Current staging state. */
  std::uint64_t              generation_;         /**< Monotonic fence generation. */
  std::uint64_t              committed_offset_;   /**< Last flushed durable offset. */
  std::uint32_t              chunk_size_;         /**< Fixed transfer chunk size. */
  std::optional<std::string> artifact_id_;        /**< Published artifact identity, set only when committed. */
  std::optional<std::string> commit_object_key_;  /**< Pre-allocated published-object identity recorded at `committing`; the
                                                     durable rename target reconciliation resolves. */
  timestamp created_at_;                          /**< Admission time. */
  timestamp updated_at_;                          /**< Latest projection update. */
  timestamp expires_at_;                          /**< Bounded staging TTL boundary. */
};

/** @brief Outcome of begin/commit-style upload writes coordinated through the RPC ledger. */
export struct artifact_upload_admission {
  artifact_upload upload_;     /**< Current durable upload projection. */
  bool            replayed_{}; /**< True when a prior identical request was replayed. */
};

/** @brief Immutable published-artifact authority written atomically at commit. */
export struct new_published_artifact {
  std::string                id_;             /**< New artifact identifier (UUIDv7). */
  std::string                run_id_;         /**< Owning run. */
  std::optional<std::string> workspace_id_;   /**< Optional related workspace. */
  artifact_kind              kind_;           /**< Artifact classification. */
  std::string                title_;          /**< Human-readable title. */
  std::string                storage_uri_;    /**< Confined daemon-private storage reference. */
  std::string                content_sha256_; /**< Verified lowercase-hex content digest. */
  std::uint64_t              byte_size_;      /**< Verified total size in bytes. */
  std::string                media_type_;     /**< Media type. */
  std::uint32_t              chunk_size_;     /**< Fixed transfer chunk size. */
  timestamp                  created_at_;     /**< Publication time. */
};

/** @brief Bounded immutable projection of one published artifact (no storage path or credential). */
export struct artifact_record {
  std::string                id_;                   /**< Artifact identifier. */
  std::string                run_id_;               /**< Owning run. */
  std::optional<std::string> workspace_id_;         /**< Optional related workspace. */
  artifact_kind              kind_;                 /**< Artifact classification. */
  std::string                media_type_;           /**< Media type. */
  std::uint64_t              byte_size_;            /**< Total size in bytes. */
  std::string                content_sha256_;       /**< Verified content digest. */
  std::uint32_t              chunk_size_;           /**< Fixed transfer chunk size. */
  std::string                storage_uri_;          /**< Confined daemon-private storage reference (never exposed to peers). */
  std::string                storage_class_;        /**< `inline`, `managed_file`, or `external`. */
  std::optional<std::string> inline_content_;       /**< Optional inline content for small textual artifacts. */
  std::optional<timestamp>   retention_expires_at_; /**< Optional retention boundary. */
  bool                       audit_hold_;           /**< Whether the artifact is on audit hold. */
  timestamp                  created_at_;           /**< Publication time. */
};

/**
 * @brief Durable artifact-transfer authority: confined staging, generation-fenced
 *        progress, atomic publication, and non-leaking authorized reads (ADR-0032).
 *
 * Authorization is proven inside each read/authorize query by joining the
 * upload or artifact's run through `console_run_links` to a console owned by the
 * caller, so a foreign or absent identifier is indistinguishable to the peer
 * (the same non-leaking projection `console_repository::linked_run` provides).
 * Startup reconciliation and generation-fenced TTL expiry are realized by
 * `pending_uploads`, `fail_upload`, and `expire_staging` together with the
 * `ArtifactService` reconciler; a published artifact stays governed by committed
 * retention and audit-hold policy and is never deleted by staging cleanup.
 */
export class artifact_repository {
  database* _database;

public:
  /** @brief Attach to an open database. @param target Database that must outlive this repository. */
  explicit artifact_repository(database& target) noexcept;

  /**
   * @brief Idempotently admit one immutable upload declaration through the RPC ledger.
   * @param request Immutable staging declaration.
   * @param identity Principal-scoped durable request identity.
   * @return Newly admitted or exactly replayed upload projection, or a classified error.
   */
  auto begin_upload(const new_artifact_upload& request, const rpc_request_identity& identity)
      -> std::expected<artifact_upload_admission, error>;

  /**
   * @brief Read one authorized upload projection through owned-console and linked-run lineage.
   * @param principal Caller principal.
   * @param console_session_id Console named by the caller.
   * @param upload_id Upload identifier.
   * @return Projection, or empty for every absent or unauthorized target.
   */
  [[nodiscard]] auto linked_upload(std::string_view principal, std::string_view console_session_id,
                                   std::string_view upload_id) const -> std::expected<std::optional<artifact_upload>, error>;

  /**
   * @brief Conditionally advance the durable committed offset under the current generation fence.
   * @param upload_id Upload identifier.
   * @param expected_generation Generation the caller flushed against.
   * @param new_offset New committed offset (must strictly advance and not exceed the declared size).
   * @param updated_at Update time.
   * @return Updated projection, or `conflict` when the fence or ordering does not hold.
   */
  auto advance_offset(std::string_view upload_id, std::uint64_t expected_generation, std::uint64_t new_offset,
                      timestamp updated_at) -> std::expected<artifact_upload, error>;

  /**
   * @brief Move a fully staged upload into the generation-fenced `committing` state.
   * @param upload_id Upload identifier.
   * @param expected_generation Generation the caller verified against.
   * @param commit_object_key Pre-allocated published-object identity durably recorded as the rename target.
   * @param updated_at Update time.
   * @return Updated projection, or `conflict`/`failed_precondition` when the fence or size does not hold.
   */
  auto begin_committing(std::string_view upload_id, std::uint64_t expected_generation, std::string_view commit_object_key,
                        timestamp updated_at) -> std::expected<artifact_upload, error>;

  /**
   * @brief Publish immutable artifact metadata and the terminal upload outcome in one writer transaction.
   * @param upload_id Committing upload identifier.
   * @param expected_generation Fenced generation.
   * @param artifact Immutable published artifact authority.
   * @param published_at Publication time.
   * @return The published artifact and terminal upload projection, or a classified error.
   * @note The filesystem atomic rename happens in the service BEFORE this call; this
   *       transaction never spans that filesystem work (ADR-0032).
   */
  auto publish(std::string_view upload_id, std::uint64_t expected_generation, const new_published_artifact& artifact,
               timestamp published_at) -> std::expected<artifact_upload_admission, error>;

  /**
   * @brief Idempotently win a generation fence and mark an upload aborted.
   * @param upload_id Upload identifier.
   * @param expected_generation Generation the caller fenced against.
   * @param updated_at Update time.
   * @return Terminal projection plus whether the abort was already achieved, or a classified error.
   */
  auto abort_upload(std::string_view upload_id, std::uint64_t expected_generation, timestamp updated_at)
      -> std::expected<artifact_upload_admission, error>;

  /**
   * @brief Enumerate every non-terminal (`staging` or `committing`) upload for startup reconciliation.
   *
   * This is a daemon-internal recovery read, not an authorized peer projection: it
   * returns the full durable staging fields (including `commit_object_key_`) for
   * every mid-flight upload so the reconciler can compare durable state with the
   * confined filesystem evidence. Rows are ordered by `id` for a deterministic scan.
   * @return Ordered non-terminal upload projections, or a classified error.
   */
  [[nodiscard]] auto pending_uploads() const -> std::expected<std::vector<artifact_upload>, error>;

  /**
   * @brief Fail-close one non-terminal upload under a generation fence when its staging evidence is missing or ambiguous.
   * @param upload_id Upload identifier.
   * @param expected_generation Generation the reconciler observed.
   * @param updated_at Update time.
   * @return Terminal `failed` projection, or `conflict` when the fence or non-terminal state does not hold.
   */
  auto fail_upload(std::string_view upload_id, std::uint64_t expected_generation, timestamp updated_at)
      -> std::expected<artifact_upload, error>;

  /**
   * @brief Win a conditional generation fence and mark one expired `staging` upload terminal.
   *
   * The update matches only while the row is still `staging`, its generation is
   * unchanged, and its bounded TTL boundary is at or before @p now, so it can never
   * race a concurrent commit that has already advanced the row to `committing`.
   * @param upload_id Upload identifier.
   * @param expected_generation Generation the sweep observed.
   * @param now Sweep time compared against the durable `expires_at` boundary.
   * @return Terminal `expired` projection, or `conflict` when the fence, state, or TTL predicate does not hold.
   */
  auto expire_staging(std::string_view upload_id, std::uint64_t expected_generation, timestamp now)
      -> std::expected<artifact_upload, error>;

  /**
   * @brief Read one authorized published-artifact projection through owned-console and linked-run lineage.
   * @param principal Caller principal.
   * @param console_session_id Console named by the caller.
   * @param artifact_id Artifact identifier.
   * @return Projection, or empty for every absent or unauthorized target.
   */
  [[nodiscard]] auto linked_artifact(std::string_view principal, std::string_view console_session_id,
                                     std::string_view artifact_id) const -> std::expected<std::optional<artifact_record>, error>;

  /**
   * @brief Read one bounded stable page of authorized artifact metadata.
   * @param principal Caller principal.
   * @param console_session_id Console named by the caller.
   * @param run_filter Optional run identifier the artifacts must belong to.
   * @param workspace_filter Optional workspace identifier the artifacts must reference.
   * @param kinds Optional classification allowlist; empty accepts every kind.
   * @param after_id Optional exclusive artifact-id cursor.
   * @param limit Maximum rows, from one through 101.
   * @return Ordered projections, or a classified error.
   */
  [[nodiscard]] auto linked_artifacts_page(std::string_view principal, std::string_view console_session_id,
                                           std::optional<std::string_view> run_filter,
                                           std::optional<std::string_view> workspace_filter, std::span<const artifact_kind> kinds,
                                           std::optional<std::string_view> after_id, std::size_t limit) const
      -> std::expected<std::vector<artifact_record>, error>;
};

/** @brief Typed durable scheduler operations for activities and attempts. */
export class activity_repository {
  database*          _database;
  mutable std::mutex _hook_mutex;
  event_hook         _hook;

public:
  /**
   * @brief Attach an activity repository to an open database.
   * @param target Database that must outlive this repository.
   * @param hook   Optional post-commit callback; invoked after each successful event append.
   */
  explicit activity_repository(database& target, event_hook hook = {}) noexcept;

  /**
   * @brief Atomically schedule an activity, event, and waiting run projection.
   * @param request Frozen activity intent and optimistic run expectations.
   * @return Scheduled activity, existing replay-equivalent activity, or a classified error.
   */
  auto schedule(const schedule_activity_request& request) -> std::expected<activity, error>;

  /**
   * @brief Record one immutable contract tuple, or recover the row that already froze it.
   *
   * Recording is idempotent on the whole frozen tuple: an identical resubmission returns the existing
   * row and its original identifier, while any differing field becomes a separate contract row rather
   * than redefining what an already-scheduled activity resolved.
   *
   * @param request Contract tuple plus the identifier and time used only on first record.
   * @return The durable contract row or a classified error.
   */
  auto record_contract(const record_activity_contract_request& request) -> std::expected<activity_contract, error>;

  /**
   * @brief Read one persisted contract row.
   * @param id Contract row identifier.
   * @return Matching contract, empty when absent, or a classified error.
   */
  [[nodiscard]] auto find_contract(std::string_view id) const -> std::expected<std::optional<activity_contract>, error>;

  /**
   * @brief Report persisted contracts that block non-terminal work because nothing can resolve them.
   *
   * This is a pure read: it reports what a host cannot currently dispatch without claiming, leasing,
   * or failing any activity, so inspection never produces an effect.
   *
   * @param resolvable_contract_ids Contract rows the caller's live registrations can resolve exactly.
   * @return Blocked contracts with their activity and run counts, or a classified error.
   */
  [[nodiscard]] auto unavailable_contracts(const std::vector<std::string>& resolvable_contract_ids) const
      -> std::expected<std::vector<unavailable_activity_contract>, error>;

  /**
   * @brief Atomically claim the oldest eligible activity and create its attempt.
   * @param request Worker, attempt, and lease timing values.
   * @return Claim, empty when no work is eligible, or a classified error.
   */
  auto claim_next(const claim_activity_request& request) -> std::expected<std::optional<activity_claim>, error>;

  /**
   * @brief Extend a running attempt lease under worker and generation fencing.
   * @param request Current ownership proof and new lease deadline.
   * @return Updated activity projection or a stale-ownership conflict.
   */
  auto heartbeat(const activity_heartbeat& request) -> std::expected<activity, error>;

  /**
   * @brief Record forward-only external dispatch progress under lease fencing.
   * @param request Current ownership proof and observed dispatch state.
   * @return Success or a stale-ownership or invalid-state error.
   */
  auto record_dispatch(const activity_dispatch& request) -> std::expected<void, error>;

  /**
   * @brief Atomically complete an attempt, activity, run projection, and event.
   * @param request Current ownership proof, result, and event values.
   * @return Completed activity projection or a stale-ownership conflict.
   */
  auto complete(const complete_activity_request& request) -> std::expected<activity, error>;

  /**
   * @brief Atomically fail an attempt and choose retry, reconciliation, or terminal failure.
   * @param request Current ownership proof, failure, optional retry, and event values.
   * @return Updated logical activity or a stale-ownership conflict.
   */
  auto fail(const fail_activity_request& request) -> std::expected<activity, error>;

  /**
   * @brief Atomically cancel an activity, active attempt, retry timer, run, and event.
   * @param request Activity identity, cancellation reason, and event values.
   * @return Cancelled activity or a terminal-state conflict.
   */
  auto cancel(const cancel_activity_request& request) -> std::expected<activity, error>;

  /**
   * @brief Fire every due retry timer and return its activity to pending.
   * @param now Timer scan time.
   * @return Number of timers atomically fired.
   */
  auto fire_due_timers(timestamp now) -> std::expected<std::size_t, error>;

  /**
   * @brief Reconcile all expired running leases according to effect class.
   * @param now Recovery scan time.
   * @return Counts returned to pending and stopped for reconciliation.
   */
  auto recover_expired(timestamp now) -> std::expected<activity_recovery, error>;

  /**
   * @brief Read activities parked awaiting reconciliation, oldest first.
   *
   * This is the durable-row-driven input to reconciliation; it claims, leases, and dispatches
   * nothing, so inspecting parked work can never restart an effect.
   *
   * @param limit Maximum activities returned.
   * @return Activities whose status is `reconciliation_required`.
   */
  [[nodiscard]] auto activities_requiring_reconciliation(std::size_t limit) const -> std::expected<std::vector<activity>, error>;

  /**
   * @brief Accept an outcome that committed evidence already proves, exactly once.
   *
   * The activity must be parked in `reconciliation_required` and its run must still be waiting for
   * it behind an unchanged cancellation fence, so a proof that arrives after cancellation can
   * neither resurrect the run nor overwrite a terminal outcome. A repeat of the same acceptance
   * observes the committed result instead of charging capacity twice.
   *
   * @param request Proven result, backing evidence, and acceptance event.
   * @return The accepted activity, or a classified conflict.
   */
  auto accept_reconciled_outcome(const accept_reconciled_outcome_request& request) -> std::expected<activity, error>;

  /** @brief Settle one uncertain reservation exactly once from authoritative usage evidence. */
  auto reconcile_resource(const reconcile_activity_resource_request& request) -> std::expected<void, error>;

  /**
   * @brief Publish one immutable durable effect record under the caller's generation fence.
   *
   * Publication is idempotent on identity and content: republishing an operation key with the same
   * kind, canonical content, and staging reference returns the committed row with `replayed_` set,
   * regardless of the fence, because returning an already-committed record admits nothing new.
   * Republishing that key with any different field is refused as a conflict.
   *
   * An obsolete generation refuses an `intent` or `checkpoint` — an expired fence must not admit a
   * new effect, and a checkpoint would assert ownership the publisher no longer holds — but records
   * `evidence` as `documentary`, which documents a prior effect without creating eligibility. This
   * call never completes, fails, or cancels an activity; terminal acceptance stays separately fenced.
   *
   * A terminal activity status refuses an `intent` or `checkpoint` on the same grounds (ADR-0046).
   * `cancel` moves neither generation, so without this a handler that outlived a direct cancel
   * would be told a brand-new effect is authorized on an activity nobody will accept a result for.
   * Evidence is still recorded, because a cancelled effect that really ran must stay visible.
   *
   * An attempt admits at most one operation: a second `intent` under a different operation key is
   * refused with `conflict`, which is what keeps the per-attempt effect disposition able to report
   * an unaccounted operation instead of masking it behind a sibling operation that resolved.
   *
   * @param request Record identity, canonical content, staging reference, and expected generations.
   * @return The committed record and whether it was an exact repeat, or a classified error.
   */
  auto publish_effect_record(const publish_effect_record_request& request) -> std::expected<published_effect_record, error>;

  /**
   * @brief Read every effect record published for one logical activity, across all its attempts.
   *
   * This is the recovery read: it is what lets a reconciler distinguish an attempt that never
   * admitted an intent from one that admitted an intent and then went silent.
   *
   * @param activity_id Owning activity identifier.
   * @return Records ordered by publication time then identifier, or a classified error.
   */
  [[nodiscard]] auto effect_records(std::string_view activity_id) const
      -> std::expected<std::vector<activity_effect_record>, error>;

  /**
   * @brief Read every effect record published by one concrete attempt.
   * @param attempt_id Publishing attempt identifier.
   * @return Records ordered by publication time then identifier, or a classified error.
   */
  [[nodiscard]] auto attempt_effect_records(std::string_view attempt_id) const
      -> std::expected<std::vector<activity_effect_record>, error>;

  /**
   * @brief Report which candidate staged objects no effect record references.
   *
   * Reclamation is reference-aware rather than age-based: staging named by any record is retained,
   * because evidence proving a completed effect must stay readable long after its attempt ended.
   * This is a pure read that deletes nothing; the caller owns the filesystem removal, exactly as
   * ADR-0032 keeps the atomic rename outside the store transaction.
   *
   * @param candidates Staged object keys the caller is considering reclaiming.
   * @return The unreferenced subset in ascending key order, or a classified error.
   */
  [[nodiscard]] auto reclaimable_staged_objects(const std::vector<std::string>& candidates) const
      -> std::expected<std::vector<std::string>, error>;

  /** @brief Read the frozen resource budget for a root run. */
  [[nodiscard]] auto resource_budget(std::string_view root_run_id) const
      -> std::expected<std::optional<run_resource_budget>, error>;

  /** @brief Read one attempt's durable resource reservation. */
  [[nodiscard]] auto resource_reservation(std::string_view attempt_id) const
      -> std::expected<std::optional<activity_attempt_resource_reservation>, error>;

  /**
   * @brief Reserve tokens for a provider attempt against its root run's ceiling (ADR-0070).
   *
   * One transaction: a run with no ceiling reserves nothing (`unbounded`); a
   * reservation is admitted only while settled usage, every unsettled
   * reservation of the run, and this request fit the ceiling, else
   * `exhausted` with nothing written. Idempotent per attempt: a repeat
   * returns the reservation already held.
   */
  auto reserve_tokens(const token_reservation_request& request) -> std::expected<token_reservation_result, error>;

  /**
   * @brief Settle an attempt's token reservation exactly once, charging the root run.
   *
   * A `reported` total above the reservation is charged in full and marked
   * `overran_`; a `reserved_maximum` settlement must charge exactly the
   * reservation. An identical repeat commits as a no-op; any other second
   * settlement is a conflict.
   */
  auto settle_tokens(const token_settlement_request& request) -> std::expected<void, error>;

  /** @brief Read one attempt's token reservation, when it has one. */
  [[nodiscard]] auto token_reservation(std::string_view attempt_id) const
      -> std::expected<std::optional<activity_attempt_token_reservation>, error>;

  /**
   * @brief Look up one activity projection by identifier.
   * @param id Activity identifier.
   * @return Matching activity, empty when absent, or a classified error.
   */
  [[nodiscard]] auto find(std::string_view id) const -> std::expected<std::optional<activity>, error>;

  /**
   * @brief Read concrete attempts for one logical activity.
   * @param activity_id Parent activity identifier.
   * @return Ordered attempts or a classified error.
   */
  [[nodiscard]] auto attempts(std::string_view activity_id) const -> std::expected<std::vector<activity_attempt>, error>;

  /**
   * @brief Read durable retry timers for one logical activity.
   * @param activity_id Parent activity identifier.
   * @return Ordered timers or a classified error.
   */
  [[nodiscard]] auto timers(std::string_view activity_id) const -> std::expected<std::vector<durable_timer>, error>;

  /**
   * @brief Detach the post-commit event hook.
   *
   * Prevents new invocations from starting: after this call returns, threads
   * that do not already hold a snapshot of the hook will not begin invoking it.
   * However, this call does NOT wait for in-flight invocations to complete.
   * Any thread that snapshotted the hook before clear_event_hook was called may
   * still invoke it after this returns.
   *
   * Thread-safe with respect to concurrent write operations: a per-repository
   * mutex serialises the snapshot copy in each commit path against this detach
   * call, so this is safe to call while commits are in flight on other threads.
   * Intended for use during shutdown before quiescing the notifier.
   */
  auto clear_event_hook() noexcept -> void;
};

/** @brief One immutable revision of one command policy entry. */
export struct command_policy {
  std::string   id_;            /**< Canonical UUIDv7 identity of this revision. */
  std::string   entry_name_;    /**< Policy entry this is a revision of. */
  std::uint64_t revision_{};    /**< Monotonic within the entry; for humans, not identity. */
  std::string   digest_;        /**< Lowercase SHA-256 of the frozen content; this IS the identity. */
  std::string   content_json_;  /**< The frozen entry, so a reader needs no configuration file. */
  timestamp     recorded_at_{}; /**< When this revision was first projected. */
};

/** @brief The result of projecting one policy entry. */
export struct projected_command_policy {
  command_policy policy_;        /**< The revision now in force for this entry. */
  bool           reprojected_{}; /**< True when an identical revision already existed. */
};

/**
 * @brief Durable projection of the validated startup command policy.
 *
 * A row is one REVISION of one entry, identified by the digest of its frozen
 * content and immutable once written. Re-projecting an unchanged policy
 * recovers the same row rather than minting a second, so a daemon restart with
 * unchanged configuration does not invent revisions; a changed policy under
 * the same name becomes a new revision, and executions keep pointing at the
 * one they ran under.
 *
 * That is what lets an audit prove what the rules WERE at the time rather than
 * what they are now.
 */
export class command_policy_repository {
  database* _database;

public:
  /** @brief Attach the repository to an open database. @param target Database that must outlive this repository. */
  explicit command_policy_repository(database& target) noexcept;

  /**
   * @brief Project one validated policy entry, idempotently on its content.
   * @param id Identity to use if this is a new revision.
   * @param entry_name Policy entry name.
   * @param content_json Frozen entry content.
   * @param digest Lowercase SHA-256 of that content.
   * @param recorded_at Projection time.
   * @return The revision in force and whether it already existed, or a store error.
   *
   * The revision number is assigned here rather than by the caller: it is the
   * next one for this entry, and a caller choosing it could reuse or skip.
   */
  auto project(std::string_view id, std::string_view entry_name, std::string_view content_json, std::string_view digest,
               timestamp recorded_at) -> std::expected<projected_command_policy, error>;

  /**
   * @brief Read the revision an execution names.
   * @param entry_name Policy entry name.
   * @param digest Digest recorded on the execution.
   * @return The revision, empty when none was ever projected, or a store error.
   */
  [[nodiscard]] auto find(std::string_view entry_name, std::string_view digest) const
      -> std::expected<std::optional<command_policy>, error>;

  /**
   * @brief Read the most recent revision of one entry.
   * @param entry_name Policy entry name.
   * @return The highest revision, empty when the entry has none, or a store error.
   */
  [[nodiscard]] auto current(std::string_view entry_name) const -> std::expected<std::optional<command_policy>, error>;
};

/** @brief What kind of child a supervised execution started (migration 0029). */
export enum class command_kind {
  command,        /**< A workflow's own command, run under a policy entry. */
  provider_agent, /**< A headless provider agent process. */
};

/** @brief How a supervised execution ended. */
export enum class command_terminal_class {
  completed,      /**< The child ran and exited successfully. */
  failed,         /**< The child ran and reported failure. */
  timed_out,      /**< The supervisor ended the child on its deadline. */
  spawn_failed,   /**< No child was ever started. */
  workspace_busy, /**< The workspace lease was held, so nothing ran. */
  cancelled,      /**< The child was ended by a cancellation. */
};

/**
 * @brief What network access a supervised command was admitted under.
 *
 * **This records authorization, not containment.** In the host-native
 * topology the child runs as the daemon's uid on the daemon's network
 * namespace, so `none` means no network capability was granted and none was
 * declared — not that the kernel would stop the command opening a socket.
 * Enforcement is policy-level here, in the same way ADR-0058's pinned working
 * directory is explicitly not a filesystem boundary. The value answers "was
 * this command supposed to reach the network", which is what an audit needs.
 */
export enum class network_access {
  none,     /**< No network capability declared or granted. The default. */
  outbound, /**< Outbound network declared as a required capability. */
};

/**
 * @brief The network posture a kind of command gets unless told otherwise.
 * @param kind What sort of child this is.
 * @return Its default posture.
 *
 * `command` is network-off by default (plan 983 task 5801): a workflow's own
 * command has no business reaching the network unless something says so.
 * `provider_agent` declares `outbound`, because reaching a model endpoint is
 * the whole point of that process.
 */
export [[nodiscard]] auto default_network_access(command_kind kind) noexcept -> network_access;

/** @brief The capability string a posture declares, empty when it declares none. */
export [[nodiscard]] auto network_capability(network_access access) noexcept -> std::string_view;

/** @brief The frozen description of one command, recorded before it runs. */
export struct command_execution_request {
  std::string                id_;                   /**< Canonical UUIDv7 execution identity. */
  std::string                activity_id_;          /**< Owning logical activity. */
  std::string                attempt_id_;           /**< Concrete attempt running it. */
  std::optional<std::string> workspace_id_;         /**< Workspace it runs in, when it runs in one. */
  command_kind               kind_{};               /**< Which kind of child this is. */
  std::string                policy_entry_name_;    /**< Policy entry it was admitted under. */
  std::string                policy_digest_;        /**< Lowercase SHA-256 of that frozen entry. */
  std::string                executable_path_;      /**< Absolute executable, never a searched name. */
  std::string                argument_digest_;      /**< Lowercase SHA-256 of the canonical argv. */
  std::string                intent_operation_key_; /**< Attempt-scoped intent this was admitted under. */
  /** Network posture this command was admitted under; authorization, not containment. */
  network_access network_access_{network_access::none};
  timestamp      started_at_{}; /**< When supervision began. */
  /** @brief The model a provider launch runs with, when it names one (migration 0037). */
  std::optional<std::string> model_{};
};

/**
 * @brief What recovery concluded about one execution.
 *
 * The same vocabulary reconciliation already uses for effects (ADR-0045/0046)
 * rather than a second one invented for this table. Two of these are PROOFS —
 * `resolved` that the effect happened, `no_effect_admitted` that it provably
 * never started — and the schema refuses to overwrite either. The other two
 * are states of not knowing, and a later reconciler may improve on them.
 */
export enum class recovery_resolution {
  no_effect_admitted, /**< No admitted intent; the command provably never started. */
  ambiguous_start,    /**< An intent committed and nothing was heard again. */
  unresolved,         /**< Progress was checkpointed but no outcome is proven. */
  resolved,           /**< Terminal evidence proves what the command did. */
};

/** @brief How a supervised execution ended, recorded when it does. */
export struct command_execution_outcome {
  command_terminal_class      terminal_class_{};       /**< Constrained terminal classification. */
  std::optional<std::int64_t> exit_status_;            /**< Status of a child that exited. */
  std::optional<std::int64_t> termination_signal_;     /**< Signal that ended a child. */
  std::optional<std::string>  transcript_artifact_id_; /**< Staged transcript, when captured. */
  std::optional<std::string>  usage_json_;             /**< Provider-reported usage, when any. */
  /** @brief Bytes KEPT from stdout, which is not what the command wrote when a ceiling applied. */
  std::size_t standard_output_bytes_{};
  /** @brief Bytes kept from stderr. */
  std::size_t standard_error_bytes_{};
  /**
   * @brief Whether the stdout ceiling was reached.
   *
   * Recorded rather than derived from the byte count: a count sitting exactly
   * at the ceiling cannot be told from a command that happened to stop there.
   */
  bool output_truncated_{};
  /** @brief Whether the stderr ceiling was reached. */
  bool      error_truncated_{};
  timestamp completed_at_{}; /**< When supervision ended. */
  /**
   * @brief The child ended, but a force termination could not confirm its
   *   process group gone (decision 1153).
   *
   * Recorded with the row's real terminal class, and the one ending that does
   * NOT release the workspace lease: a survivor may still be writing there.
   * Only `release_unconfirmed`, after the survivor check, gives it back.
   */
  bool termination_unconfirmed_{};
  /** @brief Key of the staged, unpublished transcript, when one was staged (migration 0037). */
  std::optional<std::string> transcript_staged_key_{};
};

/**
 * @brief One launch as run inspection reads it (decision 1157, task 6605).
 *
 * Classes and postures are their stored spellings: this is a read for
 * display and clients, not an input to anything that branches on them.
 */
export struct command_execution_record {
  std::string                 id_;                /**< Execution identity. */
  std::string                 activity_id_;       /**< Owning activity. */
  std::string                 attempt_id_;        /**< Attempt that launched it. */
  std::optional<std::string>  workspace_id_;      /**< Workspace it ran in, when it ran in one. */
  std::string                 kind_;              /**< `command` or `provider_agent`. */
  std::string                 policy_entry_name_; /**< Policy entry it was admitted under. */
  std::string                 policy_digest_;     /**< That revision's digest. */
  std::string                 executable_path_;   /**< Absolute executable. */
  std::string                 network_access_;    /**< Admitted network posture. */
  std::optional<std::string>  model_;             /**< Provider model, when named. */
  std::optional<std::string>  process_group_;  /**< The attempt's process-identity checkpoint group (ADR-0045), when published. */
  timestamp                   started_at_{};   /**< When supervision began. */
  std::optional<timestamp>    completed_at_;   /**< When it ended; absent while running. */
  std::optional<std::string>  terminal_class_; /**< How it ended; absent while running. */
  std::optional<std::int64_t> exit_status_;    /**< Exit status, when it exited. */
  std::optional<std::int64_t> termination_signal_;        /**< Signal, when one ended it. */
  std::uint64_t               standard_output_bytes_{};   /**< Stdout bytes kept. */
  std::uint64_t               standard_error_bytes_{};    /**< Stderr bytes kept. */
  bool                        output_truncated_{};        /**< Stdout hit its ceiling. */
  bool                        error_truncated_{};         /**< Stderr hit its ceiling. */
  bool                        termination_unconfirmed_{}; /**< Group not confirmed gone (ADR-0072). */
  std::optional<std::string>  usage_json_;                /**< Provider-reported usage, when any. */
  std::optional<std::string>  transcript_artifact_id_;    /**< Published transcript, when published. */
  std::optional<std::string>  transcript_staged_key_;     /**< Staged transcript key, when staged. */
};

/** @brief One workspace's current execution lease. */
export struct workspace_execution_lease {
  std::string workspace_id_;      /**< Leased workspace; at most one row exists per workspace. */
  std::string execution_id_;      /**< Execution holding it. */
  std::string owning_attempt_id_; /**< Attempt that owns it, and the reconciliation key. */
  timestamp   acquired_at_{};     /**< When it was taken. */
  timestamp   expires_at_{};      /**< Advisory bound on a waiter; never a licence to steal. */
};

/** @brief The result of asking to start one command. */
export struct command_admission {
  /**
   * @brief Whether the command may run.
   *
   * False means the workspace lease was held. The execution is already
   * recorded terminal as `workspace_busy` in that case, so a refusal is a
   * durable fact rather than something the caller must remember to write.
   */
  bool admitted_{};
  /** @brief The lease taken, present exactly when `admitted_` is true. */
  std::optional<workspace_execution_lease> lease_;
};

/**
 * @brief Durable ledger of supervised commands, and the per-workspace lease
 *        that serialises them (migration 0029, ADR-0058/ADR-0059).
 *
 * Two questions with different lifetimes are kept apart here. `begin` and
 * `finish` write history that outlives the process; the lease they take and
 * release answers whether a workspace is busy right now.
 *
 * Exclusivity is not this class's invariant to maintain: `workspace_id` is the
 * lease table's primary key, so a second holder cannot be inserted even if
 * this code is wrong about who holds one.
 *
 * This repository never waits. A caller that wants the frozen bounded wait
 * retries `begin` itself, because a store repository must not sleep while
 * holding a connection.
 */
export class command_execution_repository {
  database* _database;

public:
  /** @brief Attach the repository to an open database. @param target Database that must outlive this repository. */
  explicit command_execution_repository(database& target) noexcept;

  /**
   * @brief Record one command and take its workspace lease, atomically.
   * @param request The frozen description of the command.
   * @param lease_expires_at Advisory bound recorded on the lease.
   * @return Whether the command was admitted, or a classified store error.
   *
   * A command whose workspace lease is already held is NOT queued: it is
   * recorded terminal as `workspace_busy` and refused, because queueing turns a
   * bounded wait into an unbounded one. Both outcomes commit in one
   * transaction, so a crash can never leave a lease without its execution row
   * or an execution row that silently never took the lease it claims.
   *
   * A command with no workspace takes no lease and is always admitted.
   */
  auto begin(const command_execution_request& request, timestamp lease_expires_at) -> std::expected<command_admission, error>;

  /**
   * @brief Record how one command ended and release its lease, atomically.
   * @param execution_id Identity returned by `begin`.
   * @param outcome How supervision ended.
   * @return Nothing, or a classified store error.
   *
   * Release is not a separate step a caller can forget or a crash can skip
   * between: the same transaction that makes the execution terminal removes the
   * lease. Every terminal path — completion, deadline, cancellation, spawn
   * failure — therefore releases by construction rather than by discipline.
   * The one exception is `termination_unconfirmed_`, which records the ending
   * and keeps the lease for the survivor check (decision 1153).
   *
   * Finishing an already-terminal execution is refused with
   * `error_code::invalid_state`: an outcome is recorded once.
   */
  auto finish(std::string_view execution_id, const command_execution_outcome& outcome) -> std::expected<void, error>;

  /**
   * @brief Give back the lease an unconfirmed termination kept, once the survivor check has run.
   * @param execution_id A finished execution recorded `termination_unconfirmed`.
   * @return Nothing, or `invalid_state` for an execution that is still running,
   *   finished confirmed, or holds no lease any more.
   */
  auto release_unconfirmed(std::string_view execution_id) -> std::expected<void, error>;

  /**
   * @brief One page of a run's launches, oldest first (decision 1157).
   * @param run_id The run whose activities launched them.
   * @param after_id The last execution of the previous page; absent starts at the beginning.
   * @param limit At most this many rows.
   */
  [[nodiscard]] auto list_for_run(std::string_view run_id, std::optional<std::string_view> after_id, std::size_t limit) const
      -> std::expected<std::vector<command_execution_record>, error>;

  /**
   * @brief Read the lease one workspace currently holds.
   * @param workspace_id Workspace to inspect.
   * @return The lease, empty when the workspace is free, or a classified store error.
   *
   * An expired `expires_at` does NOT make this return empty. Expiry bounds how
   * long a caller waits; it is not evidence the holder is gone, and a daemon
   * that died holding a lease is resolved through the `opaque_effect`
   * reconciliation path keyed on `owning_attempt_id_`.
   */
  [[nodiscard]] auto lease_for(std::string_view workspace_id) const
      -> std::expected<std::optional<workspace_execution_lease>, error>;

  /**
   * @brief Read the terminal classification of one execution.
   * @param execution_id Execution identity.
   * @return The classification, empty while the execution is still running or
   *         absent, or a classified store error.
   */
  [[nodiscard]] auto terminal_class_of(std::string_view execution_id) const
      -> std::expected<std::optional<command_terminal_class>, error>;

  /**
   * @brief Read the network posture one execution was admitted under.
   * @param execution_id Execution identity.
   * @return The posture, empty when no such execution exists, or a classified store error.
   *
   * Recording it would be pointless if nothing could read it back: this is the
   * accessor an audit uses to answer whether a command was authorized to reach
   * the network. It does not answer whether it did.
   */
  [[nodiscard]] auto network_access_of(std::string_view execution_id) const
      -> std::expected<std::optional<network_access>, error>;

  /**
   * @brief Record what recovery concluded about one execution.
   * @param execution_id Execution identity.
   * @param resolution The conclusion.
   * @param resolved_at When it was reached.
   * @return Nothing, or a classified store error.
   *
   * A provisional conclusion may be refined. A PROOF — `resolved` or
   * `no_effect_admitted` — may not be replaced, because that would discard the
   * evidence which established it; the attempt is refused.
   */
  auto resolve_recovery(std::string_view execution_id, recovery_resolution resolution, timestamp resolved_at)
      -> std::expected<void, error>;

  /**
   * @brief Read what recovery concluded, if anything has.
   * @param execution_id Execution identity.
   * @return The conclusion, empty when no reconciler has looked yet or the
   *         execution does not exist, or a classified store error.
   *
   * Empty is deliberately NOT `no_effect_admitted`: "nobody has looked" and
   * "we proved nothing started" are different facts, and a reader conflating
   * them would act on a proof nobody made.
   */
  [[nodiscard]] auto recovery_resolution_of(std::string_view execution_id) const
      -> std::expected<std::optional<recovery_resolution>, error>;
};

} // namespace centurion::store
