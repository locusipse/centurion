export module centurion.store;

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
};

/** @brief Classified error returned by the durable store API. */
export class error {
  error_code  _code;
  std::string _message;

public:
  /**
   * @brief Construct a classified store error.
   * @param code Stable failure classification.
   * @param message Human-readable diagnostic context.
   */
  error(error_code code, std::string message);

  /**
   * @brief Return the stable failure classification.
   * @return Store error code.
   */
  [[nodiscard]] auto code() const noexcept -> error_code;

  /**
   * @brief Return the human-readable diagnostic.
   * @return Message owned by this error.
   */
  [[nodiscard]] auto message() const noexcept -> std::string_view;
};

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

/** @brief Move-only owner of one configured SQLite connection. */
export class database {
  struct impl;
  std::unique_ptr<impl> _impl;

  explicit database(std::unique_ptr<impl> implementation);
  friend class migrator;
  friend class workflow_repository;
  friend class activity_repository;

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
  std::string                id_;                    /**< Run identifier. */
  std::string                definition_id_;         /**< Frozen definition-version identifier. */
  std::optional<std::string> parent_run_id_;         /**< Optional parent run. */
  std::string                root_run_id_;           /**< Root run in this execution tree. */
  std::optional<std::string> continued_from_run_id_; /**< Optional preceding history generation. */
  std::uint64_t              history_generation_;    /**< Generation within the root lineage. */
  std::optional<std::string> parent_command_key_;    /**< Parent command that created this run. */
  run_status                 status_;                /**< Current durable lifecycle state. */
  std::string                input_json_;            /**< Validated workflow input as JSON. */
  std::optional<std::string> result_json_;           /**< Terminal success result as JSON. */
  std::optional<std::string> error_json_;            /**< Terminal or suspension error as JSON. */
  std::string                policy_snapshot_json_;  /**< Immutable effective policy as JSON. */
  std::string                budget_snapshot_json_;  /**< Immutable effective budgets as JSON. */
  bool                       auto_resume_;           /**< Whether startup recovery may resume the run. */
  std::uint64_t              replay_count_;          /**< Completed deterministic replay evaluations. */
  std::uint64_t              resume_count_;          /**< Completed interruption recoveries. */
  std::uint64_t              last_event_sequence_;   /**< Latest committed history sequence. */
  std::optional<timestamp>   started_at_;            /**< First transition to running. */
  std::optional<timestamp>   suspended_at_;          /**< Most recent suspension time. */
  std::optional<timestamp>   completed_at_;          /**< Terminal transition time. */
  timestamp                  created_at_;            /**< Run creation time. */
  timestamp                  updated_at_;            /**< Latest projection update time. */
};

/** @brief One immutable event in a workflow run's ordered history. */
export struct workflow_event {
  std::string                id_;                 /**< Event identifier. */
  std::string                run_id_;             /**< Owning run identifier. */
  std::uint64_t              sequence_;           /**< Strictly increasing per-run sequence. */
  std::string                event_type_;         /**< Stable event discriminator. */
  std::optional<std::string> command_key_;        /**< Related deterministic command key. */
  std::optional<std::string> activity_id_;        /**< Related durable activity identifier. */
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
   * @brief Atomically create a pending run and its `workflow.started` event.
   * @param request Frozen run input and initial event metadata.
   * @param rpc_request Optional authenticated RPC identity whose replay decision
   *                    and terminal outcome share this transaction.
   * @param payload_factory Optional non-suspending payload builder invoked after
   *                        definition validation while the transaction is held.
   * @param deterministic_failure Optional canonical validation failure to commit
   *                              instead of creating domain rows.
   * @return Created projection or a classified store error.
   */
  auto create_run(const new_workflow_run& request, std::optional<rpc_request_identity> rpc_request = std::nullopt,
                  started_payload_factory            payload_factory       = {},
                  std::optional<rpc_failure_outcome> deterministic_failure = std::nullopt) -> std::expected<workflow_run, error>;

  /**
   * @brief Atomically transition a run and append the corresponding event.
   * @param request Optimistic state, sequence, projection, and event values.
   * @return Updated projection or a conflict, invalid-state, or store error.
   */
  auto transition_run(const run_transition& request) -> std::expected<workflow_run, error>;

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
 * @brief Stable identity of the builtin `fake.echo` workflow definition every
 * daemon-initialized database seeds (product spec artifact 455, decision 661:
 * "a daemon-initialized database is a CLI precondition").
 *
 * Single shared home for identifiers that previously had hand-synchronized
 * copies in `src/cmd/daemon/app.cpp`, `src/cmd/cli/ingress.cpp`, and their test
 * fixtures.
 */
export constexpr std::string_view builtin_workflow_definition_id     = "00000000-0000-7000-8000-0000000000f1";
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

/**
 * @brief Thread-safe generator of UUIDv7 identifiers.
 *
 * Shared bit-layout for every identifier producer in the process: 48-bit
 * millisecond timestamp, version nibble, 12 random bits, variant bits, and 62
 * further random bits. Previously duplicated between `src/cmd/daemon/app.cpp`'s
 * `uuid_v7_source` lambda and `src/cmd/cli/ingress.cpp`'s `generate_request_id()`.
 */
export class uuid_v7_source {
  std::mutex      _mutex;
  std::mt19937_64 _random;

public:
  /** @brief Seed the generator from `std::random_device`. */
  uuid_v7_source();

  /**
   * @brief Generate one fresh UUIDv7 identifier.
   * @return Lowercase hyphenated UUID text.
   */
  auto operator()() -> std::string;
};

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
  std::uint64_t              attempt_count_;              /**< Number of attempts started. */
  timestamp                  created_at_;                 /**< Durable intent creation time. */
  std::optional<timestamp>   started_at_;                 /**< First claim time. */
  std::optional<timestamp>   completed_at_;               /**< Terminal completion time. */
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
};

/** @brief Worker request to claim the next eligible durable activity. */
export struct claim_activity_request {
  std::string worker_id_;        /**< Worker acquiring the lease. */
  std::string attempt_id_;       /**< Identifier for the new concrete attempt. */
  timestamp   now_;              /**< Claim decision time. */
  timestamp   lease_expires_at_; /**< Exclusive lease deadline. */
};

/** @brief Activity and attempt atomically created by one successful claim. */
export struct activity_claim {
  activity         activity_; /**< Claimed logical activity projection. */
  activity_attempt attempt_;  /**< New concrete attempt record. */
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

} // namespace centurion::store
