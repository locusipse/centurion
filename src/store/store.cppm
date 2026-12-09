/// @file
/// @brief Centurion's own SQLite store (ADR-0084, ADR-0093): the file, its migration series and the plan records.
///
/// The store is a file of its own beside the engine's database. It has its own version table, `_centurion_migrations`,
/// and its own connection. Its rows name engine objects by identifier only: nothing here reads an engine table,
/// attaches the engine's file or calls the engine's migrator. A writer pre-creates an absent file at mode 0600; a
/// reader never creates one.
export module centurion.store;

import std;
import centurion.engine.error;
import centurion.engine.store.sqlite;

namespace centurion::store {

/// The version table of Centurion's migrations.
export inline constexpr std::string_view migrations_table = "_centurion_migrations";
/// The environment variable that names the store's file.
export inline constexpr std::string_view location_variable = "CENTURION_STORE";

/// Stable classification of store failures.
export enum class error_code {
  invalid_input,     ///< A record or an identifier breaks the bounds of its kind.
  record_conflict,   ///< A record already exists under its key with different content. Not retryable.
  store_unavailable, ///< The file cannot be created or opened, or no store is configured.
  version_skew,      ///< The file records a migration this binary does not know, or one it changed.
  migration_failed,  ///< A migration could not be applied.
  storage,           ///< SQLite rejected an operation.
};

/// The store's classified error.
export using error = engine::error::basic_error<error_code>;

/// A connection to Centurion's store.
export using database = engine::store::sqlite::database;

/// Where the store's file lives, from the engine's database path and the value of `CENTURION_STORE`: that value when it
/// is not empty, otherwise the engine file's directory plus its stem and `-store.db`. Both are made absolute. An engine
/// database of `:memory:` (or an empty path) with no `CENTURION_STORE` has no store.
/// @param engine_database The engine's database path, as the engine resolves it.
/// @param configured The value of `CENTURION_STORE`; empty when it is unset.
/// @return The path, or empty when the store is disabled.
export [[nodiscard]] auto location(std::filesystem::path const& engine_database, std::string_view configured)
    -> std::optional<std::filesystem::path>;

/// The store's location with `CENTURION_STORE` read from the process environment.
/// @param engine_database The engine's database path.
/// @return The path, or empty when the store is disabled.
export [[nodiscard]] auto environment_location(std::filesystem::path const& engine_database)
    -> std::optional<std::filesystem::path>;

/// The embedded migration scripts, `NNNN_name.up.sql` and `.down.sql`, in file-name order.
/// @return The scripts.
export [[nodiscard]] auto migration_files() -> std::span<engine::store::sqlite::migration_file const>;

/// Applies every pending migration to @p target and checks that all are applied. The engine's migrator reads the
/// applied versions outside its transaction, so two first openers of one file can both try version 1 and one fails; a
/// failed run is retried once, and accepted only when every migration then shows as applied. An applied version this
/// binary does not know, or one whose script changed, is `version_skew`: the file is left as it is.
/// @param target An open connection to the store.
/// @return Success, or `version_skew` or `migration_failed`.
export auto migrate(database& target) -> std::expected<void, error>;

/// Opens the store for writing, creating it when absent at mode 0600 (so its `-wal` and `-shm` files get 0600), and
/// migrates it.
/// @param path The file.
/// @return The connection, or `store_unavailable`, `version_skew` or `migration_failed`.
export [[nodiscard]] auto open_writer(std::filesystem::path const& path) -> std::expected<database, error>;

/// Opens an existing store and migrates it, since the engine's layer has no read-only open. A missing file is not an
/// error: nothing was recorded.
/// @param path The file.
/// @return The connection, empty when the file does not exist, or an error as `open_writer`.
export [[nodiscard]] auto open_reader(std::filesystem::path const& path) -> std::expected<std::optional<database>, error>;

/// The most steps in a plan.
export inline constexpr std::size_t max_steps = 12;
/// The most paths one step lists.
export inline constexpr std::size_t max_paths = 16;
/// The most checks one step runs.
export inline constexpr std::size_t max_checks = 4;
/// The most words in one check's argv.
export inline constexpr std::size_t max_argv = 16;

/// One check a plan step runs.
export struct plan_check {
  std::string              name_; ///< One line, 1 to 64 bytes.
  std::vector<std::string> argv_; ///< 1 to 16 words of 1 to 1024 bytes.
};

/// One step of a plan.
export struct plan_step {
  std::string              id_;             ///< 1 to 32 characters of a-z, 0-9, `_` and `-`; unique in the plan.
  std::string              title_;          ///< One line, 1 to 120 bytes.
  std::string              commit_message_; ///< One line, 1 to 100 bytes.
  std::vector<std::string> paths_;          ///< At most 16 relative paths of 1 to 256 bytes.
  std::vector<plan_check>  checks_;         ///< At most 4 checks.
  std::string              instructions_;   ///< 1 to 4000 bytes.
};

/// A plan: what a delivery run is to build, in order.
export struct plan {
  std::string            summary_; ///< 1 to 2000 bytes.
  std::vector<plan_step> steps_;   ///< 1 to 12 steps.
};

/// The most bytes of a plan's canonical serialization.
export inline constexpr std::size_t max_plan_bytes = 49152;

/// Checks a plan against the bounds above: sizes, UTF-8, no control characters, step identifiers unique, and the
/// canonical serialization within `max_plan_bytes`.
/// @param value The plan.
/// @return Success, or `invalid_input` naming the first problem.
export [[nodiscard]] auto validate(plan const& value) -> std::expected<void, error>;

/// The canonical serialization of a plan: compact JSON with fixed key order and the steps in position order. The
/// digest is taken over it.
/// @param value The plan.
/// @return The text.
export [[nodiscard]] auto canonical(plan const& value) -> std::string;

/// The SHA-256 of `canonical(value)`, in lowercase hexadecimal.
/// @param value The plan.
/// @return The digest.
export [[nodiscard]] auto digest(plan const& value) -> std::string;

/// What a write of a plan revision did.
export struct put_result {
  std::string sha256_;  ///< The digest of the stored plan.
  bool        created_; ///< `false` when the identical revision was already stored.
};

/// Records revision @p revision of a plan under @p run_id in one transaction. When the revision is absent it is
/// inserted. When it exists with the same digest nothing changes (rows and `recorded_at_ms` stay) and `created_` is
/// false. When it exists with another digest the write is refused as `record_conflict`.
/// @param target A connection from `open_writer`.
/// @param run_id The engine's root run identifier, opaque text.
/// @param writer_run_id The identifier of the run that made the write, opaque text.
/// @param revision The revision, from 1.
/// @param value The plan.
/// @return The digest and whether a row was written, or `invalid_input`, `record_conflict` or `storage`.
export [[nodiscard]] auto put_plan(database& target, std::string_view run_id, std::string_view writer_run_id,
                                   std::int64_t revision, plan const& value) -> std::expected<put_result, error>;

/// A plan revision as stored.
export struct stored_plan {
  std::string  run_id_;         ///< The root run it was recorded under.
  std::int64_t revision_;       ///< The revision.
  std::string  writer_run_id_;  ///< The run that wrote it.
  std::string  sha256_;         ///< The digest of the plan.
  std::int64_t recorded_at_ms_; ///< When it was first written, in milliseconds since the epoch.
  plan         content_;        ///< The summary and the steps in position order.
};

/// Reads a plan revision.
/// @param source An open connection to the store.
/// @param run_id The root run identifier.
/// @param revision The revision, or empty for the latest.
/// @return The plan, empty when there is none, or `storage`.
export [[nodiscard]] auto get_plan(database& source, std::string_view run_id, std::optional<std::int64_t> revision)
    -> std::expected<std::optional<stored_plan>, error>;

namespace detail {
/// The embedded scripts, defined in a generated unit.
/// @return The scripts.
[[nodiscard]] auto embedded_migration_files() -> std::span<engine::store::sqlite::migration_file const>;
} // namespace detail

} // namespace centurion::store
