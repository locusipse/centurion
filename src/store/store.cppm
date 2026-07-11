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

/** @brief Move-only owner of one configured SQLite connection. */
export class database {
  struct impl;
  std::unique_ptr<impl> _impl;

  explicit database(std::unique_ptr<impl> implementation);
  friend class migrator;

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

} // namespace centurion::store
