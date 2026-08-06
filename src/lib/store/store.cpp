/**
 * @file
 * @brief Implements Centurion's SQLite schema, migrations, and durable repositories.
 *
 * The implementation owns transactional state transitions and replay fences for workflows, activities, consoles,
 * generalized turns, tools, models, artifacts, and workspaces consumed by workers and daemon services.
 * @see centurion.store
 * @see centurion.workflow
 */
module;

#include <sqlite3.h>

module centurion.store;

import centurion.crypto;
import std;

namespace centurion::store {
namespace {

struct loaded_migration {
  std::int64_t              version;
  std::string               description;
  std::filesystem::path     up_path;
  std::filesystem::path     down_path;
  std::string               up_sql;
  std::string               down_sql;
  std::array<std::byte, 48> checksum;
};

struct migration_pair {
  std::string                          description;
  std::optional<std::filesystem::path> up_path;
  std::optional<std::filesystem::path> down_path;
};

struct applied_migration {
  std::int64_t           version;
  std::string            description;
  bool                   success;
  std::vector<std::byte> checksum;
};

auto sqlite_error(sqlite3* connection, std::string_view context) -> error {
  const auto* message = connection == nullptr ? "unknown SQLite error" : sqlite3_errmsg(connection);
  return error(error_code::sqlite, std::format("{}: {}", context, message));
}

auto execute_sql(sqlite3* connection, std::string_view sql, std::string_view context) -> std::expected<void, error> {
  const std::string terminated_sql(sql);
  char*             message = nullptr;
  const auto        result  = sqlite3_exec(connection, terminated_sql.c_str(), nullptr, nullptr, &message);
  if (result == SQLITE_OK) {
    return {};
  }

  std::string diagnostic = message == nullptr ? sqlite3_errmsg(connection) : message;
  sqlite3_free(message);
  return std::unexpected(error(error_code::sqlite, std::format("{}: {}", context, diagnostic)));
}

constexpr auto is_lower_hex(char value) noexcept -> bool {
  return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
}

constexpr auto is_canonical_uuid_v7(std::string_view value) noexcept -> bool {
  if (value.size() != 36U || value[8] != '-' || value[13] != '-' || value[14] != '7' || value[18] != '-' ||
      (value[19] != '8' && value[19] != '9' && value[19] != 'a' && value[19] != 'b') || value[23] != '-') {
    return false;
  }
  for (std::size_t index = 0; index < value.size(); ++index) {
    if (index == 8U || index == 13U || index == 18U || index == 23U) {
      continue;
    }
    if (!is_lower_hex(value[index])) {
      return false;
    }
  }
  return true;
}

auto read_file(const std::filesystem::path& path) -> std::expected<std::string, error> {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return std::unexpected(error(error_code::io, std::format("cannot read migration {}", path.string())));
  }

  std::string contents(std::istreambuf_iterator<char>(stream), {});
  if (stream.bad()) {
    return std::unexpected(error(error_code::io, std::format("failed while reading migration {}", path.string())));
  }
  return contents;
}

auto migration_filename(const std::filesystem::path& path) -> std::expected<std::tuple<std::int64_t, std::string, bool>, error> {
  const auto                 filename    = path.filename().string();
  constexpr std::string_view up_suffix   = ".up.sql";
  constexpr std::string_view down_suffix = ".down.sql";

  bool             is_up  = false;
  std::string_view suffix = down_suffix;
  if (filename.ends_with(up_suffix)) {
    is_up  = true;
    suffix = up_suffix;
  } else if (!filename.ends_with(down_suffix)) {
    return std::unexpected(error(error_code::invalid_migration, std::format("unsupported migration filename {}", filename)));
  }

  const auto separator = filename.find('_');
  if (separator == std::string::npos || separator < 4U || separator + 1U >= filename.size() - suffix.size()) {
    return std::unexpected(
        error(error_code::invalid_migration, std::format("migration {} must match NNNN_name.{{up,down}}.sql", filename)));
  }

  std::int64_t version             = 0;
  const auto*  begin               = filename.data();
  const auto*  end                 = begin + separator;
  const auto [parsed, parse_error] = std::from_chars(begin, end, version);
  if (parse_error != std::errc{} || parsed != end || version <= 0) {
    return std::unexpected(error(error_code::invalid_migration, std::format("migration {} has an invalid version", filename)));
  }

  auto description = filename.substr(separator + 1U, filename.size() - separator - 1U - suffix.size());
  return std::tuple{version, std::move(description), is_up};
}

auto rollback(sqlite3* connection) noexcept -> void {
  sqlite3_exec(connection, "ROLLBACK", nullptr, nullptr, nullptr);
}

class statement {
  sqlite3_stmt* _value{};

public:
  statement() = default;
  ~statement() {
    sqlite3_finalize(_value);
  }
  statement(const statement&)                    = delete;
  auto operator=(const statement&) -> statement& = delete;

  auto prepare(sqlite3* connection, std::string_view sql) -> std::expected<void, error> {
    const std::string terminated_sql(sql);
    if (sqlite3_prepare_v2(connection, terminated_sql.c_str(), -1, &_value, nullptr) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "prepare SQL statement"));
    }
    return {};
  }

  [[nodiscard]] auto get() const noexcept -> sqlite3_stmt* {
    return _value;
  }
};

auto configure_journal(sqlite3* connection, bool in_memory) -> std::expected<void, error> {
  statement journal;
  if (auto prepared = journal.prepare(connection, "PRAGMA journal_mode = WAL"); !prepared) {
    return prepared;
  }
  if (sqlite3_step(journal.get()) != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "enable WAL journal mode"));
  }
  const auto* mode = reinterpret_cast<const char*>(sqlite3_column_text(journal.get(), 0));
  if (mode == nullptr || (!in_memory && std::string_view(mode) != "wal")) {
    return std::unexpected(error(error_code::sqlite, "SQLite did not enter WAL journal mode"));
  }
  return {};
}

auto ensure_migrations_table(sqlite3* connection) -> std::expected<void, error> {
  return execute_sql(connection, R"sql(
CREATE TABLE IF NOT EXISTS _sqlx_migrations (
    version BIGINT PRIMARY KEY,
    description TEXT NOT NULL,
    installed_on TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
    success BOOLEAN NOT NULL,
    checksum BLOB NOT NULL,
    execution_time BIGINT NOT NULL
);
)sql",
                     "create SQLx migration metadata");
}

auto read_applied(sqlite3* connection) -> std::expected<std::vector<applied_migration>, error> {
  statement query;
  if (auto prepared =
          query.prepare(connection, "SELECT version, description, success, checksum FROM _sqlx_migrations ORDER BY version");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }

  std::vector<applied_migration> applied;
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read SQLx migration metadata"));
    }

    const auto* description   = reinterpret_cast<const char*>(sqlite3_column_text(query.get(), 1));
    const auto* checksum      = static_cast<const std::byte*>(sqlite3_column_blob(query.get(), 3));
    const auto  checksum_size = sqlite3_column_bytes(query.get(), 3);
    if (description == nullptr || checksum == nullptr || checksum_size < 0) {
      return std::unexpected(error(error_code::sqlite, "SQLx migration metadata contains a null value"));
    }

    applied.push_back(applied_migration{
        .version     = sqlite3_column_int64(query.get(), 0),
        .description = description,
        .success     = sqlite3_column_int(query.get(), 2) != 0,
        .checksum    = std::vector<std::byte>(checksum, checksum + checksum_size),
    });
  }
  return applied;
}

auto find_migration(const std::vector<loaded_migration>& migrations, std::int64_t version) -> const loaded_migration* {
  const auto iterator = std::ranges::find(migrations, version, &loaded_migration::version);
  return iterator == migrations.end() ? nullptr : std::addressof(*iterator);
}

auto validate_applied(const std::vector<loaded_migration>& migrations, const std::vector<applied_migration>& applied)
    -> std::expected<void, error> {
  for (const auto& record : applied) {
    if (!record.success) {
      return std::unexpected(
          error(error_code::dirty_migration, std::format("migration {} is recorded as partially applied", record.version)));
    }
    const auto* migration = find_migration(migrations, record.version);
    if (migration == nullptr) {
      return std::unexpected(
          error(error_code::missing_migration, std::format("applied migration {} is missing from the source", record.version)));
    }
    if (record.checksum.size() != migration->checksum.size() || !std::ranges::equal(record.checksum, migration->checksum)) {
      return std::unexpected(error(error_code::checksum_mismatch,
                                   std::format("applied migration {} has a different SHA-384 checksum", record.version)));
    }
  }
  return {};
}

auto bind_metadata(sqlite3* connection, const loaded_migration& migration) -> std::expected<void, error> {
  statement insert;
  if (auto prepared = insert.prepare(connection, "INSERT INTO _sqlx_migrations "
                                                 "(version, description, success, checksum, execution_time) "
                                                 "VALUES (?1, ?2, TRUE, ?3, -1)");
      !prepared) {
    return prepared;
  }

  auto* value = insert.get();
  if (sqlite3_bind_int64(value, 1, migration.version) != SQLITE_OK ||
      sqlite3_bind_text(value, 2, migration.description.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK ||
      sqlite3_bind_blob(value, 3, migration.checksum.data(), static_cast<int>(migration.checksum.size()), SQLITE_TRANSIENT) !=
          SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind SQLx migration metadata"));
  }
  if (sqlite3_step(value) != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "insert SQLx migration metadata"));
  }
  return {};
}

auto update_execution_time(sqlite3* connection, std::int64_t version, std::chrono::nanoseconds elapsed)
    -> std::expected<void, error> {
  statement update;
  if (auto prepared = update.prepare(connection, "UPDATE _sqlx_migrations SET execution_time = ?1 WHERE version = ?2");
      !prepared) {
    return prepared;
  }
  if (sqlite3_bind_int64(update.get(), 1, elapsed.count()) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 2, version) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "update migration execution time"));
  }
  return {};
}

auto finalize_migration_foreign_keys(sqlite3* connection, std::string_view context) -> std::expected<void, error> {
  statement check;
  if (auto prepared = check.prepare(connection, "PRAGMA foreign_key_check"); !prepared) {
    return prepared;
  }
  const auto result = sqlite3_step(check.get());
  if (result == SQLITE_ROW) {
    const auto* table  = reinterpret_cast<const char*>(sqlite3_column_text(check.get(), 0));
    const auto* parent = reinterpret_cast<const char*>(sqlite3_column_text(check.get(), 2));
    return std::unexpected(error(error_code::invalid_migration,
                                 std::format("{} leaves an invalid foreign key from {} to {}", context,
                                             table == nullptr ? "<unknown>" : table, parent == nullptr ? "<unknown>" : parent)));
  }
  if (result != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, std::format("validate foreign keys after {}", context)));
  }
  return execute_sql(connection, "PRAGMA defer_foreign_keys = OFF",
                     std::format("clear transient deferred foreign keys after {}", context));
}

auto apply_one(sqlite3* connection, const loaded_migration& migration) -> std::expected<void, error> {
  const auto started = std::chrono::steady_clock::now();
  if (auto result = execute_sql(connection, "BEGIN IMMEDIATE", "begin migration transaction"); !result) {
    return result;
  }
  if (auto result = execute_sql(connection, migration.up_sql, std::format("execute migration {}", migration.version)); !result) {
    rollback(connection);
    return result;
  }
  if (auto result = finalize_migration_foreign_keys(connection, std::format("migration {}", migration.version)); !result) {
    rollback(connection);
    return result;
  }
  if (auto result = bind_metadata(connection, migration); !result) {
    rollback(connection);
    return result;
  }
  if (auto result = execute_sql(connection, "COMMIT", "commit migration transaction"); !result) {
    rollback(connection);
    return result;
  }
  return update_execution_time(connection, migration.version,
                               std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started));
}

auto revert_one(sqlite3* connection, const loaded_migration& migration) -> std::expected<void, error> {
  if (auto result = execute_sql(connection, "BEGIN IMMEDIATE", "begin revert transaction"); !result) {
    return result;
  }
  if (auto result = execute_sql(connection, migration.down_sql, std::format("revert migration {}", migration.version)); !result) {
    rollback(connection);
    return result;
  }
  if (auto result = finalize_migration_foreign_keys(connection, std::format("migration {} revert", migration.version)); !result) {
    rollback(connection);
    return result;
  }

  statement remove;
  if (auto prepared = remove.prepare(connection, "DELETE FROM _sqlx_migrations WHERE version = ?1"); !prepared) {
    rollback(connection);
    return prepared;
  }
  if (sqlite3_bind_int64(remove.get(), 1, migration.version) != SQLITE_OK || sqlite3_step(remove.get()) != SQLITE_DONE) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "delete SQLx migration metadata"));
  }
  if (auto result = execute_sql(connection, "COMMIT", "commit revert transaction"); !result) {
    rollback(connection);
    return result;
  }
  return {};
}

auto constraint_error(sqlite3* connection, std::string_view context) -> error {
  switch (sqlite3_extended_errcode(connection)) {
  case SQLITE_CONSTRAINT_PRIMARYKEY:
  case SQLITE_CONSTRAINT_UNIQUE:
    return error(error_code::already_exists, std::format("{}: {}", context, sqlite3_errmsg(connection)));
  case SQLITE_CONSTRAINT_TRIGGER:
    return error(error_code::conflict, std::format("{}: {}", context, sqlite3_errmsg(connection)));
  case SQLITE_CONSTRAINT_CHECK:
  case SQLITE_CONSTRAINT_FOREIGNKEY:
  case SQLITE_CONSTRAINT_NOTNULL:
    return error(error_code::invalid_data, std::format("{}: {}", context, sqlite3_errmsg(connection)));
  default:
    return sqlite_error(connection, context);
  }
}

auto bind_text(sqlite3* connection, sqlite3_stmt* target, int index, std::string_view value, std::string_view context)
    -> std::expected<void, error> {
  if (sqlite3_bind_text64(target, index, value.data(), value.size(), SQLITE_TRANSIENT, SQLITE_UTF8) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, context));
  }
  return {};
}

auto bind_optional_text(sqlite3* connection, sqlite3_stmt* target, int index, const std::optional<std::string>& value,
                        std::string_view context) -> std::expected<void, error> {
  if (value) {
    return bind_text(connection, target, index, *value, context);
  }
  if (sqlite3_bind_null(target, index) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, context));
  }
  return {};
}

auto sqlite_integer(std::uint64_t value, std::string_view field) -> std::expected<std::int64_t, error> {
  if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return std::unexpected(error(error_code::invalid_data, std::format("{} exceeds SQLite integer range", field)));
  }
  return static_cast<std::int64_t>(value);
}

auto to_milliseconds(timestamp value) noexcept -> std::int64_t {
  return value.time_since_epoch().count();
}

auto bind_optional_timestamp(sqlite3* connection, sqlite3_stmt* target, int index, const std::optional<timestamp>& value,
                             std::string_view context) -> std::expected<void, error> {
  const auto result = value ? sqlite3_bind_int64(target, index, to_milliseconds(*value)) : sqlite3_bind_null(target, index);
  if (result != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, context));
  }
  return {};
}

auto from_milliseconds(std::int64_t value) noexcept -> timestamp {
  return timestamp(std::chrono::milliseconds(value));
}

auto required_text(sqlite3_stmt* source, int column, std::string_view field) -> std::expected<std::string, error> {
  const auto* value = reinterpret_cast<const char*>(sqlite3_column_text(source, column));
  if (value == nullptr) {
    return std::unexpected(error(error_code::sqlite, std::format("{} unexpectedly contains NULL", field)));
  }
  return std::string(value, static_cast<std::size_t>(sqlite3_column_bytes(source, column)));
}

auto optional_text(sqlite3_stmt* source, int column) -> std::optional<std::string> {
  if (sqlite3_column_type(source, column) == SQLITE_NULL) {
    return std::nullopt;
  }
  const auto* value = reinterpret_cast<const char*>(sqlite3_column_text(source, column));
  if (value == nullptr) {
    return std::nullopt;
  }
  return std::string(value, static_cast<std::size_t>(sqlite3_column_bytes(source, column)));
}

auto origin_name(workflow_origin origin) noexcept -> std::string_view {
  switch (origin) {
  case workflow_origin::builtin:
    return "builtin";
  case workflow_origin::file:
    return "file";
  case workflow_origin::generated:
    return "generated";
  case workflow_origin::imported:
    return "imported";
  }
  std::unreachable();
}

auto parse_origin(std::string_view value) -> std::expected<workflow_origin, error> {
  if (value == "builtin") {
    return workflow_origin::builtin;
  }
  if (value == "file") {
    return workflow_origin::file;
  }
  if (value == "generated") {
    return workflow_origin::generated;
  }
  if (value == "imported") {
    return workflow_origin::imported;
  }
  return std::unexpected(error(error_code::sqlite, std::format("unknown workflow origin {}", value)));
}

auto status_name(run_status status) noexcept -> std::string_view {
  switch (status) {
  case run_status::pending:
    return "pending";
  case run_status::runnable:
    return "runnable";
  case run_status::running:
    return "running";
  case run_status::waiting_activity:
    return "waiting_activity";
  case run_status::waiting_retry:
    return "waiting_retry";
  case run_status::waiting_user:
    return "waiting_user";
  case run_status::paused:
    return "paused";
  case run_status::suspended:
    return "suspended";
  case run_status::completed:
    return "completed";
  case run_status::failed:
    return "failed";
  case run_status::cancelled:
    return "cancelled";
  case run_status::nondeterministic:
    return "nondeterministic";
  }
  std::unreachable();
}

auto parse_status(std::string_view value) -> std::expected<run_status, error> {
  constexpr std::array values{
      std::pair{std::string_view{"pending"}, run_status::pending},
      std::pair{std::string_view{"runnable"}, run_status::runnable},
      std::pair{std::string_view{"running"}, run_status::running},
      std::pair{std::string_view{"waiting_activity"}, run_status::waiting_activity},
      std::pair{std::string_view{"waiting_retry"}, run_status::waiting_retry},
      std::pair{std::string_view{"waiting_user"}, run_status::waiting_user},
      std::pair{std::string_view{"paused"}, run_status::paused},
      std::pair{std::string_view{"suspended"}, run_status::suspended},
      std::pair{std::string_view{"completed"}, run_status::completed},
      std::pair{std::string_view{"failed"}, run_status::failed},
      std::pair{std::string_view{"cancelled"}, run_status::cancelled},
      std::pair{std::string_view{"nondeterministic"}, run_status::nondeterministic},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end()) {
    return std::unexpected(error(error_code::sqlite, std::format("unknown workflow run status {}", value)));
  }
  return found->second;
}

auto control_intent_name(run_control_intent intent) noexcept -> std::string_view {
  return intent == run_control_intent::pause ? "pause" : "cancel";
}

auto parse_control_intent(std::string_view value) -> std::expected<run_control_intent, error> {
  if (value == "pause")
    return run_control_intent::pause;
  if (value == "cancel")
    return run_control_intent::cancel;
  return std::unexpected(error(error_code::sqlite, std::format("unknown workflow run control intent {}", value)));
}

auto is_terminal(run_status status) noexcept -> bool {
  return status == run_status::completed || status == run_status::failed || status == run_status::cancelled ||
         status == run_status::nondeterministic;
}

auto transition_allowed(run_status from, run_status to) noexcept -> bool {
  if (is_terminal(from) || from == to || to == run_status::pending) {
    return false;
  }
  switch (from) {
  case run_status::pending:
    return to == run_status::runnable || to == run_status::cancelled;
  case run_status::runnable:
    return to == run_status::running || to == run_status::paused || to == run_status::cancelled;
  case run_status::running:
    return to == run_status::waiting_activity || to == run_status::waiting_retry || to == run_status::waiting_user ||
           to == run_status::paused || to == run_status::suspended || is_terminal(to);
  case run_status::waiting_activity:
    return to == run_status::runnable || to == run_status::paused || to == run_status::suspended || to == run_status::failed ||
           to == run_status::cancelled;
  case run_status::waiting_retry:
  case run_status::waiting_user:
    return to == run_status::runnable || to == run_status::paused || to == run_status::cancelled;
  case run_status::paused:
    return to == run_status::runnable || to == run_status::cancelled;
  case run_status::suspended:
    return to == run_status::runnable || to == run_status::failed || to == run_status::cancelled;
  case run_status::completed:
  case run_status::failed:
  case run_status::cancelled:
  case run_status::nondeterministic:
    return false;
  }
  std::unreachable();
}

auto read_definition_row(sqlite3_stmt* row) -> std::expected<workflow_definition, error> {
  auto id                  = required_text(row, 0, "workflow_definitions.id");
  auto name                = required_text(row, 1, "workflow_definitions.name");
  auto source              = required_text(row, 3, "workflow_definitions.source");
  auto source_sha256       = required_text(row, 4, "workflow_definitions.source_sha256");
  auto lua_version         = required_text(row, 5, "workflow_definitions.lua_version");
  auto engine_version      = required_text(row, 6, "workflow_definitions.engine_version");
  auto capabilities_json   = required_text(row, 7, "workflow_definitions.capabilities_json");
  auto default_policy_json = required_text(row, 8, "workflow_definitions.default_policy_json");
  auto origin              = required_text(row, 9, "workflow_definitions.origin");
  if (!id || !name || !source || !source_sha256 || !lua_version || !engine_version || !capabilities_json ||
      !default_policy_json || !origin) {
    return std::unexpected(error(error_code::sqlite, "workflow definition row is malformed"));
  }
  auto parsed_origin = parse_origin(*origin);
  if (!parsed_origin) {
    return std::unexpected(std::move(parsed_origin.error()));
  }
  return workflow_definition{
      .id_                    = std::move(*id),
      .name_                  = std::move(*name),
      .version_               = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
      .source_                = std::move(*source),
      .source_sha256_         = std::move(*source_sha256),
      .lua_version_           = std::move(*lua_version),
      .engine_version_        = std::move(*engine_version),
      .capabilities_json_     = std::move(*capabilities_json),
      .default_policy_json_   = std::move(*default_policy_json),
      .origin_                = *parsed_origin,
      .created_by_session_id_ = optional_text(row, 10),
      .created_at_            = from_milliseconds(sqlite3_column_int64(row, 11)),
  };
}

auto read_definition_summary_row(sqlite3_stmt* row) -> std::expected<workflow_definition_summary, error> {
  auto id             = required_text(row, 0, "workflow_definitions.id");
  auto name           = required_text(row, 1, "workflow_definitions.name");
  auto source_sha256  = required_text(row, 3, "workflow_definitions.source_sha256");
  auto lua_version    = required_text(row, 4, "workflow_definitions.lua_version");
  auto engine_version = required_text(row, 5, "workflow_definitions.engine_version");
  auto origin         = required_text(row, 6, "workflow_definitions.origin");
  if (!id || !name || !source_sha256 || !lua_version || !engine_version || !origin) {
    return std::unexpected(error(error_code::sqlite, "workflow definition summary row is malformed"));
  }
  auto parsed_origin = parse_origin(*origin);
  if (!parsed_origin) {
    return std::unexpected(std::move(parsed_origin.error()));
  }
  return workflow_definition_summary{
      .id_             = std::move(*id),
      .name_           = std::move(*name),
      .version_        = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
      .source_sha256_  = std::move(*source_sha256),
      .lua_version_    = std::move(*lua_version),
      .engine_version_ = std::move(*engine_version),
      .origin_         = *parsed_origin,
      .created_at_     = from_milliseconds(sqlite3_column_int64(row, 7)),
  };
}

auto read_run_row(sqlite3_stmt* row) -> std::expected<workflow_run, error> {
  auto id                   = required_text(row, 0, "workflow_runs.id");
  auto definition_id        = required_text(row, 1, "workflow_runs.definition_id");
  auto root_run_id          = required_text(row, 3, "workflow_runs.root_run_id");
  auto status               = required_text(row, 7, "workflow_runs.status");
  auto input_json           = required_text(row, 8, "workflow_runs.input_json");
  auto policy_snapshot_json = required_text(row, 11, "workflow_runs.policy_snapshot_json");
  auto budget_snapshot_json = required_text(row, 12, "workflow_runs.budget_snapshot_json");
  if (!id || !definition_id || !root_run_id || !status || !input_json || !policy_snapshot_json || !budget_snapshot_json) {
    return std::unexpected(error(error_code::sqlite, "workflow run row is malformed"));
  }
  auto parsed_status = parse_status(*status);
  if (!parsed_status) {
    return std::unexpected(std::move(parsed_status.error()));
  }
  const auto optional_timestamp = [row](int column) -> std::optional<timestamp> {
    return sqlite3_column_type(row, column) == SQLITE_NULL ? std::nullopt
                                                           : std::optional{from_milliseconds(sqlite3_column_int64(row, column))};
  };
  std::optional<run_control_intent> control_intent;
  if (auto value = optional_text(row, 14)) {
    auto parsed = parse_control_intent(*value);
    if (!parsed)
      return std::unexpected(std::move(parsed.error()));
    control_intent = *parsed;
  }
  return workflow_run{
      .id_                      = std::move(*id),
      .definition_id_           = std::move(*definition_id),
      .parent_run_id_           = optional_text(row, 2),
      .root_run_id_             = std::move(*root_run_id),
      .continued_from_run_id_   = optional_text(row, 4),
      .history_generation_      = static_cast<std::uint64_t>(sqlite3_column_int64(row, 5)),
      .parent_command_key_      = optional_text(row, 6),
      .status_                  = *parsed_status,
      .input_json_              = std::move(*input_json),
      .result_json_             = optional_text(row, 9),
      .error_json_              = optional_text(row, 10),
      .policy_snapshot_json_    = std::move(*policy_snapshot_json),
      .budget_snapshot_json_    = std::move(*budget_snapshot_json),
      .auto_resume_             = sqlite3_column_int(row, 13) != 0,
      .control_intent_          = control_intent,
      .control_generation_      = static_cast<std::uint64_t>(sqlite3_column_int64(row, 15)),
      .control_origin_run_id_   = optional_text(row, 16),
      .control_requested_at_    = optional_timestamp(17),
      .cancellation_generation_ = static_cast<std::uint64_t>(sqlite3_column_int64(row, 18)),
      .replay_count_            = static_cast<std::uint64_t>(sqlite3_column_int64(row, 19)),
      .resume_count_            = static_cast<std::uint64_t>(sqlite3_column_int64(row, 20)),
      .last_event_sequence_     = static_cast<std::uint64_t>(sqlite3_column_int64(row, 21)),
      .started_at_              = optional_timestamp(22),
      .suspended_at_            = optional_timestamp(23),
      .completed_at_            = optional_timestamp(24),
      .created_at_              = from_milliseconds(sqlite3_column_int64(row, 25)),
      .updated_at_              = from_milliseconds(sqlite3_column_int64(row, 26)),
  };
}

auto read_console_linked_run_row(sqlite3_stmt* row) -> std::expected<console_linked_run, error> {
  auto id            = required_text(row, 0, "workflow_runs.id");
  auto definition_id = required_text(row, 1, "workflow_runs.definition_id");
  auto root_run_id   = required_text(row, 3, "workflow_runs.root_run_id");
  auto status        = required_text(row, 4, "workflow_runs.status");
  if (!id || !definition_id || !root_run_id || !status) {
    return std::unexpected(error(error_code::sqlite, "linked workflow run row is malformed"));
  }
  auto parsed_status = parse_status(*status);
  if (!parsed_status) {
    return std::unexpected(std::move(parsed_status.error()));
  }
  const auto optional_timestamp = [row](int column) -> std::optional<timestamp> {
    return sqlite3_column_type(row, column) == SQLITE_NULL ? std::nullopt
                                                           : std::optional{from_milliseconds(sqlite3_column_int64(row, column))};
  };
  return console_linked_run{
      .id_                  = std::move(*id),
      .definition_id_       = std::move(*definition_id),
      .parent_run_id_       = optional_text(row, 2),
      .root_run_id_         = std::move(*root_run_id),
      .status_              = *parsed_status,
      .auto_resume_         = sqlite3_column_int(row, 5) != 0,
      .last_event_sequence_ = static_cast<std::uint64_t>(sqlite3_column_int64(row, 6)),
      .started_at_          = optional_timestamp(7),
      .completed_at_        = optional_timestamp(8),
      .created_at_          = from_milliseconds(sqlite3_column_int64(row, 9)),
      .updated_at_          = from_milliseconds(sqlite3_column_int64(row, 10)),
  };
}

auto initial_run_projection(sqlite3* connection, std::string_view id) -> std::expected<std::optional<workflow_run>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, 'pending', input_json, NULL,
       NULL, policy_snapshot_json, budget_snapshot_json, auto_resume,
       NULL, 0, NULL, NULL, 0, 0, 0, 1, NULL, NULL, NULL, created_at, created_at
FROM workflow_runs
WHERE id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind initial workflow run lookup id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto result = sqlite3_step(query.get());
  if (result == SQLITE_DONE) {
    return std::optional<workflow_run>{};
  }
  if (result != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read initial workflow run projection"));
  }
  auto record = read_run_row(query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  return std::optional<workflow_run>{std::move(*record)};
}

auto read_event_row(sqlite3_stmt* row) -> std::expected<workflow_event, error> {
  auto id             = required_text(row, 0, "workflow_events.id");
  auto run_id         = required_text(row, 1, "workflow_events.run_id");
  auto event_type     = required_text(row, 3, "workflow_events.event_type");
  auto correlation_id = required_text(row, 8, "workflow_events.correlation_id");
  auto payload_json   = required_text(row, 9, "workflow_events.payload_json");
  if (!id || !run_id || !event_type || !correlation_id || !payload_json) {
    return std::unexpected(error(error_code::sqlite, "workflow event row is malformed"));
  }
  return workflow_event{
      .id_                 = std::move(*id),
      .run_id_             = std::move(*run_id),
      .sequence_           = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
      .event_type_         = std::move(*event_type),
      .command_key_        = optional_text(row, 4),
      .activity_id_        = optional_text(row, 5),
      .interaction_id_     = optional_text(row, 6),
      .causation_event_id_ = optional_text(row, 7),
      .correlation_id_     = std::move(*correlation_id),
      .payload_json_       = std::move(*payload_json),
      .created_at_         = from_milliseconds(sqlite3_column_int64(row, 10)),
  };
}

constexpr std::string_view interaction_columns =
    "id, run_id, command_key, activity_id, session_id, interaction_version, interaction_type, status, prompt, "
    "options_json, spec_json, spec_sha256, response_json, response_sha256, requested_event_sequence, "
    "terminal_event_sequence, requested_at, resolved_at, expires_at";

auto interaction_type_name(interaction_type value) noexcept -> std::string_view {
  switch (value) {
  case interaction_type::question:
    return "question";
  case interaction_type::approval:
    return "approval";
  case interaction_type::choice:
    return "choice";
  }
  std::unreachable();
}

auto parse_interaction_type(std::string_view value) -> std::expected<interaction_type, error> {
  if (value == "question")
    return interaction_type::question;
  if (value == "approval")
    return interaction_type::approval;
  if (value == "choice")
    return interaction_type::choice;
  return std::unexpected(error(error_code::sqlite, "interaction type is invalid"));
}

auto interaction_status_name(interaction_status value) noexcept -> std::string_view {
  switch (value) {
  case interaction_status::pending:
    return "pending";
  case interaction_status::answered:
    return "answered";
  case interaction_status::expired:
    return "expired";
  case interaction_status::cancelled:
    return "cancelled";
  }
  std::unreachable();
}

auto parse_interaction_status(std::string_view value) -> std::expected<interaction_status, error> {
  if (value == "pending")
    return interaction_status::pending;
  if (value == "answered")
    return interaction_status::answered;
  if (value == "expired")
    return interaction_status::expired;
  if (value == "cancelled")
    return interaction_status::cancelled;
  return std::unexpected(error(error_code::sqlite, "interaction status is invalid"));
}

auto valid_utf8(std::string_view value) noexcept -> bool {
  std::size_t index{};
  while (index < value.size()) {
    const auto    lead = static_cast<unsigned char>(value[index]);
    std::size_t   width{};
    std::uint32_t codepoint{};
    if (lead <= 0x7fU) {
      width     = 1U;
      codepoint = lead;
    } else if (lead >= 0xc2U && lead <= 0xdfU) {
      width     = 2U;
      codepoint = lead & 0x1fU;
    } else if (lead >= 0xe0U && lead <= 0xefU) {
      width     = 3U;
      codepoint = lead & 0x0fU;
    } else if (lead >= 0xf0U && lead <= 0xf4U) {
      width     = 4U;
      codepoint = lead & 0x07U;
    } else {
      return false;
    }
    if (index + width > value.size())
      return false;
    for (std::size_t offset = 1U; offset < width; ++offset) {
      const auto continuation = static_cast<unsigned char>(value[index + offset]);
      if ((continuation & 0xc0U) != 0x80U)
        return false;
      codepoint = (codepoint << 6U) | (continuation & 0x3fU);
    }
    if ((width == 2U && codepoint < 0x80U) || (width == 3U && codepoint < 0x800U) || (width == 4U && codepoint < 0x10000U) ||
        codepoint > 0x10ffffU || (codepoint >= 0xd800U && codepoint <= 0xdfffU))
      return false;
    index += width;
  }
  return true;
}

auto read_interaction_row(sqlite3_stmt* row) -> std::expected<interaction, error> {
  auto id          = required_text(row, 0, "interactions.id");
  auto run_id      = required_text(row, 1, "interactions.run_id");
  auto command_key = required_text(row, 2, "interactions.command_key");
  auto type_text   = required_text(row, 6, "interactions.interaction_type");
  auto status_text = required_text(row, 7, "interactions.status");
  auto prompt      = required_text(row, 8, "interactions.prompt");
  auto spec_json   = required_text(row, 10, "interactions.spec_json");
  auto spec_hash   = required_text(row, 11, "interactions.spec_sha256");
  if (!id || !run_id || !command_key || !type_text || !status_text || !prompt || !spec_json || !spec_hash)
    return std::unexpected(error(error_code::sqlite, "interaction row is malformed"));
  auto type   = parse_interaction_type(*type_text);
  auto status = parse_interaction_status(*status_text);
  if (!type || !status)
    return std::unexpected(error(error_code::sqlite, "interaction row has invalid enum state"));
  const auto terminal_sequence = sqlite3_column_type(row, 15) == SQLITE_NULL
                                     ? std::optional<std::uint64_t>{}
                                     : std::optional<std::uint64_t>{static_cast<std::uint64_t>(sqlite3_column_int64(row, 15))};
  const auto resolved_at       = sqlite3_column_type(row, 17) == SQLITE_NULL
                                     ? std::optional<timestamp>{}
                                     : std::optional<timestamp>{from_milliseconds(sqlite3_column_int64(row, 17))};
  const auto expires_at        = sqlite3_column_type(row, 18) == SQLITE_NULL
                                     ? std::optional<timestamp>{}
                                     : std::optional<timestamp>{from_milliseconds(sqlite3_column_int64(row, 18))};
  return interaction{.id_                       = std::move(*id),
                     .run_id_                   = std::move(*run_id),
                     .command_key_              = std::move(*command_key),
                     .activity_id_              = optional_text(row, 3),
                     .session_id_               = optional_text(row, 4),
                     .interaction_version_      = static_cast<std::uint64_t>(sqlite3_column_int64(row, 5)),
                     .type_                     = *type,
                     .status_                   = *status,
                     .prompt_                   = std::move(*prompt),
                     .options_json_             = optional_text(row, 9),
                     .spec_json_                = std::move(*spec_json),
                     .spec_sha256_              = std::move(*spec_hash),
                     .response_json_            = optional_text(row, 12),
                     .response_sha256_          = optional_text(row, 13),
                     .requested_event_sequence_ = static_cast<std::uint64_t>(sqlite3_column_int64(row, 14)),
                     .terminal_event_sequence_  = terminal_sequence,
                     .requested_at_             = from_milliseconds(sqlite3_column_int64(row, 16)),
                     .resolved_at_              = resolved_at,
                     .expires_at_               = expires_at};
}

auto find_interaction(sqlite3* connection, std::string_view id) -> std::expected<std::optional<interaction>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, std::format("SELECT {} FROM interactions WHERE id = ?1", interaction_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind interaction id"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<interaction>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read interaction"));
  auto value = read_interaction_row(query.get());
  if (!value)
    return std::unexpected(std::move(value.error()));
  return std::optional<interaction>{std::move(*value)};
}

auto insert_event(sqlite3* connection, const workflow_event& event) -> std::expected<void, error> {
  auto sequence = sqlite_integer(event.sequence_, "workflow event sequence");
  if (!sequence) {
    return std::unexpected(std::move(sequence.error()));
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO workflow_events (
    id, run_id, sequence, event_type, command_key, activity_id, interaction_id,
    causation_event_id, correlation_id, payload_json, created_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)
)sql");
      !prepared) {
    return prepared;
  }
  auto* value = insert.get();
  if (auto bound = bind_text(connection, value, 1, event.id_, "bind workflow event id"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 2, event.run_id_, "bind workflow event run id"); !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(value, 3, *sequence) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow event sequence"));
  }
  if (auto bound = bind_text(connection, value, 4, event.event_type_, "bind workflow event type"); !bound) {
    return bound;
  }
  if (auto bound = bind_optional_text(connection, value, 5, event.command_key_, "bind workflow event command key"); !bound) {
    return bound;
  }
  if (auto bound = bind_optional_text(connection, value, 6, event.activity_id_, "bind workflow event activity id"); !bound) {
    return bound;
  }
  if (auto bound = bind_optional_text(connection, value, 7, event.interaction_id_, "bind workflow event interaction id");
      !bound) {
    return bound;
  }
  if (auto bound = bind_optional_text(connection, value, 8, event.causation_event_id_, "bind workflow event causation id");
      !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 9, event.correlation_id_, "bind workflow event correlation id"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 10, event.payload_json_, "bind workflow event payload"); !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(value, 11, to_milliseconds(event.created_at_)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow event timestamp"));
  }
  if (sqlite3_step(value) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert workflow event"));
  }
  return {};
}

auto effect_name(activity_effect effect) noexcept -> std::string_view {
  switch (effect) {
  case activity_effect::pure:
    return "pure";
  case activity_effect::idempotent:
    return "idempotent";
  case activity_effect::reconcilable:
    return "reconcilable";
  case activity_effect::at_most_once:
    return "at_most_once";
  case activity_effect::unsafe:
    return "unsafe";
  }
  std::unreachable();
}

auto parse_effect(std::string_view value) -> std::expected<activity_effect, error> {
  constexpr std::array values{
      std::pair{std::string_view{"pure"}, activity_effect::pure},
      std::pair{std::string_view{"idempotent"}, activity_effect::idempotent},
      std::pair{std::string_view{"reconcilable"}, activity_effect::reconcilable},
      std::pair{std::string_view{"at_most_once"}, activity_effect::at_most_once},
      std::pair{std::string_view{"unsafe"}, activity_effect::unsafe},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end()) {
    return std::unexpected(error(error_code::sqlite, std::format("unknown activity effect class {}", value)));
  }
  return found->second;
}

auto activity_status_name(activity_status status) noexcept -> std::string_view {
  switch (status) {
  case activity_status::pending:
    return "pending";
  case activity_status::running:
    return "running";
  case activity_status::waiting_retry:
    return "waiting_retry";
  case activity_status::waiting_user:
    return "waiting_user";
  case activity_status::completed:
    return "completed";
  case activity_status::failed:
    return "failed";
  case activity_status::cancelled:
    return "cancelled";
  case activity_status::abandoned:
    return "abandoned";
  case activity_status::reconciliation_required:
    return "reconciliation_required";
  }
  std::unreachable();
}

auto parse_activity_status(std::string_view value) -> std::expected<activity_status, error> {
  constexpr std::array values{
      std::pair{std::string_view{"pending"}, activity_status::pending},
      std::pair{std::string_view{"running"}, activity_status::running},
      std::pair{std::string_view{"waiting_retry"}, activity_status::waiting_retry},
      std::pair{std::string_view{"waiting_user"}, activity_status::waiting_user},
      std::pair{std::string_view{"completed"}, activity_status::completed},
      std::pair{std::string_view{"failed"}, activity_status::failed},
      std::pair{std::string_view{"cancelled"}, activity_status::cancelled},
      std::pair{std::string_view{"abandoned"}, activity_status::abandoned},
      std::pair{std::string_view{"reconciliation_required"}, activity_status::reconciliation_required},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end()) {
    return std::unexpected(error(error_code::sqlite, std::format("unknown activity status {}", value)));
  }
  return found->second;
}

auto parse_dispatch(std::string_view value) -> std::expected<dispatch_state, error> {
  constexpr std::array values{
      std::pair{std::string_view{"not_dispatched"}, dispatch_state::not_dispatched},
      std::pair{std::string_view{"dispatched"}, dispatch_state::dispatched},
      std::pair{std::string_view{"acknowledged"}, dispatch_state::acknowledged},
      std::pair{std::string_view{"ambiguous"}, dispatch_state::ambiguous},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end()) {
    return std::unexpected(error(error_code::sqlite, std::format("unknown activity dispatch state {}", value)));
  }
  return found->second;
}

auto dispatch_name(dispatch_state state) noexcept -> std::string_view {
  switch (state) {
  case dispatch_state::not_dispatched:
    return "not_dispatched";
  case dispatch_state::dispatched:
    return "dispatched";
  case dispatch_state::acknowledged:
    return "acknowledged";
  case dispatch_state::ambiguous:
    return "ambiguous";
  }
  std::unreachable();
}

auto parse_attempt_status(std::string_view value) -> std::expected<attempt_status, error> {
  constexpr std::array values{
      std::pair{std::string_view{"running"}, attempt_status::running},
      std::pair{std::string_view{"completed"}, attempt_status::completed},
      std::pair{std::string_view{"failed"}, attempt_status::failed},
      std::pair{std::string_view{"cancelled"}, attempt_status::cancelled},
      std::pair{std::string_view{"abandoned"}, attempt_status::abandoned},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end()) {
    return std::unexpected(error(error_code::sqlite, std::format("unknown activity attempt status {}", value)));
  }
  return found->second;
}

auto parse_timer_status(std::string_view value) -> std::expected<timer_status, error> {
  if (value == "pending") {
    return timer_status::pending;
  }
  if (value == "fired") {
    return timer_status::fired;
  }
  if (value == "cancelled") {
    return timer_status::cancelled;
  }
  return std::unexpected(error(error_code::sqlite, std::format("unknown durable timer status {}", value)));
}

auto column_timestamp(sqlite3_stmt* row, int column) -> std::optional<timestamp> {
  return sqlite3_column_type(row, column) == SQLITE_NULL ? std::nullopt
                                                         : std::optional{from_milliseconds(sqlite3_column_int64(row, column))};
}

auto read_activity_row(sqlite3_stmt* row) -> std::expected<activity, error> {
  auto id                         = required_text(row, 0, "activities.id");
  auto run_id                     = required_text(row, 1, "activities.run_id");
  auto command_key                = required_text(row, 2, "activities.command_key");
  auto activity_type              = required_text(row, 3, "activities.activity_type");
  auto effect                     = required_text(row, 4, "activities.effect_class");
  auto reconciliation_policy_json = required_text(row, 6, "activities.reconciliation_policy_json");
  auto late_result_policy_json    = required_text(row, 7, "activities.late_result_policy_json");
  auto status                     = required_text(row, 8, "activities.status");
  auto input_json                 = required_text(row, 9, "activities.input_json");
  auto input_sha256               = required_text(row, 10, "activities.input_sha256");
  auto retry_policy_json          = required_text(row, 13, "activities.retry_policy_json");
  if (!id || !run_id || !command_key || !activity_type || !effect || !reconciliation_policy_json || !late_result_policy_json ||
      !status || !input_json || !input_sha256 || !retry_policy_json) {
    return std::unexpected(error(error_code::sqlite, "activity row is malformed"));
  }
  auto parsed_effect = parse_effect(*effect);
  auto parsed_status = parse_activity_status(*status);
  if (!parsed_effect) {
    return std::unexpected(std::move(parsed_effect.error()));
  }
  if (!parsed_status) {
    return std::unexpected(std::move(parsed_status.error()));
  }
  return activity{
      .id_                         = std::move(*id),
      .run_id_                     = std::move(*run_id),
      .command_key_                = std::move(*command_key),
      .activity_type_              = std::move(*activity_type),
      .effect_                     = *parsed_effect,
      .idempotency_key_            = optional_text(row, 5),
      .reconciliation_policy_json_ = std::move(*reconciliation_policy_json),
      .late_result_policy_json_    = std::move(*late_result_policy_json),
      .status_                     = *parsed_status,
      .input_json_                 = std::move(*input_json),
      .input_sha256_               = std::move(*input_sha256),
      .result_json_                = optional_text(row, 11),
      .error_json_                 = optional_text(row, 12),
      .retry_policy_json_          = std::move(*retry_policy_json),
      .timeout_at_                 = column_timestamp(row, 14),
      .next_attempt_at_            = column_timestamp(row, 15),
      .lease_owner_                = optional_text(row, 16),
      .lease_expires_at_           = column_timestamp(row, 17),
      .heartbeat_at_               = column_timestamp(row, 18),
      .lease_generation_           = static_cast<std::uint64_t>(sqlite3_column_int64(row, 19)),
      .cancellation_generation_    = static_cast<std::uint64_t>(sqlite3_column_int64(row, 20)),
      .attempt_count_              = static_cast<std::uint64_t>(sqlite3_column_int64(row, 21)),
      .created_at_                 = from_milliseconds(sqlite3_column_int64(row, 22)),
      .started_at_                 = column_timestamp(row, 23),
      .completed_at_               = column_timestamp(row, 24),
  };
}

auto read_attempt_row(sqlite3_stmt* row) -> std::expected<activity_attempt, error> {
  auto id          = required_text(row, 0, "activity_attempts.id");
  auto activity_id = required_text(row, 1, "activity_attempts.activity_id");
  auto worker_id   = required_text(row, 3, "activity_attempts.worker_id");
  auto dispatch    = required_text(row, 5, "activity_attempts.dispatch_state");
  auto status      = required_text(row, 6, "activity_attempts.status");
  if (!id || !activity_id || !worker_id || !dispatch || !status) {
    return std::unexpected(error(error_code::sqlite, "activity attempt row is malformed"));
  }
  auto parsed_dispatch = parse_dispatch(*dispatch);
  auto parsed_status   = parse_attempt_status(*status);
  if (!parsed_dispatch) {
    return std::unexpected(std::move(parsed_dispatch.error()));
  }
  if (!parsed_status) {
    return std::unexpected(std::move(parsed_status.error()));
  }
  return activity_attempt{
      .id_               = std::move(*id),
      .activity_id_      = std::move(*activity_id),
      .ordinal_          = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
      .worker_id_        = std::move(*worker_id),
      .lease_generation_ = static_cast<std::uint64_t>(sqlite3_column_int64(row, 4)),
      .dispatch_         = *parsed_dispatch,
      .status_           = *parsed_status,
      .error_class_      = optional_text(row, 7),
      .error_message_    = optional_text(row, 8),
      .retry_after_at_   = column_timestamp(row, 9),
      .started_at_       = from_milliseconds(sqlite3_column_int64(row, 10)),
      .heartbeat_at_     = column_timestamp(row, 11),
      .completed_at_     = column_timestamp(row, 12),
  };
}

auto read_timer_row(sqlite3_stmt* row) -> std::expected<durable_timer, error> {
  auto id          = required_text(row, 0, "durable_timers.id");
  auto activity_id = required_text(row, 1, "durable_timers.activity_id");
  auto status      = required_text(row, 3, "durable_timers.status");
  if (!id || !activity_id || !status) {
    return std::unexpected(error(error_code::sqlite, "durable timer row is malformed"));
  }
  auto parsed_status = parse_timer_status(*status);
  if (!parsed_status) {
    return std::unexpected(std::move(parsed_status.error()));
  }
  return durable_timer{
      .id_          = std::move(*id),
      .activity_id_ = std::move(*activity_id),
      .fire_at_     = from_milliseconds(sqlite3_column_int64(row, 2)),
      .status_      = *parsed_status,
      .created_at_  = from_milliseconds(sqlite3_column_int64(row, 4)),
      .fired_at_    = column_timestamp(row, 5),
  };
}

} // namespace

namespace {
auto agent_turn_status_name(agent_turn_status value) noexcept -> std::string_view;
auto model_routing_reason_name(model_routing_reason value) noexcept -> std::string_view;
auto agent_turn_checkpoint_kind_name(agent_turn_checkpoint_kind value) noexcept -> std::string_view;
auto is_terminal_agent_turn_status(agent_turn_status value) noexcept -> bool;
auto json_string_array(std::span<const std::string> values) -> std::string;
auto checkpoint_source_manifest(const new_agent_turn_checkpoint& checkpoint) -> std::string;
auto read_json_string_array(sqlite3* connection, std::string_view json, std::string_view field)
    -> std::expected<std::vector<std::string>, error>;
auto valid_sha256(std::string_view value) noexcept -> bool;
auto valid_bounded_json(sqlite3* connection, std::string_view value, std::size_t maximum_bytes, std::string_view field)
    -> std::expected<void, error>;
auto validate_canonical_json(sqlite3* connection, std::string_view value, std::size_t maximum_bytes,
                             std::string_view required_type, std::string_view field) -> std::expected<void, error>;
auto validate_checkpoint(sqlite3* connection, const new_agent_turn_checkpoint& checkpoint) -> std::expected<void, error>;
auto validate_checkpoint_authority(sqlite3* connection, std::string_view turn_id, const new_agent_turn_checkpoint& checkpoint)
    -> std::expected<void, error>;
auto validate_checkpoint_predecessor(sqlite3* connection, std::string_view turn_id, const new_agent_turn_checkpoint& checkpoint)
    -> std::expected<void, error>;
auto verify_live_turn_fence(sqlite3* connection, std::string_view turn_id, std::uint64_t turn_generation,
                            std::uint64_t run_control_generation, std::uint64_t cancellation_generation)
    -> std::expected<void, error>;
auto tool_json_string(std::string_view value) -> std::string;
auto select_agent_turn(sqlite3* connection, std::string_view id) -> std::expected<std::optional<agent_turn>, error>;
auto select_agent_turn_checkpoint(sqlite3* connection, std::string_view id)
    -> std::expected<std::optional<agent_turn_checkpoint>, error>;
auto read_agent_turn_checkpoint_row(sqlite3* connection, sqlite3_stmt* row) -> std::expected<agent_turn_checkpoint, error>;
auto legal_agent_turn_transition(agent_turn_status from, agent_turn_status to) noexcept -> bool;
auto select_frozen_model_attempt(sqlite3* connection, std::string_view attempt_id)
    -> std::expected<std::optional<frozen_model_attempt>, error>;
auto load_agent_context_snapshot(sqlite3* connection, std::string_view activity_id)
    -> std::expected<std::optional<agent_context_snapshot>, error>;
auto rehydrate_agent_context(sqlite3* connection, const agent_context_snapshot& snapshot)
    -> std::expected<prepared_agent_context, error>;
} // namespace

struct database::impl {
  sqlite3*              connection{};
  std::filesystem::path path;

  ~impl() {
    if (connection != nullptr) {
      sqlite3_close_v2(connection);
    }
  }
};

namespace {

class writer_transaction {
  sqlite3*    _connection{};
  bool        _active{};
  std::string _savepoint;

public:
  explicit writer_transaction(sqlite3* connection) : _connection(connection) {
  }
  ~writer_transaction() {
    if (_active) {
      if (_savepoint.empty()) {
        rollback(_connection);
      } else {
        static_cast<void>(execute_sql(_connection, std::format("ROLLBACK TO {}", _savepoint), "rollback nested transaction"));
        static_cast<void>(execute_sql(_connection, std::format("RELEASE {}", _savepoint), "release rolled back transaction"));
      }
    }
  }
  writer_transaction(const writer_transaction&)                    = delete;
  auto operator=(const writer_transaction&) -> writer_transaction& = delete;

  auto begin(std::string_view context) -> std::expected<void, error> {
    static std::atomic_uint64_t next_savepoint{};
    if (sqlite3_get_autocommit(_connection) == 0)
      _savepoint = std::format("centurion_nested_{}", next_savepoint.fetch_add(1U, std::memory_order_relaxed));
    auto result =
        execute_sql(_connection, _savepoint.empty() ? "BEGIN IMMEDIATE" : std::format("SAVEPOINT {}", _savepoint), context);
    _active = result.has_value();
    return result;
  }

  auto commit(std::string_view context) -> std::expected<void, error> {
    auto result = execute_sql(_connection, _savepoint.empty() ? "COMMIT" : std::format("RELEASE {}", _savepoint), context);
    if (result) {
      _active = false;
    }
    return result;
  }
};

} // namespace

agent_turn_repository::agent_turn_repository(database& target) noexcept : _database(&target) {
}

auto agent_turn_repository::admit(const new_agent_turn_admission& request) -> std::expected<agent_turn, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot admit an agent turn into a closed database"));
  auto* connection = _database->_impl->connection;
  if (!is_canonical_uuid_v7(request.id_) || !is_canonical_uuid_v7(request.session_id_) ||
      (request.console_turn_id_ && !is_canonical_uuid_v7(*request.console_turn_id_)) ||
      request.initial_checkpoint_.kind_ != agent_turn_checkpoint_kind::input ||
      request.initial_checkpoint_.created_at_ != request.created_at_ || !valid_sha256(request.budget_sha256_) ||
      request.budget_sha256_ != crypto::sha256_hex(request.budget_json_))
    return std::unexpected(
        error(error_code::invalid_data, "agent turn admission identity, budget, or input boundary is invalid"));
  if (auto valid = validate_canonical_json(connection, request.budget_json_, 16384U, "object", "agent turn budget"); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_checkpoint(connection, request.initial_checkpoint_); !valid)
    return std::unexpected(std::move(valid.error()));

  const auto         owns_transaction = sqlite3_get_autocommit(connection) != 0;
  writer_transaction transaction(connection);
  if (owns_transaction)
    if (auto begun = transaction.begin("begin generalized agent turn admission"); !begun)
      return std::unexpected(std::move(begun.error()));
  if (auto deferred = execute_sql(connection, "PRAGMA defer_foreign_keys = ON", "defer generalized turn admission keys");
      !deferred)
    return std::unexpected(std::move(deferred.error()));
  auto existing = select_agent_turn(connection, request.id_);
  if (!existing)
    return std::unexpected(std::move(existing.error()));
  if (*existing) {
    auto checkpoint = select_agent_turn_checkpoint(connection, request.initial_checkpoint_.id_);
    if (!checkpoint || !*checkpoint)
      return std::unexpected(checkpoint ? error(error_code::conflict, "replayed agent turn is missing its input checkpoint")
                                        : std::move(checkpoint.error()));
    const auto& turn  = **existing;
    const auto& input = **checkpoint;
    if (turn.session_id_ != request.session_id_ || turn.console_turn_id_ != request.console_turn_id_ ||
        turn.status_ != agent_turn_status::prepared || turn.generation_ != 1U ||
        turn.initial_checkpoint_id_ != request.initial_checkpoint_.id_ ||
        turn.current_checkpoint_id_ != request.initial_checkpoint_.id_ || turn.budget_json_ != request.budget_json_ ||
        turn.budget_sha256_ != request.budget_sha256_ || turn.run_control_generation_ != request.run_control_generation_ ||
        turn.cancellation_generation_ != request.cancellation_generation_ || turn.deadline_at_ != request.deadline_at_ ||
        turn.created_at_ != request.created_at_ || input.turn_id_ != request.id_ || input.ordinal_ != 1U ||
        input.kind_ != request.initial_checkpoint_.kind_ ||
        input.checkpoint_json_ != request.initial_checkpoint_.checkpoint_json_ ||
        input.content_sha256_ != request.initial_checkpoint_.content_sha256_ ||
        input.source_reference_sha256_ != request.initial_checkpoint_.source_reference_sha256_ ||
        input.context_references_ != request.initial_checkpoint_.context_references_ ||
        input.entry_references_ != request.initial_checkpoint_.entry_references_ ||
        input.tool_call_references_ != request.initial_checkpoint_.tool_call_references_ ||
        input.artifact_references_ != request.initial_checkpoint_.artifact_references_ ||
        input.remaining_budget_json_ != request.initial_checkpoint_.remaining_budget_json_) {
      return std::unexpected(error(error_code::conflict, "agent turn admission replay disagrees with durable authority"));
    }
    if (auto valid = validate_checkpoint_authority(connection, request.id_, request.initial_checkpoint_); !valid)
      return std::unexpected(std::move(valid.error()));
    if (owns_transaction)
      if (auto committed = transaction.commit("commit generalized agent turn replay"); !committed)
        return std::unexpected(std::move(committed.error()));
    return turn;
  }

  statement insert_turn;
  if (auto prepared = insert_turn.prepare(connection, R"sql(
INSERT INTO agent_turns (
  id, session_id, ordinal, run_id, activity_id, console_turn_id, status, generation,
  initial_checkpoint_id, current_checkpoint_id, budget_json, budget_sha256,
  run_control_generation, cancellation_generation, deadline_at, created_at, updated_at
)
SELECT ?1, sessions.id,
       coalesce((SELECT max(ordinal) + 1 FROM agent_turns WHERE session_id = sessions.id), 1),
       sessions.run_id, sessions.activity_id, ?3, 'prepared', 1, ?4, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?10
FROM agent_sessions sessions
WHERE sessions.id = ?2 AND sessions.status = 'running'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value, context] : std::array{
           std::tuple{1, std::string_view(request.id_), std::string_view("bind admitted turn identity")},
           std::tuple{2, std::string_view(request.session_id_), std::string_view("bind admitted turn session")},
           std::tuple{4, std::string_view(request.initial_checkpoint_.id_), std::string_view("bind initial checkpoint")},
           std::tuple{5, std::string_view(request.budget_json_), std::string_view("bind admitted turn budget")},
           std::tuple{6, std::string_view(request.budget_sha256_), std::string_view("bind admitted turn budget digest")},
       }) {
    if (auto bound = bind_text(connection, insert_turn.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, insert_turn.get(), 3, request.console_turn_id_, "bind admitted console turn");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_timestamp(connection, insert_turn.get(), 9, request.deadline_at_, "bind admitted turn deadline");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert_turn.get(), 7, static_cast<sqlite3_int64>(request.run_control_generation_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert_turn.get(), 8, static_cast<sqlite3_int64>(request.cancellation_generation_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert_turn.get(), 10, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert_turn.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert admitted generalized turn"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::invalid_state, "agent session is absent or terminal"));
  if (auto valid = validate_checkpoint_authority(connection, request.id_, request.initial_checkpoint_); !valid)
    return std::unexpected(std::move(valid.error()));

  const auto contexts  = json_string_array(request.initial_checkpoint_.context_references_);
  const auto entries   = json_string_array(request.initial_checkpoint_.entry_references_);
  const auto calls     = json_string_array(request.initial_checkpoint_.tool_call_references_);
  const auto artifacts = json_string_array(request.initial_checkpoint_.artifact_references_);
  statement  insert_checkpoint;
  if (auto prepared = insert_checkpoint.prepare(connection, R"sql(
INSERT INTO agent_turn_checkpoints (
  id, turn_id, ordinal, kind, checkpoint_json, content_sha256, source_reference_sha256,
  context_references_json, entry_references_json, tool_call_references_json,
  artifact_references_json, remaining_budget_json, created_at
) VALUES (?1, ?2, 1, 'input', ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array values{
      std::pair{1, std::string_view(request.initial_checkpoint_.id_)},
      std::pair{2, std::string_view(request.id_)},
      std::pair{3, std::string_view(request.initial_checkpoint_.checkpoint_json_)},
      std::pair{4, std::string_view(request.initial_checkpoint_.content_sha256_)},
      std::pair{5, std::string_view(request.initial_checkpoint_.source_reference_sha256_)},
      std::pair{6, std::string_view(contexts)},
      std::pair{7, std::string_view(entries)},
      std::pair{8, std::string_view(calls)},
      std::pair{9, std::string_view(artifacts)},
      std::pair{10, std::string_view(request.initial_checkpoint_.remaining_budget_json_)},
  };
  for (const auto& [index, value] : values)
    if (auto bound = bind_text(connection, insert_checkpoint.get(), index, value, "bind initial checkpoint"); !bound)
      return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert_checkpoint.get(), 11, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert_checkpoint.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert initial generalized turn checkpoint"));
  if (owns_transaction)
    if (auto committed = transaction.commit("commit generalized agent turn admission"); !committed)
      return std::unexpected(std::move(committed.error()));
  auto created = select_agent_turn(connection, request.id_);
  if (!created || !*created)
    return std::unexpected(created ? error(error_code::sqlite, "admitted generalized turn is missing")
                                   : std::move(created.error()));
  return std::move(**created);
}

auto agent_turn_repository::append_checkpoint(const append_agent_turn_checkpoint_request& request)
    -> std::expected<agent_turn_checkpoint, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot append a checkpoint into a closed database"));
  auto*       connection = _database->_impl->connection;
  const auto& turn_id    = request.turn_id_;
  const auto& checkpoint = request.checkpoint_;
  if (!is_canonical_uuid_v7(turn_id) || request.expected_generation_ == 0U ||
      checkpoint.kind_ == agent_turn_checkpoint_kind::input)
    return std::unexpected(error(error_code::invalid_data, "checkpoint append identity or kind is invalid"));
  if (auto valid = validate_checkpoint(connection, checkpoint); !valid)
    return std::unexpected(std::move(valid.error()));
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin generalized turn checkpoint append"); !begun)
    return std::unexpected(std::move(begun.error()));
  if (auto fenced = verify_live_turn_fence(connection, turn_id, request.expected_generation_,
                                           request.expected_run_control_generation_, request.expected_cancellation_generation_);
      !fenced)
    return std::unexpected(std::move(fenced.error()));
  auto existing = select_agent_turn_checkpoint(connection, checkpoint.id_);
  if (!existing)
    return std::unexpected(std::move(existing.error()));
  if (*existing) {
    const auto& durable = **existing;
    if (durable.turn_id_ != turn_id || durable.kind_ != checkpoint.kind_ ||
        durable.checkpoint_json_ != checkpoint.checkpoint_json_ || durable.content_sha256_ != checkpoint.content_sha256_ ||
        durable.source_reference_sha256_ != checkpoint.source_reference_sha256_ ||
        durable.context_references_ != checkpoint.context_references_ ||
        durable.entry_references_ != checkpoint.entry_references_ ||
        durable.tool_call_references_ != checkpoint.tool_call_references_ ||
        durable.artifact_references_ != checkpoint.artifact_references_ ||
        durable.remaining_budget_json_ != checkpoint.remaining_budget_json_ || durable.created_at_ != checkpoint.created_at_)
      return std::unexpected(error(error_code::conflict, "checkpoint replay disagrees with durable authority"));
    auto turn = select_agent_turn(connection, turn_id);
    if (!turn || !*turn || (**turn).current_checkpoint_id_ != checkpoint.id_)
      return std::unexpected(error(error_code::conflict, "checkpoint replay is not the current accepted boundary"));
    if (auto committed = transaction.commit("commit generalized turn checkpoint replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return durable;
  }
  auto turn = select_agent_turn(connection, turn_id);
  if (!turn)
    return std::unexpected(std::move(turn.error()));
  if (!*turn)
    return std::unexpected(error(error_code::not_found, "agent turn does not exist"));
  if (is_terminal_agent_turn_status((**turn).status_) || (**turn).generation_ != request.expected_generation_)
    return std::unexpected(error(error_code::conflict, "agent turn is terminal or generation-stale"));
  if (auto valid = validate_checkpoint_predecessor(connection, turn_id, checkpoint); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_checkpoint_authority(connection, turn_id, checkpoint); !valid)
    return std::unexpected(std::move(valid.error()));

  const auto contexts  = json_string_array(checkpoint.context_references_);
  const auto entries   = json_string_array(checkpoint.entry_references_);
  const auto calls     = json_string_array(checkpoint.tool_call_references_);
  const auto artifacts = json_string_array(checkpoint.artifact_references_);
  statement  insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO agent_turn_checkpoints (
  id, turn_id, ordinal, kind, checkpoint_json, content_sha256, source_reference_sha256,
  context_references_json, entry_references_json, tool_call_references_json,
  artifact_references_json, remaining_budget_json, created_at
)
SELECT ?1, ?2, coalesce(max(ordinal) + 1, 1), ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12
FROM agent_turn_checkpoints WHERE turn_id = ?2
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array values{
      std::pair{1, std::string_view(checkpoint.id_)},
      std::pair{2, std::string_view(turn_id)},
      std::pair{3, agent_turn_checkpoint_kind_name(checkpoint.kind_)},
      std::pair{4, std::string_view(checkpoint.checkpoint_json_)},
      std::pair{5, std::string_view(checkpoint.content_sha256_)},
      std::pair{6, std::string_view(checkpoint.source_reference_sha256_)},
      std::pair{7, std::string_view(contexts)},
      std::pair{8, std::string_view(entries)},
      std::pair{9, std::string_view(calls)},
      std::pair{10, std::string_view(artifacts)},
      std::pair{11, std::string_view(checkpoint.remaining_budget_json_)},
  };
  for (const auto& [index, value] : values)
    if (auto bound = bind_text(connection, insert.get(), index, value, "bind appended checkpoint"); !bound)
      return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert.get(), 12, to_milliseconds(checkpoint.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "append generalized turn checkpoint"));
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE agent_turns
SET current_checkpoint_id = ?1, generation = generation + 1, updated_at = ?2
WHERE id = ?3 AND generation = ?4
  AND run_control_generation = ?5 AND cancellation_generation = ?6
  AND status IN ('prepared','model_pending','model_streaming','tool_calls_pending','tool_results_recorded')
  AND EXISTS (
    SELECT 1 FROM workflow_runs runs
    WHERE runs.id = agent_turns.run_id AND runs.control_generation = ?5
      AND runs.cancellation_generation = ?6
  )
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update.get(), 1, checkpoint.id_, "bind current checkpoint"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, update.get(), 3, turn_id, "bind checkpoint turn"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(checkpoint.created_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 4, static_cast<sqlite3_int64>(request.expected_generation_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 5, static_cast<sqlite3_int64>(request.expected_run_control_generation_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 6, static_cast<sqlite3_int64>(request.expected_cancellation_generation_)) != SQLITE_OK ||
      sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "advance generalized turn checkpoint"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "agent turn changed during checkpoint append"));
  if (auto committed = transaction.commit("commit generalized turn checkpoint append"); !committed)
    return std::unexpected(std::move(committed.error()));
  auto appended = select_agent_turn_checkpoint(connection, checkpoint.id_);
  if (!appended || !*appended)
    return std::unexpected(appended ? error(error_code::sqlite, "appended checkpoint is missing") : std::move(appended.error()));
  return std::move(**appended);
}

auto agent_turn_repository::freeze_model_attempt(const freeze_model_attempt_adapter_request& request)
    -> std::expected<frozen_model_attempt, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot freeze a model attempt in a closed database"));
  auto*      connection = _database->_impl->connection;
  const auto valid_text = [](std::string_view value, std::size_t maximum) {
    return !value.empty() && value.size() <= maximum && valid_utf8(value);
  };
  if (!is_canonical_uuid_v7(request.attempt_id_) || !is_canonical_uuid_v7(request.snapshot_id_) ||
      !is_canonical_uuid_v7(request.turn_id_) || !is_canonical_uuid_v7(request.routing_snapshot_id_) ||
      !is_canonical_uuid_v7(request.input_checkpoint_id_) || request.expected_generation_ == 0U ||
      request.continuation_ordinal_ == 0U || request.route_candidate_ordinal_ == 0U || !valid_text(request.provider_, 128U) ||
      !valid_text(request.model_, 256U) || !valid_text(request.endpoint_adapter_, 128U) ||
      !valid_text(request.adapter_profile_, 128U) || !valid_text(request.adapter_version_, 128U) ||
      !valid_text(request.prompt_compiler_version_, 128U) || !valid_text(request.tokenizer_version_, 128U) ||
      !valid_sha256(request.adapter_sha256_) || !valid_sha256(request.capabilities_sha256_) ||
      !valid_sha256(request.tool_presentation_sha256_) || !valid_sha256(request.response_schema_sha256_) ||
      !valid_sha256(request.identity_rules_sha256_) || !valid_sha256(request.input_checkpoint_sha256_) ||
      request.adapter_sha256_ != crypto::sha256_hex(request.adapter_manifest_json_) ||
      request.capabilities_sha256_ != crypto::sha256_hex(request.capabilities_json_) ||
      request.tool_presentation_sha256_ != crypto::sha256_hex(request.tool_presentation_json_) ||
      request.identity_rules_sha256_ != crypto::sha256_hex(request.identity_rules_json_) ||
      request.response_schema_sha256_ != crypto::sha256_hex(request.response_schema_json_))
    return std::unexpected(error(error_code::invalid_data, "generalized attempt adapter snapshot is incomplete or invalid"));
  const auto workflow_profile_authority = request.routing_authority_kind_ == "workflow_profile";
  if ((!workflow_profile_authority && request.routing_authority_kind_ != "console_turn") ||
      (workflow_profile_authority && request.routing_snapshot_id_ != request.turn_id_))
    return std::unexpected(error(error_code::invalid_data, "generalized attempt routing authority is invalid"));
  if (auto valid = validate_canonical_json(connection, request.capabilities_json_, 65536U, "object", "adapter capabilities");
      !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_canonical_json(connection, request.adapter_manifest_json_, 65536U, "object", "adapter manifest");
      !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_canonical_json(connection, request.tool_presentation_json_, 262144U, "object", "tool presentation");
      !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = validate_canonical_json(connection, request.identity_rules_json_, 65536U, "object", "adapter identity rules");
      !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid =
          validate_canonical_json(connection, request.response_schema_json_, 131072U, "object", "adapter response schema");
      !valid)
    return std::unexpected(std::move(valid.error()));

  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin generalized model attempt freeze"); !begun)
    return std::unexpected(std::move(begun.error()));
  if (auto fenced = verify_live_turn_fence(connection, request.turn_id_, request.expected_generation_,
                                           request.expected_run_control_generation_, request.expected_cancellation_generation_);
      !fenced)
    return std::unexpected(std::move(fenced.error()));
  if (auto deferred = execute_sql(connection, "PRAGMA defer_foreign_keys = ON", "defer adapter snapshot keys"); !deferred)
    return std::unexpected(std::move(deferred.error()));
  auto existing = select_frozen_model_attempt(connection, request.attempt_id_);
  if (!existing)
    return std::unexpected(std::move(existing.error()));
  if (*existing) {
    const auto& value    = **existing;
    const auto& snapshot = value.adapter_snapshot_;
    const auto  provenance_matches =
        value.attempt_.provenance_ &&
        value.attempt_.provenance_->registry_entry_version_ == request.provenance_.registry_entry_version_ &&
        value.attempt_.provenance_->registry_generation_ == request.provenance_.registry_generation_ &&
        value.attempt_.provenance_->discovery_snapshot_id_ == request.provenance_.discovery_snapshot_id_ &&
        value.attempt_.provenance_->qualification_hash_ == request.provenance_.qualification_hash_;
    const auto expected_routing_snapshot =
        workflow_profile_authority ? std::optional<std::string>{} : std::optional<std::string>{request.routing_snapshot_id_};
    const auto expected_candidate_ordinal =
        workflow_profile_authority ? std::optional<std::size_t>{} : std::optional<std::size_t>{request.route_candidate_ordinal_};
    if (value.attempt_.provider_ != request.provider_ || value.attempt_.model_ != request.model_ ||
        value.attempt_.endpoint_adapter_ != request.endpoint_adapter_ ||
        value.attempt_.routing_reason_ != request.routing_reason_ || !provenance_matches ||
        value.attempt_.turn_routing_snapshot_id_ != expected_routing_snapshot ||
        value.attempt_.turn_route_candidate_ordinal_ != expected_candidate_ordinal ||
        value.continuation_ordinal_ != request.continuation_ordinal_ ||
        value.input_checkpoint_id_ != request.input_checkpoint_id_ || snapshot.id_ != request.snapshot_id_ ||
        snapshot.turn_id_ != request.turn_id_ || snapshot.adapter_profile_ != request.adapter_profile_ ||
        snapshot.adapter_version_ != request.adapter_version_ || snapshot.adapter_sha256_ != request.adapter_sha256_ ||
        snapshot.adapter_manifest_json_ != request.adapter_manifest_json_ ||
        snapshot.capabilities_json_ != request.capabilities_json_ ||
        snapshot.capabilities_sha256_ != request.capabilities_sha256_ ||
        snapshot.prompt_compiler_version_ != request.prompt_compiler_version_ ||
        snapshot.tokenizer_version_ != request.tokenizer_version_ ||
        snapshot.tool_presentation_json_ != request.tool_presentation_json_ ||
        snapshot.tool_presentation_sha256_ != request.tool_presentation_sha256_ ||
        snapshot.response_schema_json_ != request.response_schema_json_ ||
        snapshot.response_schema_sha256_ != request.response_schema_sha256_ ||
        snapshot.identity_rules_json_ != request.identity_rules_json_ ||
        snapshot.identity_rules_sha256_ != request.identity_rules_sha256_ ||
        snapshot.routing_snapshot_id_ != request.routing_snapshot_id_ ||
        snapshot.route_candidate_ordinal_ != request.route_candidate_ordinal_ ||
        snapshot.routing_authority_kind_ != request.routing_authority_kind_ ||
        snapshot.input_checkpoint_sha256_ != request.input_checkpoint_sha256_ || snapshot.created_at_ != request.created_at_)
      return std::unexpected(error(error_code::conflict, "generalized model attempt replay disagrees with frozen adapter"));
    if (auto committed = transaction.commit("commit generalized model attempt replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return value;
  }

  statement insert_attempt;
  if (auto prepared = insert_attempt.prepare(connection, R"sql(
INSERT INTO model_attempts (
 id, session_id, ordinal, provider, model, endpoint_adapter, routing_reason, status, started_at,
 registry_entry_version, registry_generation, discovery_snapshot_id, qualification_hash,
 turn_routing_snapshot_id, turn_route_candidate_ordinal, record_version, turn_id,
 continuation_ordinal, input_checkpoint_id, adapter_snapshot_id)
SELECT ?1, turns.session_id,
 coalesce((SELECT max(ordinal)+1 FROM model_attempts WHERE session_id=turns.session_id),1),
 ?2,?3,?4,?5,'running',?6,?7,?8,?9,?10,?11,?12,2,turns.id,?13,?14,?15
FROM agent_turns turns JOIN agent_sessions sessions ON sessions.id=turns.session_id
JOIN agent_turn_checkpoints checkpoints ON checkpoints.id=?14 AND checkpoints.turn_id=turns.id
WHERE turns.id=?16 AND turns.generation=?17 AND turns.run_control_generation=?18
 AND turns.cancellation_generation=?19
 AND turns.status IN ('prepared','model_pending','model_streaming','tool_results_recorded')
 AND turns.current_checkpoint_id=?14 AND checkpoints.content_sha256=?20 AND sessions.status='running'
 AND EXISTS (
   SELECT 1 FROM workflow_runs runs
   WHERE runs.id=turns.run_id AND runs.control_generation=?18 AND runs.cancellation_generation=?19
 )
 AND (SELECT count(*) FROM model_attempts WHERE session_id=turns.session_id) < sessions.maximum_model_attempts
 AND NOT EXISTS (SELECT 1 FROM model_attempts WHERE session_id=turns.session_id AND status='running')
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array values{std::pair{1, std::string_view(request.attempt_id_)},
                          std::pair{2, std::string_view(request.provider_)},
                          std::pair{3, std::string_view(request.model_)},
                          std::pair{4, std::string_view(request.endpoint_adapter_)},
                          std::pair{5, model_routing_reason_name(request.routing_reason_)},
                          std::pair{7, std::string_view(request.provenance_.registry_entry_version_)},
                          std::pair{8, std::string_view(request.provenance_.registry_generation_)},
                          std::pair{9, std::string_view(request.provenance_.discovery_snapshot_id_)},
                          std::pair{10, std::string_view(request.provenance_.qualification_hash_)},
                          std::pair{14, std::string_view(request.input_checkpoint_id_)},
                          std::pair{15, std::string_view(request.snapshot_id_)},
                          std::pair{16, std::string_view(request.turn_id_)},
                          std::pair{20, std::string_view(request.input_checkpoint_sha256_)}};
  for (const auto& [index, value] : values)
    if (auto bound = bind_text(connection, insert_attempt.get(), index, value, "bind generalized model attempt"); !bound)
      return std::unexpected(std::move(bound.error()));
  if (workflow_profile_authority) {
    if (sqlite3_bind_null(insert_attempt.get(), 11) != SQLITE_OK || sqlite3_bind_null(insert_attempt.get(), 12) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind workflow-profile model attempt routing authority"));
  } else {
    if (auto bound = bind_text(connection, insert_attempt.get(), 11, request.routing_snapshot_id_,
                               "bind generalized model attempt routing snapshot");
        !bound)
      return std::unexpected(std::move(bound.error()));
  }
  for (const auto& [index, value] :
       std::array{std::pair{6, static_cast<sqlite3_int64>(to_milliseconds(request.created_at_))},
                  std::pair{13, static_cast<sqlite3_int64>(request.continuation_ordinal_)},
                  std::pair{17, static_cast<sqlite3_int64>(request.expected_generation_)},
                  std::pair{18, static_cast<sqlite3_int64>(request.expected_run_control_generation_)},
                  std::pair{19, static_cast<sqlite3_int64>(request.expected_cancellation_generation_)}})
    if (sqlite3_bind_int64(insert_attempt.get(), index, value) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind generalized model attempt integer"));
  if (!workflow_profile_authority &&
      sqlite3_bind_int64(insert_attempt.get(), 12, static_cast<sqlite3_int64>(request.route_candidate_ordinal_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind generalized model attempt route candidate"));
  if (sqlite3_step(insert_attempt.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert generalized model attempt"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "turn, checkpoint, budget, or generation fence rejected attempt"));

  statement insert_snapshot;
  if (auto prepared = insert_snapshot.prepare(connection, R"sql(
INSERT INTO model_attempt_adapter_snapshots (
 id,attempt_id,turn_id,provider,model,adapter_profile,adapter_version,adapter_sha256,
 capabilities_json,capabilities_sha256,prompt_compiler_version,tokenizer_version,
 tool_presentation_sha256,response_schema_sha256,identity_rules_json,routing_snapshot_id,
 route_candidate_ordinal,input_checkpoint_sha256,created_at,record_version,response_schema_json,routing_authority_kind,
 adapter_manifest_json,tool_presentation_json,identity_rules_sha256)
VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,2,?20,?21,?22,?23,?24)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array snapshot_values{std::pair{1, std::string_view(request.snapshot_id_)},
                                   std::pair{2, std::string_view(request.attempt_id_)},
                                   std::pair{3, std::string_view(request.turn_id_)},
                                   std::pair{4, std::string_view(request.provider_)},
                                   std::pair{5, std::string_view(request.model_)},
                                   std::pair{6, std::string_view(request.adapter_profile_)},
                                   std::pair{7, std::string_view(request.adapter_version_)},
                                   std::pair{8, std::string_view(request.adapter_sha256_)},
                                   std::pair{9, std::string_view(request.capabilities_json_)},
                                   std::pair{10, std::string_view(request.capabilities_sha256_)},
                                   std::pair{11, std::string_view(request.prompt_compiler_version_)},
                                   std::pair{12, std::string_view(request.tokenizer_version_)},
                                   std::pair{13, std::string_view(request.tool_presentation_sha256_)},
                                   std::pair{14, std::string_view(request.response_schema_sha256_)},
                                   std::pair{15, std::string_view(request.identity_rules_json_)},
                                   std::pair{16, std::string_view(request.routing_snapshot_id_)},
                                   std::pair{18, std::string_view(request.input_checkpoint_sha256_)},
                                   std::pair{20, std::string_view(request.response_schema_json_)},
                                   std::pair{21, std::string_view(request.routing_authority_kind_)},
                                   std::pair{22, std::string_view(request.adapter_manifest_json_)},
                                   std::pair{23, std::string_view(request.tool_presentation_json_)},
                                   std::pair{24, std::string_view(request.identity_rules_sha256_)}};
  for (const auto& [index, value] : snapshot_values)
    if (auto bound = bind_text(connection, insert_snapshot.get(), index, value, "bind attempt adapter snapshot"); !bound)
      return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert_snapshot.get(), 17, static_cast<sqlite3_int64>(request.route_candidate_ordinal_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert_snapshot.get(), 19, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert_snapshot.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert generalized attempt adapter snapshot"));
  if (auto committed = transaction.commit("commit generalized model attempt freeze"); !committed)
    return std::unexpected(std::move(committed.error()));
  auto created = select_frozen_model_attempt(connection, request.attempt_id_);
  if (!created || !*created)
    return std::unexpected(created ? error(error_code::sqlite, "frozen generalized attempt is missing")
                                   : std::move(created.error()));
  return std::move(**created);
}

auto agent_turn_repository::dispatch_frozen_model_attempt(const dispatch_frozen_model_attempt_request& request)
    -> std::expected<model_attempt, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot dispatch a frozen model attempt in a closed database"));
  if (!is_canonical_uuid_v7(request.attempt_id_) || !is_canonical_uuid_v7(request.adapter_snapshot_id_) ||
      !is_canonical_uuid_v7(request.dispatch_effect_id_) || request.provider_request_id_.empty() ||
      request.provider_request_id_.size() > 512U || !valid_utf8(request.provider_request_id_) ||
      request.expected_generation_ == 0U)
    return std::unexpected(error(error_code::invalid_data, "frozen model dispatch identity or generation is invalid"));

  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin frozen generalized model dispatch"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto frozen = select_frozen_model_attempt(connection, request.attempt_id_);
  if (!frozen)
    return std::unexpected(std::move(frozen.error()));
  if (!*frozen || (**frozen).adapter_snapshot_.id_ != request.adapter_snapshot_id_)
    return std::unexpected(error(error_code::conflict, "frozen model dispatch lacks its exact adapter snapshot"));
  if (auto fenced = verify_live_turn_fence(connection, (**frozen).adapter_snapshot_.turn_id_, request.expected_generation_,
                                           request.expected_run_control_generation_, request.expected_cancellation_generation_);
      !fenced)
    return std::unexpected(std::move(fenced.error()));

  statement existing;
  if (auto prepared = existing.prepare(connection, R"sql(
SELECT id, provider_request_id, created_at FROM model_effects
WHERE attempt_id = ?1 AND ordinal = 1 AND kind = 'request_dispatched'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, existing.get(), 1, request.attempt_id_, "bind frozen dispatch replay"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto existing_step = sqlite3_step(existing.get());
  if (existing_step == SQLITE_ROW) {
    auto effect_id   = required_text(existing.get(), 0, "frozen dispatch effect id");
    auto provider_id = required_text(existing.get(), 1, "frozen dispatch provider request id");
    if (!effect_id || !provider_id || *effect_id != request.dispatch_effect_id_ || *provider_id != request.provider_request_id_ ||
        from_milliseconds(sqlite3_column_int64(existing.get(), 2)) != request.dispatched_at_ ||
        (**frozen).attempt_.provider_request_id_ != request.provider_request_id_)
      return std::unexpected(error(error_code::conflict, "frozen model dispatch replay disagrees with durable evidence"));
    if (auto committed = transaction.commit("commit frozen generalized model dispatch replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return (**frozen).attempt_;
  }
  if (existing_step != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "read frozen model dispatch replay"));

  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE model_attempts SET provider_request_id = ?1
WHERE id = ?2 AND status = 'running' AND record_version = 2 AND adapter_snapshot_id = ?3
  AND provider_request_id IS NULL
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] : std::array{std::pair{1, std::string_view(request.provider_request_id_)},
                                               std::pair{2, std::string_view(request.attempt_id_)},
                                               std::pair{3, std::string_view(request.adapter_snapshot_id_)}})
    if (auto bound = bind_text(connection, update.get(), index, value, "bind frozen model dispatch"); !bound)
      return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "frozen model attempt changed before dispatch"));

  statement effect;
  if (auto prepared = effect.prepare(connection, R"sql(
INSERT INTO model_effects (id, attempt_id, ordinal, kind, provider_request_id, created_at)
VALUES (?1, ?2, 1, 'request_dispatched', ?3, ?4)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] : std::array{std::pair{1, std::string_view(request.dispatch_effect_id_)},
                                               std::pair{2, std::string_view(request.attempt_id_)},
                                               std::pair{3, std::string_view(request.provider_request_id_)}})
    if (auto bound = bind_text(connection, effect.get(), index, value, "bind frozen dispatch effect"); !bound)
      return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(effect.get(), 4, to_milliseconds(request.dispatched_at_)) != SQLITE_OK ||
      sqlite3_step(effect.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert frozen generalized model dispatch"));
  if (auto committed = transaction.commit("commit frozen generalized model dispatch"); !committed)
    return std::unexpected(std::move(committed.error()));
  auto dispatched                 = (**frozen).attempt_;
  dispatched.provider_request_id_ = request.provider_request_id_;
  return dispatched;
}

auto agent_turn_repository::transition(const agent_turn_transition& request) -> std::expected<agent_turn, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot transition an agent turn in a closed database"));
  if (!is_canonical_uuid_v7(request.turn_id_) || request.expected_generation_ == 0U ||
      !legal_agent_turn_transition(request.expected_status_, request.target_status_))
    return std::unexpected(error(error_code::invalid_state, "agent turn transition is illegal"));
  auto*     connection = _database->_impl->connection;
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE agent_turns SET status = ?1, generation = generation + 1, updated_at = ?2
WHERE id = ?3 AND status = ?4 AND generation = ?5
  AND run_control_generation = ?6 AND cancellation_generation = ?7
  AND EXISTS (
    SELECT 1 FROM workflow_runs runs
    WHERE runs.id = agent_turns.run_id AND runs.control_generation = ?6
      AND runs.cancellation_generation = ?7
  )
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] :
       std::array{std::pair{1, agent_turn_status_name(request.target_status_)}, std::pair{3, std::string_view(request.turn_id_)},
                  std::pair{4, agent_turn_status_name(request.expected_status_)}})
    if (auto bound = bind_text(connection, update.get(), index, value, "bind agent turn transition"); !bound)
      return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(request.transitioned_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 5, static_cast<sqlite3_int64>(request.expected_generation_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 6, static_cast<sqlite3_int64>(request.expected_run_control_generation_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 7, static_cast<sqlite3_int64>(request.expected_cancellation_generation_)) != SQLITE_OK ||
      sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "transition generalized agent turn"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "agent turn transition lost a state or generation race"));
  auto result = select_agent_turn(connection, request.turn_id_);
  if (!result || !*result)
    return std::unexpected(result ? error(error_code::sqlite, "transitioned agent turn is missing") : std::move(result.error()));
  return std::move(**result);
}

auto agent_turn_repository::commit_terminal(const agent_turn_terminal_commit& request) -> std::expected<agent_turn, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot commit an agent turn terminal outcome in a closed database"));
  const auto complete = request.status_ == agent_turn_status::response_complete;
  if (!is_canonical_uuid_v7(request.turn_id_) || request.expected_generation_ == 0U ||
      !is_terminal_agent_turn_status(request.status_) || is_terminal_agent_turn_status(request.expected_status_) ||
      (complete && (!request.accepted_response_sha256_ || !valid_sha256(*request.accepted_response_sha256_) ||
                    !request.accepted_response_ref_ || request.accepted_response_ref_->empty() || request.failure_class_)) ||
      (!complete && (request.accepted_response_sha256_ || request.accepted_response_ref_ || !request.failure_class_ ||
                     request.failure_class_->empty())))
    return std::unexpected(error(error_code::invalid_data, "agent turn terminal authority is invalid"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin generalized agent turn terminal commitment"); !begun)
    return std::unexpected(std::move(begun.error()));
  if (auto fenced = verify_live_turn_fence(connection, request.turn_id_, request.expected_generation_,
                                           request.expected_run_control_generation_, request.expected_cancellation_generation_);
      !fenced)
    return std::unexpected(std::move(fenced.error()));
  auto existing = select_agent_turn(connection, request.turn_id_);
  if (!existing)
    return std::unexpected(std::move(existing.error()));
  if (!*existing)
    return std::unexpected(error(error_code::not_found, "agent turn does not exist"));
  if (is_terminal_agent_turn_status((**existing).status_)) {
    if ((**existing).status_ == request.status_ && (**existing).accepted_response_sha256_ == request.accepted_response_sha256_ &&
        (**existing).accepted_response_ref_ == request.accepted_response_ref_ &&
        (**existing).failure_class_ == request.failure_class_ && (**existing).completed_at_ == request.completed_at_) {
      if (auto committed = transaction.commit("commit generalized terminal replay"); !committed)
        return std::unexpected(std::move(committed.error()));
      return **existing;
    }
    return std::unexpected(error(error_code::conflict, "agent turn already has a different terminal outcome"));
  }
  if (complete) {
    constexpr std::string_view console_prefix  = "console-entry:";
    constexpr std::string_view activity_prefix = "activity-result:";
    const auto&                reference       = *request.accepted_response_ref_;
    const auto                 console_entry   = reference.starts_with(console_prefix);
    const auto                 activity_result = reference.starts_with(activity_prefix);
    const auto                 authority_id    = console_entry     ? std::string_view(reference).substr(console_prefix.size())
                                                 : activity_result ? std::string_view(reference).substr(activity_prefix.size())
                                                                   : std::string_view{};
    if ((!console_entry && !activity_result) || !is_canonical_uuid_v7(authority_id))
      return std::unexpected(error(error_code::invalid_data, "complete response reference kind or identity is invalid"));
    statement  authority;
    const auto sql = console_entry ? R"sql(
SELECT entries.content_json
FROM agent_turns turns
JOIN agent_sessions sessions ON sessions.id = turns.session_id
JOIN agent_context_snapshots contexts ON contexts.id = sessions.context_snapshot_id
JOIN console_entries entries ON entries.id = ?2 AND entries.console_session_id = contexts.console_session_id
JOIN console_turns accepted ON accepted.response_entry_id = entries.id
  AND accepted.console_session_id = contexts.console_session_id
  AND accepted.run_id = turns.run_id AND accepted.status = 'completed'
WHERE turns.id = ?1 AND entries.kind = 'assistant_output'
)sql"
                                   : R"sql(
SELECT activities.result_json
FROM agent_turns turns
JOIN activities ON activities.id = ?2 AND activities.id = turns.activity_id AND activities.run_id = turns.run_id
WHERE turns.id = ?1 AND activities.status IN ('running','completed') AND activities.result_json IS NOT NULL
)sql";
    if (auto prepared = authority.prepare(connection, sql); !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, authority.get(), 1, request.turn_id_, "bind complete response turn"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, authority.get(), 2, authority_id, "bind complete response authority"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(authority.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::conflict, "complete response authority is missing, foreign, or unaccepted"));
    auto content = required_text(authority.get(), 0, "complete response authority content");
    if (!content || crypto::sha256_hex(*content) != *request.accepted_response_sha256_)
      return std::unexpected(error(error_code::conflict, "complete response authority digest does not match content"));
  }
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE agent_turns
SET status = ?1, generation = generation + 1, accepted_response_sha256 = ?2,
    accepted_response_ref = ?3, failure_class = ?4, updated_at = ?5, completed_at = ?5
WHERE id = ?6 AND status = ?7 AND generation = ?8
  AND run_control_generation = ?9 AND cancellation_generation = ?10
  AND EXISTS (
    SELECT 1 FROM workflow_runs runs
    WHERE runs.id = agent_turns.run_id AND runs.control_generation = ?9
      AND runs.cancellation_generation = ?10
  )
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update.get(), 1, agent_turn_status_name(request.status_), "bind terminal status");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, update.get(), 2, request.accepted_response_sha256_, "bind response digest");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, update.get(), 3, request.accepted_response_ref_, "bind response reference");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, update.get(), 4, request.failure_class_, "bind turn failure class"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, update.get(), 6, request.turn_id_, "bind terminal turn"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound =
          bind_text(connection, update.get(), 7, agent_turn_status_name(request.expected_status_), "bind expected turn status");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 5, to_milliseconds(request.completed_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 8, static_cast<sqlite3_int64>(request.expected_generation_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 9, static_cast<sqlite3_int64>(request.expected_run_control_generation_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 10, static_cast<sqlite3_int64>(request.expected_cancellation_generation_)) != SQLITE_OK ||
      sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "commit generalized agent turn terminal outcome"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "agent turn terminal commitment lost a state or generation race"));
  if (auto committed = transaction.commit("commit generalized agent turn terminal outcome"); !committed)
    return std::unexpected(std::move(committed.error()));
  auto result = select_agent_turn(connection, request.turn_id_);
  if (!result || !*result)
    return std::unexpected(result ? error(error_code::sqlite, "terminal agent turn is missing") : std::move(result.error()));
  return std::move(**result);
}

auto agent_turn_repository::inspect(std::string_view principal, std::string_view turn_id,
                                    std::optional<std::string_view> console_session_id) const
    -> std::expected<std::optional<agent_turn_aggregate>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot inspect an agent turn in a closed database"));
  if (principal.empty() || !is_canonical_uuid_v7(turn_id) || (console_session_id && !is_canonical_uuid_v7(*console_session_id)))
    return std::unexpected(error(error_code::invalid_data, "agent turn inspection scope is invalid"));
  auto*     connection = _database->_impl->connection;
  statement authority;
  if (auto prepared = authority.prepare(connection, R"sql(
SELECT count(*)
FROM agent_turns turns
JOIN agent_sessions sessions ON sessions.id = turns.session_id
JOIN agent_context_snapshots context ON context.id = sessions.context_snapshot_id
JOIN console_sessions consoles ON consoles.id = context.console_session_id
WHERE turns.id = ?1 AND consoles.owner_principal = ?2
  AND (?3 IS NULL OR consoles.id = ?3)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, authority.get(), 1, turn_id, "bind inspected agent turn"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, authority.get(), 2, principal, "bind inspected agent owner"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (console_session_id) {
    if (auto bound = bind_text(connection, authority.get(), 3, *console_session_id, "bind inspected agent console"); !bound)
      return std::unexpected(std::move(bound.error()));
  } else if (sqlite3_bind_null(authority.get(), 3) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind optional inspected agent console"));
  }
  if (sqlite3_step(authority.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "authorize agent turn inspection"));
  if (sqlite3_column_int64(authority.get(), 0) != 1)
    return std::nullopt;
  auto turn = select_agent_turn(connection, turn_id);
  if (!turn || !*turn)
    return std::unexpected(turn ? error(error_code::conflict, "authorized agent turn disappeared") : std::move(turn.error()));
  agent_turn_aggregate result{.turn_ = std::move(**turn), .checkpoints_ = {}, .attempts_ = {}};
  statement            checkpoints;
  if (auto prepared = checkpoints.prepare(connection, R"sql(
SELECT id, turn_id, ordinal, kind, checkpoint_json, content_sha256, source_reference_sha256,
       context_references_json, entry_references_json, tool_call_references_json,
       artifact_references_json, remaining_budget_json, created_at
FROM agent_turn_checkpoints WHERE turn_id = ?1 ORDER BY ordinal
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, checkpoints.get(), 1, turn_id, "bind inspected turn checkpoints"); !bound)
    return std::unexpected(std::move(bound.error()));
  while (sqlite3_step(checkpoints.get()) == SQLITE_ROW) {
    auto checkpoint = read_agent_turn_checkpoint_row(connection, checkpoints.get());
    if (!checkpoint)
      return std::unexpected(std::move(checkpoint.error()));
    result.checkpoints_.push_back(std::move(*checkpoint));
  }
  if (result.checkpoints_.empty() || result.checkpoints_.front().id_ != result.turn_.initial_checkpoint_id_ ||
      result.checkpoints_.back().id_ != result.turn_.current_checkpoint_id_)
    return std::unexpected(error(error_code::conflict, "agent turn checkpoint chain is incomplete"));
  statement attempts;
  if (auto prepared = attempts.prepare(connection, R"sql(
SELECT id FROM model_attempts WHERE turn_id = ?1 AND record_version = 2 ORDER BY continuation_ordinal
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, attempts.get(), 1, turn_id, "bind inspected generalized attempts"); !bound)
    return std::unexpected(std::move(bound.error()));
  while (sqlite3_step(attempts.get()) == SQLITE_ROW) {
    auto id = required_text(attempts.get(), 0, "model_attempts.id");
    if (!id)
      return std::unexpected(std::move(id.error()));
    auto attempt = select_frozen_model_attempt(connection, *id);
    if (!attempt || !*attempt)
      return std::unexpected(attempt ? error(error_code::conflict, "generalized attempt is missing its adapter snapshot")
                                     : std::move(attempt.error()));
    result.attempts_.push_back(std::move(**attempt));
  }
  return result;
}

auto agent_turn_repository::compile_tool_results(const compile_agent_turn_tool_results_request& request) const
    -> std::expected<new_agent_turn_checkpoint, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot compile tool results from a closed database"));
  if (request.principal_.empty() || !is_canonical_uuid_v7(request.turn_id_) || !is_canonical_uuid_v7(request.checkpoint_id_) ||
      request.expected_generation_ == 0U)
    return std::unexpected(error(error_code::invalid_data, "tool-results compilation identity or generation is invalid"));

  auto* connection = _database->_impl->connection;
  auto  turn       = select_agent_turn(connection, request.turn_id_);
  if (!turn)
    return std::unexpected(std::move(turn.error()));
  if (!*turn)
    return std::unexpected(error(error_code::not_found, "tool-results turn does not exist"));
  if ((**turn).generation_ != request.expected_generation_ || (**turn).status_ != agent_turn_status::tool_results_recorded)
    return std::unexpected(error(error_code::conflict, "tool-results turn generation or state changed"));

  statement owner;
  if (auto prepared = owner.prepare(connection, R"sql(
SELECT contexts.id
FROM agent_turns turns
JOIN agent_sessions sessions ON sessions.id = turns.session_id
JOIN agent_context_snapshots contexts ON contexts.id = sessions.context_snapshot_id
JOIN console_sessions consoles ON consoles.id = contexts.console_session_id
JOIN workflow_runs runs ON runs.id = turns.run_id
WHERE turns.id = ?1 AND consoles.owner_principal = ?2
  AND runs.control_generation = turns.run_control_generation
  AND runs.cancellation_generation = turns.cancellation_generation
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, owner.get(), 1, request.turn_id_, "bind tool-results turn"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, owner.get(), 2, request.principal_, "bind tool-results owner"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(owner.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::not_found, "tool-results authority was not found"));

  auto source = select_agent_turn_checkpoint(connection, (**turn).current_checkpoint_id_);
  if (!source)
    return std::unexpected(std::move(source.error()));
  if (!*source || (**source).turn_id_ != request.turn_id_)
    return std::unexpected(error(error_code::conflict, "tool-results predecessor is missing or foreign"));

  std::string              tools_json{"["};
  std::vector<std::string> call_references;
  std::uint64_t            prior_batch{};
  std::uint64_t            prior_position{};
  statement                calls;
  if (auto prepared = calls.prepare(connection, R"sql(
SELECT id, batch_ordinal, batch_position, tool_name, arguments_json, arguments_sha256,
       status, result_json, result_sha256, error_json, authorization_json,
       CASE
         WHEN json_type(authorization_json, '$.decision') IS NOT NULL
           THEN json_type(authorization_json, '$.decision') = 'text'
                AND json_extract(authorization_json, '$.decision') = 'allow'
         ELSE json_type(authorization_json, '$.capability') = 'text'
              AND json_extract(authorization_json, '$.capability') = capability
       END
FROM tool_calls
WHERE turn_id = ?1 AND record_version = 2
ORDER BY batch_ordinal, batch_position
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, calls.get(), 1, request.turn_id_, "bind checkpointed tool calls"); !bound)
    return std::unexpected(std::move(bound.error()));
  while (sqlite3_step(calls.get()) == SQLITE_ROW) {
    std::array required{
        required_text(calls.get(), 0, "tool-results call id"),   required_text(calls.get(), 3, "tool-results name"),
        required_text(calls.get(), 4, "tool-results arguments"), required_text(calls.get(), 5, "tool-results arguments digest"),
        required_text(calls.get(), 6, "tool-results status"),    required_text(calls.get(), 10, "tool-results authorization")};
    const auto batch    = static_cast<std::uint64_t>(sqlite3_column_int64(calls.get(), 1));
    const auto position = static_cast<std::uint64_t>(sqlite3_column_int64(calls.get(), 2));
    if (std::ranges::any_of(required, [](const auto& value) { return !value; }) || batch == 0U || position == 0U ||
        (*required[4] != "tool_succeeded" && *required[4] != "tool_failed") || *required[3] != crypto::sha256_hex(*required[2]) ||
        !validate_canonical_json(connection, *required[2], 64U * 1024U, "object", "tool-results arguments") ||
        !validate_canonical_json(connection, *required[5], 64U * 1024U, "object", "tool-results authorization") ||
        sqlite3_column_int(calls.get(), 11) == 0 || (call_references.empty() && (batch != 1U || position != 1U)) ||
        (!call_references.empty() && (batch < prior_batch || (batch == prior_batch && position != prior_position + 1U) ||
                                      (batch > prior_batch && (batch != prior_batch + 1U || position != 1U)))))
      return std::unexpected(error(error_code::conflict, "tool-results batch is nonterminal, unauthorized, or out of order"));
    const auto terminal        = *required[4] == "tool_succeeded" ? optional_text(calls.get(), 7) : optional_text(calls.get(), 9);
    const auto terminal_digest = *required[4] == "tool_succeeded" ? optional_text(calls.get(), 8)
                                 : terminal                       ? std::optional{crypto::sha256_hex(*terminal)}
                                                                  : std::nullopt;
    if (!terminal || !terminal_digest || *terminal_digest != crypto::sha256_hex(*terminal) ||
        !validate_canonical_json(connection, *terminal, 1024U * 1024U, "object", "tool-results terminal content"))
      return std::unexpected(error(error_code::conflict, "tool-results terminal content failed digest validation"));
    if (!call_references.empty())
      tools_json += ',';
    tools_json += std::format(
        R"json({{"arguments":{},"arguments_sha256":{},"batch":{},"id":{},"name":{},"position":{},"status":{},"terminal":{},"terminal_sha256":{}}})json",
        *required[2], tool_json_string(*required[3]), batch, tool_json_string(*required[0]), tool_json_string(*required[1]),
        position, tool_json_string(*required[4]), *terminal, tool_json_string(*terminal_digest));
    call_references.push_back(std::move(*required[0]));
    prior_batch    = batch;
    prior_position = position;
  }
  tools_json += ']';
  if (call_references.empty() || (**source).tool_call_references_.size() >= call_references.size() ||
      !std::ranges::equal((**source).tool_call_references_,
                          std::span<const std::string>(call_references).first((**source).tool_call_references_.size())))
    return std::unexpected(error(error_code::conflict, "tool-results checkpoint has no new complete ordered batch"));

  statement budget;
  if (auto prepared = budget.prepare(connection, R"sql(
SELECT json_extract(turns.budget_json, '$.maximum_attempts'),
       json_extract(turns.budget_json, '$.maximum_fallbacks'),
       json_extract(turns.budget_json, '$.maximum_tokens'),
       json_extract(turns.budget_json, '$.maximum_tool_calls'),
       json_extract(turns.budget_json, '$.maximum_wall_time_ms'),
       (SELECT count(*) FROM model_attempts WHERE turn_id = turns.id AND record_version = 2),
       (SELECT count(*) FROM model_attempts WHERE turn_id = turns.id AND record_version = 2
        AND failure_class IN ('quota_exhausted','rate_limited_long','unavailable','transport_unreachable_pre_effect')),
       (SELECT coalesce(sum(input_tokens + output_tokens), 0) FROM model_usage
        JOIN model_attempts attempts ON attempts.id = model_usage.attempt_id
        WHERE attempts.turn_id = turns.id AND attempts.record_version = 2),
       (SELECT count(*) FROM tool_calls WHERE turn_id = turns.id AND record_version = 2),
       turns.deadline_at
FROM agent_turns turns WHERE turns.id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, budget.get(), 1, request.turn_id_, "bind tool-results budget"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(budget.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::conflict, "tool-results frozen budget is unavailable"));
  for (int index = 0; index < 9; ++index)
    if (sqlite3_column_type(budget.get(), index) != SQLITE_INTEGER || sqlite3_column_int64(budget.get(), index) < 0)
      return std::unexpected(error(error_code::conflict, "tool-results frozen budget is malformed"));
  const auto remaining = [&](int maximum, int consumed) {
    const auto ceiling = static_cast<std::uint64_t>(sqlite3_column_int64(budget.get(), maximum));
    const auto used    = static_cast<std::uint64_t>(sqlite3_column_int64(budget.get(), consumed));
    return ceiling - std::min(ceiling, used);
  };
  auto wall_remaining = static_cast<std::uint64_t>(sqlite3_column_int64(budget.get(), 4));
  if (sqlite3_column_type(budget.get(), 9) == SQLITE_INTEGER) {
    const auto deadline = sqlite3_column_int64(budget.get(), 9);
    const auto now      = to_milliseconds(request.created_at_);
    wall_remaining      = std::min(wall_remaining, deadline > now ? static_cast<std::uint64_t>(deadline - now) : std::uint64_t{});
  }
  const auto remaining_budget = std::format(
      R"json({{"maximum_attempts":{},"maximum_fallbacks":{},"maximum_tokens":{},"maximum_tool_calls":{},"maximum_wall_time_ms":{}}})json",
      remaining(0, 5), remaining(1, 6), remaining(2, 7), remaining(3, 8), wall_remaining);

  auto references = new_agent_turn_checkpoint{
      .id_                      = {},
      .kind_                    = {},
      .checkpoint_json_         = {},
      .content_sha256_          = {},
      .source_reference_sha256_ = {},
      .context_references_      = (**source).context_references_,
      .entry_references_        = (**source).entry_references_,
      .tool_call_references_    = call_references,
      .artifact_references_     = (**source).artifact_references_,
      .remaining_budget_json_   = {},
      .created_at_              = {},
  };
  const auto source_digest =
      agent_turn_checkpoint_source_digest(references.context_references_, references.entry_references_,
                                          references.tool_call_references_, references.artifact_references_);
  const auto references_json = checkpoint_source_manifest(references);
  const auto checkpoint_json = std::format(
      R"json({{"predecessor":{{"content_sha256":{},"id":{}}},"record_version":2,"references":{},"remaining_budget":{},"source_reference_sha256":{},"tool_calls":{}}})json",
      tool_json_string((**source).content_sha256_), tool_json_string((**source).id_), references_json, remaining_budget,
      tool_json_string(source_digest), tools_json);
  auto compiled = new_agent_turn_checkpoint{
      .id_                      = request.checkpoint_id_,
      .kind_                    = agent_turn_checkpoint_kind::tool_results,
      .checkpoint_json_         = checkpoint_json,
      .content_sha256_          = crypto::sha256_hex(checkpoint_json),
      .source_reference_sha256_ = source_digest,
      .context_references_      = std::move(references.context_references_),
      .entry_references_        = std::move(references.entry_references_),
      .tool_call_references_    = std::move(call_references),
      .artifact_references_     = std::move(references.artifact_references_),
      .remaining_budget_json_   = remaining_budget,
      .created_at_              = request.created_at_,
  };
  if (auto valid = validate_checkpoint(connection, compiled); !valid)
    return std::unexpected(error(error_code::conflict, "compiled tool results failed canonical validation"));
  return compiled;
}

auto agent_turn_repository::compile_handoff(const compile_agent_turn_handoff_request& request) const
    -> std::expected<new_agent_turn_checkpoint, error> {
  constexpr std::size_t maximum_handoff_bytes = 1024U * 1024U;
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot compile a handoff from a closed database"));
  if (request.principal_.empty() || !is_canonical_uuid_v7(request.turn_id_) ||
      !is_canonical_uuid_v7(request.input_checkpoint_id_) || !is_canonical_uuid_v7(request.checkpoint_id_) ||
      request.expected_generation_ == 0U)
    return std::unexpected(error(error_code::invalid_data, "handoff compilation identity or generation is invalid"));

  auto* connection = _database->_impl->connection;
  auto  turn       = select_agent_turn(connection, request.turn_id_);
  if (!turn)
    return std::unexpected(std::move(turn.error()));
  if (!*turn)
    return std::unexpected(error(error_code::not_found, "handoff turn does not exist"));
  if ((**turn).generation_ != request.expected_generation_ || (**turn).current_checkpoint_id_ != request.input_checkpoint_id_ ||
      is_terminal_agent_turn_status((**turn).status_))
    return std::unexpected(error(error_code::conflict, "handoff turn checkpoint or generation changed"));

  statement owner;
  if (auto prepared = owner.prepare(connection, R"sql(
SELECT contexts.id, contexts.console_session_id
FROM agent_turns turns
JOIN agent_sessions sessions ON sessions.id = turns.session_id
JOIN agent_context_snapshots contexts ON contexts.id = sessions.context_snapshot_id
JOIN console_sessions consoles ON consoles.id = contexts.console_session_id
WHERE turns.id = ?1 AND consoles.owner_principal = ?2
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, owner.get(), 1, request.turn_id_, "bind handoff turn"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, owner.get(), 2, request.principal_, "bind handoff owner"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(owner.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::not_found, "handoff authority was not found"));
  auto context_id = required_text(owner.get(), 0, "handoff context id");
  auto console_id = required_text(owner.get(), 1, "handoff console id");
  if (!context_id || !console_id)
    return std::unexpected(error(error_code::conflict, "handoff owner lineage is malformed"));

  auto source = select_agent_turn_checkpoint(connection, request.input_checkpoint_id_);
  if (!source)
    return std::unexpected(std::move(source.error()));
  if (!*source || (**source).turn_id_ != request.turn_id_)
    return std::unexpected(error(error_code::conflict, "handoff source checkpoint is missing or foreign"));
  const auto source_input = new_agent_turn_checkpoint{
      .id_                      = (**source).id_,
      .kind_                    = (**source).kind_,
      .checkpoint_json_         = (**source).checkpoint_json_,
      .content_sha256_          = (**source).content_sha256_,
      .source_reference_sha256_ = (**source).source_reference_sha256_,
      .context_references_      = (**source).context_references_,
      .entry_references_        = (**source).entry_references_,
      .tool_call_references_    = (**source).tool_call_references_,
      .artifact_references_     = (**source).artifact_references_,
      .remaining_budget_json_   = (**source).remaining_budget_json_,
      .created_at_              = (**source).created_at_,
  };
  if (auto valid = validate_checkpoint(connection, source_input); !valid)
    return std::unexpected(error(error_code::conflict, "handoff source checkpoint failed integrity validation"));
  if ((**source).context_references_ != std::vector<std::string>{*context_id})
    return std::unexpected(error(error_code::conflict, "handoff context authority is incomplete or foreign"));

  auto context = load_agent_context_snapshot(connection, (**turn).activity_id_);
  if (!context || !*context || (**context).id_ != *context_id)
    return std::unexpected(error(error_code::conflict, "handoff context authority is unavailable"));
  auto hydrated = rehydrate_agent_context(connection, **context);
  if (!hydrated)
    return std::unexpected(error(error_code::conflict, "handoff context digest validation failed"));
  if (auto valid = valid_bounded_json(connection, hydrated->rendered_context_json_, 1024U * 1024U, "handoff context payload");
      !valid)
    return std::unexpected(error(error_code::conflict, "handoff context payload failed integrity validation"));
  statement canonical_context;
  if (auto prepared = canonical_context.prepare(connection, "SELECT json(?1)"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, canonical_context.get(), 1, hydrated->rendered_context_json_, "bind handoff context");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(canonical_context.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "canonicalize handoff context"));
  auto context_payload = required_text(canonical_context.get(), 0, "handoff context payload");
  if (!context_payload)
    return std::unexpected(error(error_code::conflict, "handoff context payload is malformed"));

  std::unordered_map<std::string, agent_context_entry_ref> cited_entries;
  for (const auto& entry : (**context).entries_)
    cited_entries.emplace(entry.entry_id_, entry);

  std::string entries_json{"["};
  std::string decisions_json{"["};
  bool        first_entry    = true;
  bool        first_decision = true;
  for (std::size_t reference_index = 0; reference_index < (**source).entry_references_.size(); ++reference_index) {
    const auto& id = (**source).entry_references_[reference_index];
    statement   entry;
    if (auto prepared = entry.prepare(connection, R"sql(
SELECT entries.sequence, entries.kind, entries.content_json,
       EXISTS(SELECT 1 FROM console_turns
              WHERE response_entry_id = entries.id AND status = 'completed'),
       EXISTS(SELECT 1 FROM rpc_requests
              WHERE id = entries.rpc_request_id AND status = 'completed' AND response_ref = entries.id)
FROM console_entries entries
WHERE entries.id = ?1 AND entries.console_session_id = ?2
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, entry.get(), 1, id, "bind handoff entry"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, entry.get(), 2, *console_id, "bind handoff entry console"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(entry.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::conflict, "handoff transcript reference is missing or foreign"));
    auto kind    = required_text(entry.get(), 1, "handoff entry kind");
    auto content = required_text(entry.get(), 2, "handoff entry content");
    if (!kind || !content ||
        validate_canonical_json(connection, *content, 128U * 1024U, "object", "handoff entry content").has_value() == false)
      return std::unexpected(error(error_code::conflict, "handoff transcript content failed integrity validation"));
    const auto cited = cited_entries.find(id);
    if (cited != cited_entries.end() &&
        (cited->second.sequence_ != static_cast<std::uint64_t>(sqlite3_column_int64(entry.get(), 0)) ||
         cited->second.content_sha256_ != crypto::sha256_hex(*content)))
      return std::unexpected(error(error_code::conflict, "handoff cited transcript digest changed"));

    const auto item =
        std::format(R"json({{"content":{},"content_sha256":{},"id":{},"kind":{},"reference_ordinal":{},"sequence":{}}})json",
                    *content, tool_json_string(crypto::sha256_hex(*content)), tool_json_string(id), tool_json_string(*kind),
                    reference_index + 1U, sqlite3_column_int64(entry.get(), 0));
    if (*kind == "user_input") {
      if (cited == cited_entries.end())
        return std::unexpected(error(error_code::conflict, "handoff user input lacks cited context authority"));
      if (!first_entry)
        entries_json += ',';
      first_entry = false;
      entries_json += item;
    } else if (*kind == "assistant_output") {
      if (sqlite3_column_int(entry.get(), 3) == 0)
        return std::unexpected(error(error_code::conflict, "handoff assistant content is not accepted"));
      if (!first_entry)
        entries_json += ',';
      first_entry = false;
      entries_json += item;
    } else if (*kind == "command_result") {
      if (sqlite3_column_int(entry.get(), 4) == 0)
        return std::unexpected(error(error_code::conflict, "handoff decision is not durably accepted"));
      if (!first_decision)
        decisions_json += ',';
      first_decision = false;
      decisions_json += item;
    } else {
      return std::unexpected(error(error_code::conflict, "handoff transcript kind is not portable authority"));
    }
  }
  entries_json += ']';
  decisions_json += ']';

  std::string   tools_json{"["};
  std::uint64_t prior_batch{};
  std::uint64_t prior_position{};
  for (std::size_t index = 0; index < (**source).tool_call_references_.size(); ++index) {
    statement call;
    if (auto prepared = call.prepare(connection, R"sql(
SELECT batch_ordinal, batch_position, tool_name, arguments_json, arguments_sha256,
       status, result_json, result_sha256, error_json, authorization_json,
       CASE
         WHEN json_type(authorization_json, '$.decision') IS NOT NULL
           THEN json_type(authorization_json, '$.decision') = 'text'
                AND json_extract(authorization_json, '$.decision') = 'allow'
         ELSE json_type(authorization_json, '$.capability') = 'text'
              AND json_extract(authorization_json, '$.capability') = capability
       END
FROM tool_calls
WHERE id = ?1 AND record_version = 2 AND turn_id = ?2
  AND status IN ('tool_succeeded', 'tool_failed') AND completed_at IS NOT NULL
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, call.get(), 1, (**source).tool_call_references_[index], "bind handoff tool call");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, call.get(), 2, request.turn_id_, "bind handoff tool turn"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(call.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::conflict, "handoff tool result is missing, foreign, or nonterminal"));
    const auto batch         = static_cast<std::uint64_t>(sqlite3_column_int64(call.get(), 0));
    const auto position      = static_cast<std::uint64_t>(sqlite3_column_int64(call.get(), 1));
    auto       name          = required_text(call.get(), 2, "handoff tool name");
    auto       arguments     = required_text(call.get(), 3, "handoff tool arguments");
    auto       argument_hash = required_text(call.get(), 4, "handoff tool argument digest");
    auto       status        = required_text(call.get(), 5, "handoff tool status");
    auto       authorization = required_text(call.get(), 9, "handoff tool authorization");
    if (!name || !arguments || !argument_hash || !status || !authorization || *argument_hash != crypto::sha256_hex(*arguments) ||
        !validate_canonical_json(connection, *arguments, 64U * 1024U, "object", "handoff tool arguments") ||
        !validate_canonical_json(connection, *authorization, 64U * 1024U, "object", "handoff tool authorization") ||
        sqlite3_column_int(call.get(), 10) == 0 ||
        (index != 0U && (batch < prior_batch || (batch == prior_batch && position <= prior_position))))
      return std::unexpected(error(error_code::conflict, "handoff tool authority failed integrity or ordering validation"));
    prior_batch              = batch;
    prior_position           = position;
    const auto terminal_json = *status == "tool_succeeded" ? optional_text(call.get(), 6) : optional_text(call.get(), 8);
    if (!terminal_json)
      return std::unexpected(error(error_code::conflict, "handoff terminal tool content is missing"));
    const auto terminal_hash = *status == "tool_succeeded" ? optional_text(call.get(), 7)
                                                           : std::optional<std::string>{crypto::sha256_hex(*terminal_json)};
    if (!terminal_hash || *terminal_hash != crypto::sha256_hex(*terminal_json) ||
        !validate_canonical_json(connection, *terminal_json, 1024U * 1024U, "object", "handoff tool result"))
      return std::unexpected(error(error_code::conflict, "handoff terminal tool content failed digest validation"));
    if (index != 0U)
      tools_json += ',';
    tools_json += std::format(
        R"json({{"arguments":{},"arguments_sha256":{},"batch":{},"id":{},"name":{},"position":{},"status":{},"terminal":{},"terminal_sha256":{}}})json",
        *arguments, tool_json_string(*argument_hash), batch, tool_json_string((**source).tool_call_references_[index]),
        tool_json_string(*name), position, tool_json_string(*status), *terminal_json, tool_json_string(*terminal_hash));
  }
  tools_json += ']';

  std::string artifacts_json{"["};
  for (std::size_t index = 0; index < (**source).artifact_references_.size(); ++index) {
    statement artifact;
    if (auto prepared = artifact.prepare(connection, R"sql(
SELECT kind, title, content_sha256, byte_size, media_type, storage_class, inline_content
FROM artifacts WHERE id = ?1 AND run_id = ?2 AND (session_id IS NULL OR session_id = ?3)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, artifact.get(), 1, (**source).artifact_references_[index], "bind handoff artifact");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, artifact.get(), 2, (**turn).run_id_, "bind handoff artifact run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, artifact.get(), 3, (**turn).session_id_, "bind handoff artifact session"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(artifact.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::conflict, "handoff artifact is missing or unauthorized"));
    std::array required{required_text(artifact.get(), 0, "artifact kind"), required_text(artifact.get(), 1, "artifact title"),
                        required_text(artifact.get(), 2, "artifact digest"),
                        required_text(artifact.get(), 4, "artifact media type"),
                        required_text(artifact.get(), 5, "artifact storage class")};
    if (std::ranges::any_of(required, [](const auto& value) { return !value; }) || !valid_sha256(*required[2]))
      return std::unexpected(error(error_code::conflict, "handoff artifact metadata failed integrity validation"));
    if (*required[4] == "inline") {
      auto inline_content = required_text(artifact.get(), 6, "artifact inline content");
      if (!inline_content || inline_content->size() != static_cast<std::size_t>(sqlite3_column_int64(artifact.get(), 3)) ||
          crypto::sha256_hex(*inline_content) != *required[2])
        return std::unexpected(error(error_code::conflict, "handoff inline artifact content failed digest validation"));
    }
    if (index != 0U)
      artifacts_json += ',';
    artifacts_json +=
        std::format(R"json({{"byte_size":{},"content_sha256":{},"id":{},"kind":{},"media_type":{},"title":{}}})json",
                    sqlite3_column_int64(artifact.get(), 3), tool_json_string(*required[2]),
                    tool_json_string((**source).artifact_references_[index]), tool_json_string(*required[0]),
                    tool_json_string(*required[3]), tool_json_string(*required[1]));
  }
  artifacts_json += ']';

  std::string response_schema{"null"};
  statement   adapter;
  if (auto prepared = adapter.prepare(connection, R"sql(
SELECT snapshots.id, snapshots.response_schema_json, snapshots.response_schema_sha256, snapshots.capabilities_json,
       snapshots.capabilities_sha256, snapshots.identity_rules_json,
       snapshots.input_checkpoint_sha256, checkpoints.content_sha256, snapshots.record_version
FROM model_attempt_adapter_snapshots snapshots
JOIN model_attempts attempts ON attempts.id = snapshots.attempt_id
JOIN agent_turn_checkpoints checkpoints ON checkpoints.id = attempts.input_checkpoint_id
WHERE snapshots.turn_id = ?1
ORDER BY attempts.continuation_ordinal DESC LIMIT 1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, adapter.get(), 1, request.turn_id_, "bind handoff adapter turn"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto adapter_step = sqlite3_step(adapter.get());
  if (adapter_step == SQLITE_ROW) {
    std::array required{
        required_text(adapter.get(), 0, "adapter snapshot id"),         required_text(adapter.get(), 1, "response schema"),
        required_text(adapter.get(), 2, "response schema digest"),      required_text(adapter.get(), 3, "adapter capabilities"),
        required_text(adapter.get(), 4, "adapter capabilities digest"), required_text(adapter.get(), 5, "adapter identity rules"),
        required_text(adapter.get(), 6, "adapter checkpoint digest"),   required_text(adapter.get(), 7, "checkpoint digest")};
    if (std::ranges::any_of(required, [](const auto& value) { return !value; }) || sqlite3_column_int64(adapter.get(), 8) != 2 ||
        *required[2] != crypto::sha256_hex(*required[1]) || *required[4] != crypto::sha256_hex(*required[3]) ||
        *required[6] != *required[7] ||
        !validate_canonical_json(connection, *required[1], 128U * 1024U, "object", "adapter response schema") ||
        !validate_canonical_json(connection, *required[3], 64U * 1024U, "object", "adapter capabilities") ||
        !validate_canonical_json(connection, *required[5], 64U * 1024U, "object", "adapter identity rules"))
      return std::unexpected(error(error_code::conflict, "handoff adapter snapshot failed integrity validation"));
    response_schema = std::format(R"json({{"schema":{},"sha256":{},"snapshot_id":{}}})json", *required[1],
                                  tool_json_string(*required[2]), tool_json_string(*required[0]));
  } else if (adapter_step != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "read handoff adapter snapshot"));
  }

  auto      remaining_budget = (**source).remaining_budget_json_;
  statement budget;
  if (auto prepared = budget.prepare(connection, R"sql(
SELECT json_extract(turns.budget_json, '$.maximum_attempts'),
       json_extract(turns.budget_json, '$.maximum_fallbacks'),
       json_extract(turns.budget_json, '$.maximum_tokens'),
       json_extract(turns.budget_json, '$.maximum_tool_calls'),
       json_extract(turns.budget_json, '$.maximum_wall_time_ms'),
       (SELECT count(*) FROM model_attempts WHERE turn_id = turns.id AND record_version = 2),
       (SELECT count(*) FROM model_attempts WHERE turn_id = turns.id AND record_version = 2
        AND failure_class IN ('quota_exhausted','rate_limited_long','unavailable','transport_unreachable_pre_effect')),
       (SELECT coalesce(sum(input_tokens + output_tokens), 0) FROM model_usage
        JOIN model_attempts attempts ON attempts.id = model_usage.attempt_id
        WHERE attempts.turn_id = turns.id AND attempts.record_version = 2),
       (SELECT count(*) FROM tool_calls WHERE turn_id = turns.id AND record_version = 2),
       turns.deadline_at
FROM agent_turns turns WHERE turns.id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, budget.get(), 1, request.turn_id_, "bind handoff budget"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(budget.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::conflict, "handoff frozen budget is unavailable"));
  const auto complete_budget = std::ranges::all_of(std::views::iota(0, 9), [&](int index) {
    return sqlite3_column_type(budget.get(), index) == SQLITE_INTEGER && sqlite3_column_int64(budget.get(), index) >= 0;
  });
  if (complete_budget) {
    const auto remaining = [&](int maximum, int consumed) {
      const auto ceiling = static_cast<std::uint64_t>(sqlite3_column_int64(budget.get(), maximum));
      const auto used    = static_cast<std::uint64_t>(sqlite3_column_int64(budget.get(), consumed));
      return ceiling - std::min(ceiling, used);
    };
    auto wall_remaining = static_cast<std::uint64_t>(sqlite3_column_int64(budget.get(), 4));
    if (sqlite3_column_type(budget.get(), 9) == SQLITE_INTEGER) {
      const auto deadline = sqlite3_column_int64(budget.get(), 9);
      const auto now      = to_milliseconds(request.created_at_);
      wall_remaining = std::min(wall_remaining, deadline > now ? static_cast<std::uint64_t>(deadline - now) : std::uint64_t{});
    }
    remaining_budget = std::format(
        R"json({{"maximum_attempts":{},"maximum_fallbacks":{},"maximum_tokens":{},"maximum_tool_calls":{},"maximum_wall_time_ms":{}}})json",
        remaining(0, 5), remaining(1, 6), remaining(2, 7), remaining(3, 8), wall_remaining);
  }

  const auto references_json = checkpoint_source_manifest(source_input);
  const auto checkpoint_json = std::format(
      R"json({{"artifacts":{},"context":{{"payload":{},"snapshot_id":{},"snapshot_sha256":{}}},"decisions":{},"entries":{},"predecessor":{{"content_sha256":{},"id":{}}},"record_version":2,"references":{},"remaining_budget":{},"response_schema":{},"tool_calls":{}}})json",
      artifacts_json, *context_payload, tool_json_string((**context).id_), tool_json_string((**context).snapshot_sha256_),
      decisions_json, entries_json, tool_json_string((**source).content_sha256_), tool_json_string((**source).id_),
      references_json, remaining_budget, response_schema, tools_json);
  if (checkpoint_json.size() > maximum_handoff_bytes)
    return std::unexpected(error(error_code::invalid_data, "compiled handoff exceeds the portable checkpoint bound"));
  const auto compiled = new_agent_turn_checkpoint{
      .id_              = request.checkpoint_id_,
      .kind_            = agent_turn_checkpoint_kind::handoff,
      .checkpoint_json_ = checkpoint_json,
      .content_sha256_  = crypto::sha256_hex(checkpoint_json),
      .source_reference_sha256_ =
          agent_turn_checkpoint_source_digest((**source).context_references_, (**source).entry_references_,
                                              (**source).tool_call_references_, (**source).artifact_references_),
      .context_references_    = (**source).context_references_,
      .entry_references_      = (**source).entry_references_,
      .tool_call_references_  = (**source).tool_call_references_,
      .artifact_references_   = (**source).artifact_references_,
      .remaining_budget_json_ = remaining_budget,
      .created_at_            = request.created_at_,
  };
  if (auto valid = validate_checkpoint(connection, compiled); !valid)
    return std::unexpected(error(error_code::conflict, "compiled handoff failed canonical digest validation"));
  return compiled;
}

struct migrator::impl {
  std::filesystem::path         source;
  std::vector<loaded_migration> migrations;
};

database::database(std::unique_ptr<impl> implementation) : _impl(std::move(implementation)) {
}

database::~database()                                            = default;
database::database(database&& other) noexcept                    = default;
auto database::operator=(database&& other) noexcept -> database& = default;

auto database::open(options configuration) -> std::expected<database, error> {
  if (configuration.path_.empty()) {
    return std::unexpected(error(error_code::invalid_configuration, "database path cannot be empty"));
  }
  if (configuration.busy_timeout_.count() < 0 || configuration.busy_timeout_.count() > std::numeric_limits<int>::max()) {
    return std::unexpected(error(error_code::invalid_configuration, "busy timeout must fit a non-negative SQLite integer"));
  }

  auto implementation  = std::make_unique<impl>();
  implementation->path = std::move(configuration.path_);
  const auto path_text = implementation->path.string();
  auto       flags     = SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_URI;
  if (configuration.create_) {
    flags |= SQLITE_OPEN_CREATE;
  }
  if (sqlite3_open_v2(path_text.c_str(), &implementation->connection, flags, nullptr) != SQLITE_OK) {
    return std::unexpected(sqlite_error(implementation->connection, std::format("open database {}", path_text)));
  }

  sqlite3_extended_result_codes(implementation->connection, 1);
  if (sqlite3_busy_timeout(implementation->connection, static_cast<int>(configuration.busy_timeout_.count())) != SQLITE_OK) {
    return std::unexpected(sqlite_error(implementation->connection, "configure busy timeout"));
  }
  if (auto result = execute_sql(implementation->connection, "PRAGMA foreign_keys = ON", "enable foreign keys"); !result) {
    return std::unexpected(std::move(result.error()));
  }
  if (auto result = configure_journal(implementation->connection, path_text == ":memory:"); !result) {
    return std::unexpected(std::move(result.error()));
  }
  const auto synchronous =
      configuration.durability_ == durability::full ? "PRAGMA synchronous = FULL" : "PRAGMA synchronous = NORMAL";
  if (auto result = execute_sql(implementation->connection, synchronous, "configure synchronous durability"); !result) {
    return std::unexpected(std::move(result.error()));
  }
  return database(std::move(implementation));
}

auto database::is_open() const noexcept -> bool {
  return _impl != nullptr && _impl->connection != nullptr;
}

auto database::path() const noexcept -> const std::filesystem::path& {
  static const std::filesystem::path empty_path;
  return _impl == nullptr ? empty_path : _impl->path;
}

auto database::close() -> std::expected<void, error> {
  if (!is_open()) {
    return {};
  }
  if (sqlite3_close(_impl->connection) != SQLITE_OK) {
    return std::unexpected(sqlite_error(_impl->connection, "close database"));
  }
  _impl->connection = nullptr;
  return {};
}

migrator::migrator(std::unique_ptr<impl> implementation) : _impl(std::move(implementation)) {
}

migrator::~migrator()                                            = default;
migrator::migrator(migrator&& other) noexcept                    = default;
auto migrator::operator=(migrator&& other) noexcept -> migrator& = default;

auto migrator::load(std::filesystem::path source) -> std::expected<migrator, error> {
  std::error_code filesystem_error;
  auto            canonical_source = std::filesystem::canonical(source, filesystem_error);
  if (filesystem_error || !std::filesystem::is_directory(canonical_source, filesystem_error)) {
    return std::unexpected(
        error(error_code::io, std::format("migration source {} is not a readable directory", source.string())));
  }

  std::map<std::int64_t, migration_pair> pairs;
  for (std::filesystem::directory_iterator iterator(canonical_source, filesystem_error), end;
       iterator != end && !filesystem_error; iterator.increment(filesystem_error)) {
    if (!iterator->is_regular_file(filesystem_error)) {
      if (filesystem_error) {
        break;
      }
      continue;
    }
    const auto filename = iterator->path().filename().string();
    if (!filename.ends_with(".sql")) {
      continue;
    }

    auto parsed = migration_filename(iterator->path());
    if (!parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
    auto [version, description, is_up] = std::move(*parsed);
    auto& pair                         = pairs[version];
    if (!pair.description.empty() && pair.description != description) {
      return std::unexpected(
          error(error_code::invalid_migration, std::format("migration {} uses different up/down descriptions", version)));
    }
    pair.description = std::move(description);
    auto& direction  = is_up ? pair.up_path : pair.down_path;
    if (direction) {
      return std::unexpected(error(error_code::invalid_migration, std::format("migration {} has duplicate files", version)));
    }
    direction = iterator->path();
  }
  if (filesystem_error) {
    return std::unexpected(error(error_code::io, std::format("cannot enumerate migration source {}", canonical_source.string())));
  }

  auto implementation           = std::make_unique<impl>();
  implementation->source        = std::move(canonical_source);
  std::int64_t expected_version = 1;
  for (auto& [version, pair] : pairs) {
    if (version != expected_version) {
      return std::unexpected(
          error(error_code::sequence_gap, std::format("expected migration version {}, found {}", expected_version, version)));
    }
    if (!pair.up_path || !pair.down_path) {
      return std::unexpected(
          error(error_code::invalid_migration, std::format("migration {} must have matching up and down files", version)));
    }

    auto up_sql = read_file(*pair.up_path);
    if (!up_sql) {
      return std::unexpected(std::move(up_sql.error()));
    }
    auto down_sql = read_file(*pair.down_path);
    if (!down_sql) {
      return std::unexpected(std::move(down_sql.error()));
    }
    if (up_sql->starts_with("-- no-transaction") || down_sql->starts_with("-- no-transaction")) {
      return std::unexpected(
          error(error_code::invalid_migration, std::format("migration {} opts out of required transactions", version)));
    }

    auto sqlx_description = pair.description;
    std::ranges::replace(sqlx_description, '_', ' ');
    const auto checksum = crypto::sha384(*up_sql);
    implementation->migrations.push_back(loaded_migration{
        .version     = version,
        .description = std::move(sqlx_description),
        .up_path     = std::move(*pair.up_path),
        .down_path   = std::move(*pair.down_path),
        .up_sql      = std::move(*up_sql),
        .down_sql    = std::move(*down_sql),
        .checksum    = checksum,
    });
    ++expected_version;
  }
  return migrator(std::move(implementation));
}

auto migrator::run(database& target) const -> std::expected<std::size_t, error> {
  if (!target.is_open()) {
    return std::unexpected(error(error_code::closed, "cannot migrate a closed database"));
  }
  if (auto result = ensure_migrations_table(target._impl->connection); !result) {
    return std::unexpected(std::move(result.error()));
  }
  auto applied = read_applied(target._impl->connection);
  if (!applied) {
    return std::unexpected(std::move(applied.error()));
  }
  if (auto result = validate_applied(_impl->migrations, *applied); !result) {
    return std::unexpected(std::move(result.error()));
  }

  std::size_t applied_count = 0;
  for (const auto& migration : _impl->migrations) {
    if (std::ranges::find(*applied, migration.version, &applied_migration::version) != applied->end()) {
      continue;
    }
    if (auto result = apply_one(target._impl->connection, migration); !result) {
      return std::unexpected(std::move(result.error()));
    }
    ++applied_count;
  }
  return applied_count;
}

auto migrator::revert(database& target) const -> std::expected<std::optional<std::int64_t>, error> {
  if (!target.is_open()) {
    return std::unexpected(error(error_code::closed, "cannot migrate a closed database"));
  }
  if (auto result = ensure_migrations_table(target._impl->connection); !result) {
    return std::unexpected(std::move(result.error()));
  }
  auto applied = read_applied(target._impl->connection);
  if (!applied) {
    return std::unexpected(std::move(applied.error()));
  }
  if (auto result = validate_applied(_impl->migrations, *applied); !result) {
    return std::unexpected(std::move(result.error()));
  }
  if (applied->empty()) {
    return std::optional<std::int64_t>{};
  }

  const auto  version   = applied->back().version;
  const auto* migration = find_migration(_impl->migrations, version);
  if (migration == nullptr) {
    return std::unexpected(error(error_code::missing_migration, std::format("cannot revert missing migration {}", version)));
  }
  if (auto result = revert_one(target._impl->connection, *migration); !result) {
    return std::unexpected(std::move(result.error()));
  }
  return std::optional<std::int64_t>{version};
}

auto migrator::status(database& target) const -> std::expected<std::vector<migration_status>, error> {
  if (!target.is_open()) {
    return std::unexpected(error(error_code::closed, "cannot inspect a closed database"));
  }
  if (auto result = ensure_migrations_table(target._impl->connection); !result) {
    return std::unexpected(std::move(result.error()));
  }
  auto applied = read_applied(target._impl->connection);
  if (!applied) {
    return std::unexpected(std::move(applied.error()));
  }
  if (auto result = validate_applied(_impl->migrations, *applied); !result) {
    return std::unexpected(std::move(result.error()));
  }

  std::vector<migration_status> statuses;
  statuses.reserve(_impl->migrations.size());
  for (const auto& migration : _impl->migrations) {
    statuses.push_back(migration_status{
        .version_     = migration.version,
        .description_ = migration.description,
        .applied_     = std::ranges::find(*applied, migration.version, &applied_migration::version) != applied->end(),
    });
  }
  return statuses;
}

auto migrator::source() const noexcept -> const std::filesystem::path& {
  static const std::filesystem::path empty_path;
  return _impl == nullptr ? empty_path : _impl->source;
}

workflow_repository::workflow_repository(database& target, event_hook hook, definition_lookup_hook definition_hook) noexcept
    : _database(std::addressof(target)), _hook(std::move(hook)), _definition_lookup_hook(std::move(definition_hook)) {
}

auto workflow_repository::insert_definition(const workflow_definition& definition) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot insert a workflow definition into a closed database"));
  }
  auto version = sqlite_integer(definition.version_, "workflow definition version");
  if (!version) {
    return std::unexpected(std::move(version.error()));
  }

  auto*     connection = _database->_impl->connection;
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO workflow_definitions (
    id, name, version, source, source_sha256, lua_version, engine_version,
    capabilities_json, default_policy_json, origin, created_by_session_id, created_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)
)sql");
      !prepared) {
    return prepared;
  }

  auto* value = insert.get();
  if (auto bound = bind_text(connection, value, 1, definition.id_, "bind workflow definition id"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 2, definition.name_, "bind workflow definition name"); !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(value, 3, *version) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow definition version"));
  }
  if (auto bound = bind_text(connection, value, 4, definition.source_, "bind workflow definition source"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 5, definition.source_sha256_, "bind workflow definition hash"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 6, definition.lua_version_, "bind workflow definition Lua version"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 7, definition.engine_version_, "bind workflow definition engine version");
      !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 8, definition.capabilities_json_, "bind workflow definition capabilities");
      !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 9, definition.default_policy_json_, "bind workflow definition default policy");
      !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, value, 10, origin_name(definition.origin_), "bind workflow definition origin"); !bound) {
    return bound;
  }
  if (auto bound =
          bind_optional_text(connection, value, 11, definition.created_by_session_id_, "bind workflow definition author session");
      !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(value, 12, to_milliseconds(definition.created_at_)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow definition timestamp"));
  }
  if (sqlite3_step(value) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert workflow definition"));
  }
  return {};
}

auto workflow_repository::definition(std::string_view id) const -> std::expected<std::optional<workflow_definition>, error> {
  definition_lookup_hook lookup_hook;
  {
    std::scoped_lock lock(_hook_mutex);
    lookup_hook = _definition_lookup_hook;
  }
  if (lookup_hook) {
    lookup_hook();
  }
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a workflow definition from a closed database"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, name, version, source, source_sha256, lua_version, engine_version,
       capabilities_json, default_policy_json, origin, created_by_session_id, created_at
FROM workflow_definitions
WHERE id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind workflow definition lookup id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto result = sqlite3_step(query.get());
  if (result == SQLITE_DONE) {
    return std::optional<workflow_definition>{};
  }
  if (result != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read workflow definition"));
  }
  auto record = read_definition_row(query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  return std::optional<workflow_definition>{std::move(*record)};
}

auto workflow_repository::definitions_page(std::optional<std::string_view> after_id, std::size_t limit) const
    -> std::expected<std::vector<workflow_definition_summary>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot list workflow definitions from a closed database"));
  }
  if (limit == 0U || limit > 101U) {
    return std::unexpected(error(error_code::invalid_data, "workflow definition page limit is invalid"));
  }
  auto sql_limit = sqlite_integer(limit, "workflow definition page limit");
  if (!sql_limit) {
    return std::unexpected(std::move(sql_limit.error()));
  }

  auto*                      connection = _database->_impl->connection;
  std::optional<std::string> cursor_name;
  std::uint64_t              cursor_version{};
  std::optional<std::string> cursor_id;
  if (after_id) {
    statement boundary;
    if (auto prepared = boundary.prepare(connection, R"sql(
SELECT name, version, id
FROM workflow_definitions
WHERE id = ?1
)sql");
        !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, boundary.get(), 1, *after_id, "bind workflow definition page cursor"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    const auto result = sqlite3_step(boundary.get());
    if (result == SQLITE_DONE) {
      return std::unexpected(error(error_code::invalid_data, "workflow definition page cursor is invalid"));
    }
    if (result != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read workflow definition page cursor"));
    }
    auto name = required_text(boundary.get(), 0, "workflow_definitions.name");
    auto id   = required_text(boundary.get(), 2, "workflow_definitions.id");
    if (!name || !id) {
      return std::unexpected(error(error_code::sqlite, "workflow definition page cursor row is malformed"));
    }
    cursor_name    = std::move(*name);
    cursor_version = static_cast<std::uint64_t>(sqlite3_column_int64(boundary.get(), 1));
    cursor_id      = std::move(*id);
  }

  statement  query;
  const auto sql = after_id ? R"sql(
SELECT id, name, version, source_sha256, lua_version, engine_version, origin, created_at
FROM workflow_definitions
WHERE name > ?1
   OR (name = ?1 AND version > ?2)
   OR (name = ?1 AND version = ?2 AND id > ?3)
ORDER BY name ASC, version ASC, id ASC
LIMIT ?4
)sql"
                            : R"sql(
SELECT id, name, version, source_sha256, lua_version, engine_version, origin, created_at
FROM workflow_definitions
ORDER BY name ASC, version ASC, id ASC
LIMIT ?1
)sql";
  if (auto prepared = query.prepare(connection, sql); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (after_id) {
    auto cursor_version_value = sqlite_integer(cursor_version, "workflow definition page cursor version");
    if (!cursor_version_value) {
      return std::unexpected(std::move(cursor_version_value.error()));
    }
    if (auto bound = bind_text(connection, query.get(), 1, *cursor_name, "bind workflow definition cursor name"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(query.get(), 2, *cursor_version_value) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind workflow definition cursor version"));
    }
    if (auto bound = bind_text(connection, query.get(), 3, *cursor_id, "bind workflow definition cursor id"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(query.get(), 4, *sql_limit) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind workflow definition page limit"));
    }
  } else if (sqlite3_bind_int64(query.get(), 1, *sql_limit) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow definition page limit"));
  }

  std::vector<workflow_definition_summary> records;
  records.reserve(limit);
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      return records;
    }
    if (result != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "list workflow definitions"));
    }
    auto record = read_definition_summary_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    records.push_back(std::move(*record));
  }
}

auto workflow_repository::create_run(const new_workflow_run& request, std::optional<rpc_request_identity> rpc_request,
                                     started_payload_factory            payload_factory,
                                     std::optional<rpc_failure_outcome> deterministic_failure)
    -> std::expected<workflow_run, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot create a workflow run in a closed database"));
  }
  auto history_generation = sqlite_integer(request.history_generation_, "workflow history generation");
  if (!history_generation) {
    return std::unexpected(std::move(history_generation.error()));
  }
  auto* connection = _database->_impl->connection;
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin workflow run creation"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }

  const auto finish_rpc_failure = [&](std::string_view code, std::string_view message) -> std::expected<workflow_run, error> {
    const auto& identity = *rpc_request;
    statement   ledger;
    if (auto prepared = ledger.prepare(connection, R"sql(
INSERT INTO rpc_requests (request_id, principal, api_version, service, method, request_sha256, status,
                          error_code, error_message, created_at, completed_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, 'failed', ?7, ?8, ?9, ?9)
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    const std::array values{
        std::tuple{1, std::string_view(identity.request_id_), std::string_view("bind ledger request id")},
        std::tuple{2, std::string_view(identity.principal_), std::string_view("bind ledger principal")},
        std::tuple{3, std::string_view(identity.api_version_), std::string_view("bind ledger API version")},
        std::tuple{4, std::string_view(identity.service_), std::string_view("bind ledger service")},
        std::tuple{5, std::string_view(identity.method_), std::string_view("bind ledger method")},
        std::tuple{6, std::string_view(identity.request_sha256_), std::string_view("bind ledger request hash")},
        std::tuple{7, code, std::string_view("bind ledger error code")},
        std::tuple{8, message, std::string_view("bind ledger error message")},
    };
    for (const auto& [index, text, context] : values) {
      if (auto bound = bind_text(connection, ledger.get(), index, text, context); !bound) {
        rollback(connection);
        return std::unexpected(std::move(bound.error()));
      }
    }
    if (sqlite3_bind_int64(ledger.get(), 9, to_milliseconds(request.created_at_)) != SQLITE_OK ||
        sqlite3_step(ledger.get()) != SQLITE_DONE) {
      auto failure = constraint_error(connection, "insert durable RPC failure outcome");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
    if (auto committed = execute_sql(connection, "COMMIT", "commit RPC failure outcome"); !committed) {
      rollback(connection);
      return std::unexpected(std::move(committed.error()));
    }
    return std::unexpected(error(error_code::invalid_state, std::format("{}\n{}", code, message)));
  };

  if (rpc_request) {
    const auto& identity = *rpc_request;
    if (identity.principal_.empty() || identity.api_version_.empty() || identity.service_.empty() || identity.method_.empty() ||
        identity.request_sha256_.size() != 64U) {
      rollback(connection);
      return std::unexpected(error(error_code::invalid_data, "authenticated RPC operation identity is incomplete"));
    }
    std::optional<std::string> existing_status;
    std::optional<std::string> existing_response;
    std::optional<std::string> existing_code;
    std::optional<std::string> existing_message;
    {
      statement existing_request;
      if (auto prepared = existing_request.prepare(connection, R"sql(
SELECT api_version, service, method, request_sha256, status, response_ref, error_code, error_message
FROM rpc_requests
WHERE principal = ?1 AND request_id = ?2
)sql");
          !prepared) {
        rollback(connection);
        return std::unexpected(std::move(prepared.error()));
      }
      if (auto bound = bind_text(connection, existing_request.get(), 1, identity.principal_, "bind RPC principal"); !bound) {
        rollback(connection);
        return std::unexpected(std::move(bound.error()));
      }
      if (auto bound = bind_text(connection, existing_request.get(), 2, identity.request_id_, "bind RPC request id"); !bound) {
        rollback(connection);
        return std::unexpected(std::move(bound.error()));
      }
      const auto step = sqlite3_step(existing_request.get());
      if (step == SQLITE_ROW) {
        auto api_version = required_text(existing_request.get(), 0, "rpc_requests.api_version");
        auto service     = required_text(existing_request.get(), 1, "rpc_requests.service");
        auto method      = required_text(existing_request.get(), 2, "rpc_requests.method");
        auto hash        = required_text(existing_request.get(), 3, "rpc_requests.request_sha256");
        auto status      = required_text(existing_request.get(), 4, "rpc_requests.status");
        if (!api_version || !service || !method || !hash || !status) {
          rollback(connection);
          return std::unexpected(error(error_code::sqlite, "read durable RPC request outcome"));
        }
        existing_status = std::move(*status);
        if (*api_version != identity.api_version_ || *service != identity.service_ || *method != identity.method_ ||
            *hash != identity.request_sha256_) {
          rollback(connection);
          return std::unexpected(error(error_code::conflict, "request_id was already used for a different operation"));
        }
        if (*existing_status == "completed") {
          auto response = required_text(existing_request.get(), 5, "rpc_requests.response_ref");
          if (response) {
            existing_response = std::move(*response);
          }
        } else if (*existing_status == "failed") {
          auto code    = required_text(existing_request.get(), 6, "rpc_requests.error_code");
          auto message = required_text(existing_request.get(), 7, "rpc_requests.error_message");
          if (code) {
            existing_code = std::move(*code);
          }
          if (message) {
            existing_message = std::move(*message);
          }
        }
      } else if (step != SQLITE_DONE) {
        auto failure = sqlite_error(connection, "read durable RPC request");
        rollback(connection);
        return std::unexpected(std::move(failure));
      }
    }

    if (existing_status) {
      if (*existing_status == "failed") {
        if (!existing_code || !existing_message) {
          rollback(connection);
          return std::unexpected(error(error_code::sqlite, "read durable RPC failure outcome"));
        }
        if (auto committed = execute_sql(connection, "COMMIT", "commit RPC failure replay"); !committed) {
          rollback(connection);
          return std::unexpected(std::move(committed.error()));
        }
        return std::unexpected(error(error_code::invalid_state, std::format("{}\n{}", *existing_code, *existing_message)));
      }
      if (*existing_status != "completed") {
        rollback(connection);
        return std::unexpected(error(error_code::invalid_state, "durable RPC request outcome is not replayable"));
      }
      if (!existing_response) {
        rollback(connection);
        return std::unexpected(error(error_code::sqlite, "read durable RPC response reference"));
      }
      auto replayed = initial_run_projection(connection, *existing_response);
      if (!replayed) {
        rollback(connection);
        return std::unexpected(std::move(replayed.error()));
      }
      if (!*replayed) {
        rollback(connection);
        return std::unexpected(error(error_code::sqlite, "durable RPC response references a missing workflow run"));
      }
      auto result = std::move(**replayed);
      if (auto committed = execute_sql(connection, "COMMIT", "commit RPC success replay"); !committed) {
        rollback(connection);
        return std::unexpected(std::move(committed.error()));
      }
      return result;
    }
    if (identity.request_id_.empty()) {
      return finish_rpc_failure("invalid_argument", "request_id is required");
    }
    if (!is_canonical_uuid_v7(identity.request_id_)) {
      return finish_rpc_failure("invalid_argument", "request_id must be a canonical UUIDv7");
    }
    if (deterministic_failure) {
      return finish_rpc_failure(deterministic_failure->error_code_, deterministic_failure->error_message_);
    }
  } else if (deterministic_failure) {
    rollback(connection);
    return std::unexpected(error(error_code::invalid_data, "deterministic RPC failure requires an authenticated request"));
  }

  std::string started_payload = request.started_payload_json_;
  if (rpc_request && payload_factory) {
    if (request.definition_id_.empty()) {
      return finish_rpc_failure("invalid_argument", "workflow_definition_id is required");
    }
    auto stored_definition = definition(request.definition_id_);
    if (!stored_definition) {
      rollback(connection);
      return std::unexpected(std::move(stored_definition.error()));
    }
    if (!*stored_definition) {
      return finish_rpc_failure("not_found", "workflow definition does not exist");
    }
    auto payload = payload_factory(**stored_definition);
    if (!payload) {
      rollback(connection);
      return std::unexpected(std::move(payload.error()));
    }
    started_payload = std::move(*payload);
  }

  if (request.parent_run_id_ && request.continued_from_run_id_) {
    rollback(connection);
    return std::unexpected(error(error_code::invalid_data, "a workflow run cannot be both a child and a continuation"));
  }
  if (request.parent_command_key_.has_value() != request.parent_run_id_.has_value()) {
    rollback(connection);
    return std::unexpected(
        error(error_code::invalid_data, "a child workflow run and its parent command key are required together"));
  }

  std::string root_run_id = request.id_;
  const auto& lineage_id  = request.parent_run_id_ ? request.parent_run_id_ : request.continued_from_run_id_;
  if (lineage_id) {
    auto lineage = run(*lineage_id);
    if (!lineage) {
      rollback(connection);
      return std::unexpected(std::move(lineage.error()));
    }
    if (!*lineage) {
      rollback(connection);
      return std::unexpected(error(error_code::not_found, std::format("lineage workflow run {} does not exist", *lineage_id)));
    }
    root_run_id = (**lineage).root_run_id_;
    if (request.root_run_id_ && *request.root_run_id_ != root_run_id) {
      rollback(connection);
      return std::unexpected(error(error_code::invalid_data, "workflow run root does not match its lineage"));
    }
    if (request.continued_from_run_id_ && request.history_generation_ != (**lineage).history_generation_ + 1) {
      rollback(connection);
      return std::unexpected(error(error_code::invalid_data, "continued workflow run has the wrong history generation"));
    }
  } else if (request.root_run_id_ && *request.root_run_id_ != request.id_) {
    rollback(connection);
    return std::unexpected(error(error_code::invalid_data, "a root workflow run must identify itself as its root"));
  }

  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO workflow_runs (
    id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
    history_generation, parent_command_key, status, input_json,
    policy_snapshot_json, budget_snapshot_json, auto_resume, created_at, updated_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, 'pending', ?8, ?9, ?10, ?11, ?12, ?12)
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  auto*      value         = insert.get();
  const auto bind_run_text = [connection, value](int index, std::string_view text,
                                                 std::string_view context) -> std::expected<void, error> {
    return bind_text(connection, value, index, text, context);
  };
  if (auto bound = bind_run_text(1, request.id_, "bind workflow run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_run_text(2, request.definition_id_, "bind workflow run definition id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, value, 3, request.parent_run_id_, "bind workflow parent run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_run_text(4, root_run_id, "bind workflow root run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, value, 5, request.continued_from_run_id_, "bind continued workflow run id");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(value, 6, *history_generation) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind workflow history generation"));
  }
  if (auto bound = bind_optional_text(connection, value, 7, request.parent_command_key_, "bind parent command key"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_run_text(8, request.input_json_, "bind workflow run input"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_run_text(9, request.policy_snapshot_json_, "bind workflow run policy"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_run_text(10, request.budget_snapshot_json_, "bind workflow run budget"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int(value, 11, request.auto_resume_ ? 1 : 0) != SQLITE_OK ||
      sqlite3_bind_int64(value, 12, to_milliseconds(request.created_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind workflow run creation values"));
  }
  if (sqlite3_step(value) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "insert workflow run");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }

  auto initial_event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = request.id_,
      .sequence_           = 1,
      .event_type_         = "workflow.started",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = std::move(started_payload),
      .created_at_         = request.created_at_,
  };
  if (auto event_result = insert_event(connection, initial_event); !event_result) {
    auto failure = std::move(event_result.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (rpc_request) {
    const auto& identity = *rpc_request;
    statement   ledger;
    if (auto prepared = ledger.prepare(connection, R"sql(
INSERT INTO rpc_requests (
    request_id, principal, api_version, service, method, request_sha256,
    status, response_type, response_ref, created_at, completed_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, 'completed',
          'centurion.v1.StartRunResponse', ?7, ?8, ?8)
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    const std::array values{
        std::tuple{1, std::string_view(identity.request_id_), std::string_view("bind ledger request id")},
        std::tuple{2, std::string_view(identity.principal_), std::string_view("bind ledger principal")},
        std::tuple{3, std::string_view(identity.api_version_), std::string_view("bind ledger API version")},
        std::tuple{4, std::string_view(identity.service_), std::string_view("bind ledger service")},
        std::tuple{5, std::string_view(identity.method_), std::string_view("bind ledger method")},
        std::tuple{6, std::string_view(identity.request_sha256_), std::string_view("bind ledger request hash")},
        std::tuple{7, std::string_view(request.id_), std::string_view("bind ledger response reference")},
    };
    for (const auto& [index, text, context] : values) {
      if (auto bound = bind_text(connection, ledger.get(), index, text, context); !bound) {
        rollback(connection);
        return std::unexpected(std::move(bound.error()));
      }
    }
    if (sqlite3_bind_int64(ledger.get(), 8, to_milliseconds(request.created_at_)) != SQLITE_OK ||
        sqlite3_step(ledger.get()) != SQLITE_DONE) {
      auto failure = constraint_error(connection, "insert durable RPC request outcome");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
  }
  auto created = run(request.id_);
  if (!created) {
    rollback(connection);
    return std::unexpected(std::move(created.error()));
  }
  if (!*created) {
    rollback(connection);
    return std::unexpected(error(error_code::sqlite, "created workflow run cannot be read back"));
  }
  auto result = std::move(**created);
  if (auto committed = execute_sql(connection, "COMMIT", "commit workflow run creation"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  {
    // Load a snapshot of the hook under the mutex so that clear_event_hook()
    // on another thread cannot race with this read.  The invocation happens
    // outside the mutex to keep it non-blocking for the caller.
    event_hook snap;
    {
      std::scoped_lock lock(_hook_mutex);
      snap = _hook;
    }
    if (snap) {
      snap(request.id_, 1U);
    }
  }
  return result;
}

auto workflow_repository::transition_run(const run_transition& request) -> std::expected<workflow_run, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot transition a workflow run in a closed database"));
  }
  if (!transition_allowed(request.expected_status_, request.target_status_)) {
    return std::unexpected(error(error_code::invalid_state,
                                 std::format("workflow run cannot transition from {} to {}",
                                             status_name(request.expected_status_), status_name(request.target_status_))));
  }
  if (request.target_status_ == run_status::completed && !request.result_json_) {
    return std::unexpected(error(error_code::invalid_data, "a completed workflow run requires result JSON"));
  }
  if ((request.target_status_ == run_status::failed || request.target_status_ == run_status::nondeterministic) &&
      !request.error_json_) {
    return std::unexpected(error(error_code::invalid_data, "a failed workflow run requires error JSON"));
  }
  if (request.target_status_ != run_status::completed && request.result_json_) {
    return std::unexpected(error(error_code::invalid_data, "only a completed workflow run can store result JSON"));
  }
  if (request.target_status_ == run_status::completed && request.error_json_) {
    return std::unexpected(error(error_code::invalid_data, "a completed workflow run cannot store error JSON"));
  }
  if (!is_terminal(request.target_status_) && request.target_status_ != run_status::suspended && request.error_json_) {
    return std::unexpected(error(error_code::invalid_data, "only a suspended or terminal workflow run can store error JSON"));
  }
  auto expected_sequence = sqlite_integer(request.expected_sequence_, "expected workflow event sequence");
  if (!expected_sequence) {
    return std::unexpected(std::move(expected_sequence.error()));
  }

  auto* connection = _database->_impl->connection;
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin workflow run transition"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto current = run(request.run_id_);
  if (!current) {
    rollback(connection);
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, std::format("workflow run {} does not exist", request.run_id_)));
  }
  const auto replaces_pause_with_cancel = (**current).control_intent_ == run_control_intent::pause &&
                                          request.expected_status_ == run_status::paused &&
                                          request.target_status_ == run_status::cancelled;
  if ((**current).control_intent_ && !replaces_pause_with_cancel) {
    rollback(connection);
    return std::unexpected(error(error_code::invalid_state, "workflow control intent prevents ordinary transition"));
  }
  if ((**current).status_ != request.expected_status_ || (**current).last_event_sequence_ != request.expected_sequence_) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run state or event sequence changed"));
  }

  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = ?1,
    result_json = ?2,
    error_json = ?3,
    control_intent = CASE WHEN ?1 = 'paused' THEN 'pause' WHEN ?1 = 'cancelled' THEN 'cancel' ELSE control_intent END,
    control_generation = control_generation + CASE WHEN ?1 IN ('paused', 'cancelled') THEN 1 ELSE 0 END,
    control_origin_run_id = CASE WHEN ?1 IN ('paused', 'cancelled') THEN id ELSE control_origin_run_id END,
    control_requested_at = CASE WHEN ?1 IN ('paused', 'cancelled') THEN ?4 ELSE control_requested_at END,
    cancellation_generation = cancellation_generation + CASE WHEN ?1 = 'cancelled' THEN 1 ELSE 0 END,
    resume_count = resume_count + CASE WHEN ?6 = 'suspended' AND ?1 = 'runnable' THEN 1 ELSE 0 END,
    replay_count = replay_count + ?8,
    started_at = CASE WHEN ?1 = 'running' THEN COALESCE(started_at, ?4) ELSE started_at END,
    suspended_at = CASE WHEN ?1 = 'suspended' THEN ?4 ELSE suspended_at END,
    completed_at = CASE WHEN ?1 IN ('completed', 'failed', 'cancelled', 'nondeterministic') THEN ?4 ELSE completed_at END,
    updated_at = ?4
WHERE id = ?5 AND status = ?6 AND last_event_sequence = ?7
  AND (control_intent IS NULL OR (?6 = 'paused' AND control_intent = 'pause' AND ?1 = 'cancelled'))
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  auto* value = update.get();
  if (auto bound = bind_text(connection, value, 1, status_name(request.target_status_), "bind target workflow status"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, value, 2, request.result_json_, "bind workflow result"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, value, 3, request.error_json_, "bind workflow error"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(value, 4, to_milliseconds(request.created_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind workflow transition timestamp"));
  }
  if (auto bound = bind_text(connection, value, 5, request.run_id_, "bind transitioned workflow run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, value, 6, status_name(request.expected_status_), "bind expected workflow status");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(value, 7, *expected_sequence) != SQLITE_OK ||
      sqlite3_bind_int(value, 8, request.record_replay_ ? 1 : 0) != SQLITE_OK || sqlite3_step(value) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "update workflow run projection");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run state or event sequence changed"));
  }

  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = request.run_id_,
      .sequence_           = request.expected_sequence_ + 1,
      .event_type_         = request.event_type_,
      .command_key_        = request.command_key_,
      .activity_id_        = request.activity_id_,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = request.causation_event_id_,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = request.payload_json_,
      .created_at_         = request.created_at_,
  };
  if (auto event_result = insert_event(connection, event); !event_result) {
    auto failure = std::move(event_result.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit workflow run transition"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  {
    event_hook snap;
    {
      std::scoped_lock lock(_hook_mutex);
      snap = _hook;
    }
    if (snap) {
      snap(request.run_id_, request.expected_sequence_ + 1U);
    }
  }

  auto updated = run(request.run_id_);
  if (!updated) {
    return std::unexpected(std::move(updated.error()));
  }
  if (!*updated) {
    return std::unexpected(error(error_code::sqlite, "transitioned workflow run cannot be read back"));
  }
  return std::move(**updated);
}

auto workflow_repository::run(std::string_view id) const -> std::expected<std::optional<workflow_run>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a workflow run from a closed database"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, status, input_json, result_json,
       error_json, policy_snapshot_json, budget_snapshot_json, auto_resume,
       control_intent, control_generation, control_origin_run_id,
       control_requested_at, cancellation_generation, replay_count, resume_count,
       last_event_sequence, started_at, suspended_at,
       completed_at, created_at, updated_at
FROM workflow_runs
WHERE id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind workflow run lookup id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto result = sqlite3_step(query.get());
  if (result == SQLITE_DONE) {
    return std::optional<workflow_run>{};
  }
  if (result != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read workflow run"));
  }
  auto record = read_run_row(query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  return std::optional<workflow_run>{std::move(*record)};
}

auto workflow_repository::non_terminal_runs() const -> std::expected<std::vector<workflow_run>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot scan workflow runs in a closed database"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, status, input_json, result_json,
       error_json, policy_snapshot_json, budget_snapshot_json, auto_resume,
       control_intent, control_generation, control_origin_run_id,
       control_requested_at, cancellation_generation, replay_count, resume_count,
       last_event_sequence, started_at, suspended_at,
       completed_at, created_at, updated_at
FROM workflow_runs
WHERE status NOT IN ('completed', 'failed', 'cancelled', 'nondeterministic')
ORDER BY created_at, id
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  std::vector<workflow_run> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return result;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "scan non-terminal workflow runs"));
    }
    auto record = read_run_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    result.push_back(std::move(*record));
  }
}

auto workflow_repository::runnable_runs() const -> std::expected<std::vector<workflow_run>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot scan runnable workflow runs in a closed database"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, status, input_json, result_json,
       error_json, policy_snapshot_json, budget_snapshot_json, auto_resume,
       control_intent, control_generation, control_origin_run_id,
       control_requested_at, cancellation_generation, replay_count, resume_count,
       last_event_sequence, started_at, suspended_at,
       completed_at, created_at, updated_at
FROM workflow_runs
WHERE status = 'runnable' AND control_intent IS NULL
ORDER BY created_at, id
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  std::vector<workflow_run> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return result;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "scan runnable workflow runs"));
    }
    auto record = read_run_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    result.push_back(std::move(*record));
  }
}

auto workflow_repository::events(std::string_view run_id, std::uint64_t after_sequence) const
    -> std::expected<std::vector<workflow_event>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read workflow events from a closed database"));
  }
  auto sequence = sqlite_integer(after_sequence, "workflow event cursor");
  if (!sequence) {
    return std::unexpected(std::move(sequence.error()));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, run_id, sequence, event_type, command_key, activity_id,
       interaction_id, causation_event_id, correlation_id, payload_json, created_at
FROM workflow_events
WHERE run_id = ?1 AND sequence > ?2
ORDER BY sequence
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, run_id, "bind workflow event run id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(query.get(), 2, *sequence) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind workflow event cursor"));
  }

  std::vector<workflow_event> records;
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read workflow events"));
    }
    auto record = read_event_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    records.push_back(std::move(*record));
  }
  return records;
}

activity_repository::activity_repository(database& target, event_hook hook) noexcept
    : _database(std::addressof(target)), _hook(std::move(hook)) {
}

auto activity_repository::find(std::string_view id) const -> std::expected<std::optional<activity>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read an activity from a closed database"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, run_id, command_key, activity_type, effect_class, idempotency_key,
       reconciliation_policy_json, late_result_policy_json, status, input_json,
       input_sha256, result_json, error_json, retry_policy_json, timeout_at,
       next_attempt_at, lease_owner, lease_expires_at, heartbeat_at,
       lease_generation, cancellation_generation, attempt_count, created_at,
       started_at, completed_at
FROM activities
WHERE id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind activity lookup id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto result = sqlite3_step(query.get());
  if (result == SQLITE_DONE) {
    return std::optional<activity>{};
  }
  if (result != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read activity"));
  }
  auto record = read_activity_row(query.get());
  if (!record) {
    return std::unexpected(std::move(record.error()));
  }
  return std::optional<activity>{std::move(*record)};
}

auto activity_repository::attempts(std::string_view activity_id) const -> std::expected<std::vector<activity_attempt>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read activity attempts from a closed database"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, activity_id, ordinal, worker_id, lease_generation, dispatch_state,
       status, error_class, error_message, retry_after_at, started_at,
       heartbeat_at, completed_at
FROM activity_attempts
WHERE activity_id = ?1
ORDER BY ordinal
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, activity_id, "bind activity attempt parent id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<activity_attempt> records;
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read activity attempts"));
    }
    auto record = read_attempt_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    records.push_back(std::move(*record));
  }
  return records;
}

auto activity_repository::timers(std::string_view activity_id) const -> std::expected<std::vector<durable_timer>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read durable timers from a closed database"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, activity_id, fire_at, status, created_at, fired_at
FROM durable_timers
WHERE activity_id = ?1
ORDER BY created_at, id
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, activity_id, "bind durable timer activity id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<durable_timer> records;
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read durable timers"));
    }
    auto record = read_timer_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    records.push_back(std::move(*record));
  }
  return records;
}

auto activity_repository::schedule(const schedule_activity_request& request) -> std::expected<activity, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot schedule an activity in a closed database"));
  }
  if (request.expected_run_status_ != run_status::running) {
    return std::unexpected(error(error_code::invalid_state, "sequential activity scheduling requires a running workflow"));
  }
  auto expected_sequence = sqlite_integer(request.expected_run_sequence_, "expected workflow event sequence");
  if (!expected_sequence) {
    return std::unexpected(std::move(expected_sequence.error()));
  }
  auto* connection = _database->_impl->connection;
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity scheduling"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }

  statement replay_query;
  if (auto prepared = replay_query.prepare(connection, R"sql(
SELECT id, run_id, command_key, activity_type, effect_class, idempotency_key,
       reconciliation_policy_json, late_result_policy_json, status, input_json,
       input_sha256, result_json, error_json, retry_policy_json, timeout_at,
       next_attempt_at, lease_owner, lease_expires_at, heartbeat_at,
       lease_generation, cancellation_generation, attempt_count, created_at,
       started_at, completed_at
FROM activities
WHERE run_id = ?1 AND command_key = ?2
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, replay_query.get(), 1, request.run_id_, "bind scheduled activity run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, replay_query.get(), 2, request.command_key_, "bind scheduled activity command key");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  const auto replay_result = sqlite3_step(replay_query.get());
  if (replay_result == SQLITE_ROW) {
    auto existing = read_activity_row(replay_query.get());
    rollback(connection);
    if (!existing) {
      return std::unexpected(std::move(existing.error()));
    }
    if (existing->id_ != request.id_ || existing->activity_type_ != request.activity_type_ ||
        existing->effect_ != request.effect_ || existing->idempotency_key_ != request.idempotency_key_ ||
        existing->reconciliation_policy_json_ != request.reconciliation_policy_json_ ||
        existing->late_result_policy_json_ != request.late_result_policy_json_ ||
        existing->input_sha256_ != request.input_sha256_ || existing->retry_policy_json_ != request.retry_policy_json_ ||
        existing->timeout_at_ != request.timeout_at_) {
      return std::unexpected(error(error_code::conflict, "activity command replay does not match durable intent"));
    }
    return std::move(*existing);
  }
  if (replay_result != SQLITE_DONE) {
    auto failure = sqlite_error(connection, "read replay activity command");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }

  workflow_repository runs(*_database);
  auto                run = runs.run(request.run_id_);
  if (!run) {
    rollback(connection);
    return std::unexpected(std::move(run.error()));
  }
  if (!*run) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, "scheduling workflow run does not exist"));
  }
  if ((**run).status_ != request.expected_run_status_ || (**run).last_event_sequence_ != request.expected_run_sequence_) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run state or sequence changed before activity scheduling"));
  }
  if ((**run).control_intent_) {
    rollback(connection);
    return std::unexpected(error(error_code::invalid_state, "workflow control intent prevents activity scheduling"));
  }

  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO activities (
    id, run_id, command_key, activity_type, effect_class, idempotency_key,
    reconciliation_policy_json, late_result_policy_json, status, input_json,
    input_sha256, retry_policy_json, timeout_at, cancellation_generation,
    created_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 'pending', ?9, ?10, ?11, ?12, ?13, ?14)
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  auto*      value         = insert.get();
  const auto bind_required = [connection, value](int index, std::string_view text, std::string_view context) {
    return bind_text(connection, value, index, text, context);
  };
  const std::array required_values{
      std::tuple{1, std::string_view(request.id_), std::string_view("bind activity id")},
      std::tuple{2, std::string_view(request.run_id_), std::string_view("bind activity run id")},
      std::tuple{3, std::string_view(request.command_key_), std::string_view("bind activity command key")},
      std::tuple{4, std::string_view(request.activity_type_), std::string_view("bind activity type")},
      std::tuple{5, effect_name(request.effect_), std::string_view("bind activity effect class")},
      std::tuple{7, std::string_view(request.reconciliation_policy_json_), std::string_view("bind reconciliation policy")},
      std::tuple{8, std::string_view(request.late_result_policy_json_), std::string_view("bind late-result policy")},
      std::tuple{9, std::string_view(request.input_json_), std::string_view("bind activity input")},
      std::tuple{10, std::string_view(request.input_sha256_), std::string_view("bind activity input hash")},
      std::tuple{11, std::string_view(request.retry_policy_json_), std::string_view("bind activity retry policy")},
  };
  for (const auto& [index, text, context] : required_values) {
    if (auto bound = bind_required(index, text, context); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (auto bound = bind_optional_text(connection, value, 6, request.idempotency_key_, "bind activity idempotency key"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_timestamp(connection, value, 12, request.timeout_at_, "bind activity timeout"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  auto cancellation_generation = sqlite_integer((**run).cancellation_generation_, "scheduled activity cancellation generation");
  if (!cancellation_generation) {
    rollback(connection);
    return std::unexpected(std::move(cancellation_generation.error()));
  }
  if (sqlite3_bind_int64(value, 13, *cancellation_generation) != SQLITE_OK ||
      sqlite3_bind_int64(value, 14, to_milliseconds(request.created_at_)) != SQLITE_OK || sqlite3_step(value) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "insert activity");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }

  statement update_run;
  if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = 'waiting_activity', replay_count = replay_count + 1, updated_at = ?1
WHERE id = ?2 AND status = 'running' AND last_event_sequence = ?3
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 1, to_milliseconds(request.created_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity scheduling timestamp"));
  }
  if (auto bound = bind_text(connection, update_run.get(), 2, request.run_id_, "bind activity scheduling run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 3, *expected_sequence) != SQLITE_OK || sqlite3_step(update_run.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run changed during activity scheduling"));
  }

  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = request.run_id_,
      .sequence_           = request.expected_run_sequence_ + 1,
      .event_type_         = "activity.scheduled",
      .command_key_        = request.command_key_,
      .activity_id_        = request.id_,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = request.event_payload_json_,
      .created_at_         = request.created_at_,
  };
  if (auto inserted_event = insert_event(connection, event); !inserted_event) {
    auto failure = std::move(inserted_event.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity scheduling"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  {
    event_hook snap;
    {
      std::scoped_lock lock(_hook_mutex);
      snap = _hook;
    }
    if (snap) {
      snap(request.run_id_, request.expected_run_sequence_ + 1U);
    }
  }
  auto scheduled = find(request.id_);
  if (!scheduled) {
    return std::unexpected(std::move(scheduled.error()));
  }
  if (!*scheduled) {
    return std::unexpected(error(error_code::sqlite, "scheduled activity cannot be read back"));
  }
  return std::move(**scheduled);
}

auto activity_repository::claim_next(const claim_activity_request& request)
    -> std::expected<std::optional<activity_claim>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot claim an activity from a closed database"));
  }
  if (request.worker_id_.empty() || request.lease_expires_at_ <= request.now_) {
    return std::unexpected(error(error_code::invalid_data, "an activity claim requires a worker and a future lease"));
  }
  auto* connection = _database->_impl->connection;
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity claim"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }

  statement select;
  if (auto prepared = select.prepare(connection, R"sql(
SELECT id, run_id, command_key, activity_type, effect_class, idempotency_key,
       reconciliation_policy_json, late_result_policy_json, status, input_json,
       input_sha256, result_json, error_json, retry_policy_json, timeout_at,
       next_attempt_at, lease_owner, lease_expires_at, heartbeat_at,
       lease_generation, cancellation_generation, attempt_count, created_at,
       started_at, completed_at
FROM activities
WHERE status = 'pending'
AND (timeout_at IS NULL OR timeout_at > ?1)
AND EXISTS (
  SELECT 1 FROM workflow_runs
  WHERE workflow_runs.id = activities.run_id
    AND workflow_runs.control_intent IS NULL
    AND workflow_runs.cancellation_generation = activities.cancellation_generation
)
ORDER BY COALESCE(next_attempt_at, created_at), created_at, id
LIMIT 1
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(select.get(), 1, to_milliseconds(request.now_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity claim time"));
  }
  const auto selected = sqlite3_step(select.get());
  if (selected == SQLITE_DONE) {
    rollback(connection);
    return std::optional<activity_claim>{};
  }
  if (selected != SQLITE_ROW) {
    auto failure = sqlite_error(connection, "select eligible activity");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  auto candidate = read_activity_row(select.get());
  if (!candidate) {
    rollback(connection);
    return std::unexpected(std::move(candidate.error()));
  }
  const auto generation_value = candidate->lease_generation_ + 1;
  const auto ordinal_value    = candidate->attempt_count_ + 1;
  auto       generation       = sqlite_integer(generation_value, "activity lease generation");
  auto       ordinal          = sqlite_integer(ordinal_value, "activity attempt ordinal");
  if (!generation || !ordinal) {
    rollback(connection);
    return std::unexpected(!generation ? std::move(generation.error()) : std::move(ordinal.error()));
  }

  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE activities
SET status = 'running', lease_owner = ?1, lease_expires_at = ?2,
    heartbeat_at = ?3, lease_generation = ?4, attempt_count = ?5,
    next_attempt_at = NULL, started_at = COALESCE(started_at, ?3)
WHERE id = ?6 AND status = ?7 AND lease_generation = ?8
  AND EXISTS (
    SELECT 1 FROM workflow_runs
    WHERE workflow_runs.id = activities.run_id
      AND workflow_runs.control_intent IS NULL
      AND workflow_runs.cancellation_generation = activities.cancellation_generation
  )
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update.get(), 1, request.worker_id_, "bind activity lease owner"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(request.lease_expires_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 3, to_milliseconds(request.now_)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 4, *generation) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 5, *ordinal) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity claim projection"));
  }
  if (auto bound = bind_text(connection, update.get(), 6, candidate->id_, "bind claimed activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound =
          bind_text(connection, update.get(), 7, activity_status_name(candidate->status_), "bind claimed activity prior status");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  auto previous_generation = sqlite_integer(candidate->lease_generation_, "previous activity lease generation");
  if (!previous_generation || sqlite3_bind_int64(update.get(), 8, *previous_generation) != SQLITE_OK ||
      sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "eligible activity changed during claim"));
  }

  statement insert_attempt;
  if (auto prepared = insert_attempt.prepare(connection, R"sql(
INSERT INTO activity_attempts (
    id, activity_id, ordinal, worker_id, lease_generation, dispatch_state,
    status, started_at, heartbeat_at
) VALUES (?1, ?2, ?3, ?4, ?5, 'not_dispatched', 'running', ?6, ?6)
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, insert_attempt.get(), 1, request.attempt_id_, "bind activity attempt id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, insert_attempt.get(), 2, candidate->id_, "bind activity attempt parent"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert_attempt.get(), 3, *ordinal) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity attempt ordinal"));
  }
  if (auto bound = bind_text(connection, insert_attempt.get(), 4, request.worker_id_, "bind activity attempt worker"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert_attempt.get(), 5, *generation) != SQLITE_OK ||
      sqlite3_bind_int64(insert_attempt.get(), 6, to_milliseconds(request.now_)) != SQLITE_OK ||
      sqlite3_step(insert_attempt.get()) != SQLITE_DONE) {
    auto failure = constraint_error(connection, "insert activity attempt");
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity claim"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }

  auto claimed = find(candidate->id_);
  auto records = attempts(candidate->id_);
  if (!claimed) {
    return std::unexpected(std::move(claimed.error()));
  }
  if (!records) {
    return std::unexpected(std::move(records.error()));
  }
  if (!*claimed || records->empty()) {
    return std::unexpected(error(error_code::sqlite, "claimed activity or attempt cannot be read back"));
  }
  return std::optional<activity_claim>{activity_claim{.activity_ = std::move(**claimed), .attempt_ = std::move(records->back())}};
}

auto activity_repository::heartbeat(const activity_heartbeat& request) -> std::expected<activity, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot heartbeat an activity in a closed database"));
  }
  if (request.lease_expires_at_ <= request.now_) {
    return std::unexpected(error(error_code::invalid_data, "heartbeat lease deadline must be in the future"));
  }
  auto generation = sqlite_integer(request.lease_generation_, "activity heartbeat generation");
  if (!generation) {
    return std::unexpected(std::move(generation.error()));
  }
  auto* connection = _database->_impl->connection;
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity heartbeat"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  statement update_activity;
  if (auto prepared = update_activity.prepare(connection, R"sql(
UPDATE activities
SET heartbeat_at = ?1, lease_expires_at = ?2
WHERE id = ?3 AND status = 'running' AND lease_owner = ?4
  AND lease_generation = ?5 AND lease_expires_at > ?1
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 1, to_milliseconds(request.now_)) != SQLITE_OK ||
      sqlite3_bind_int64(update_activity.get(), 2, to_milliseconds(request.lease_expires_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity heartbeat time"));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 3, request.activity_id_, "bind heartbeat activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 4, request.worker_id_, "bind heartbeat worker id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 5, *generation) != SQLITE_OK ||
      sqlite3_step(update_activity.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity heartbeat has stale lease ownership"));
  }

  statement update_attempt;
  if (auto prepared = update_attempt.prepare(connection, R"sql(
UPDATE activity_attempts
SET heartbeat_at = ?1
WHERE id = ?2 AND activity_id = ?3 AND worker_id = ?4
  AND lease_generation = ?5 AND status = 'running'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_attempt.get(), 1, to_milliseconds(request.now_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind attempt heartbeat time"));
  }
  const std::array attempt_text{
      std::tuple{2, std::string_view(request.attempt_id_)},
      std::tuple{3, std::string_view(request.activity_id_)},
      std::tuple{4, std::string_view(request.worker_id_)},
  };
  for (const auto& [index, text] : attempt_text) {
    if (auto bound = bind_text(connection, update_attempt.get(), index, text, "bind attempt heartbeat identity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(update_attempt.get(), 5, *generation) != SQLITE_OK ||
      sqlite3_step(update_attempt.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity attempt heartbeat has stale ownership"));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity heartbeat"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  auto updated = find(request.activity_id_);
  if (!updated) {
    return std::unexpected(std::move(updated.error()));
  }
  if (!*updated) {
    return std::unexpected(error(error_code::sqlite, "heartbeated activity cannot be read back"));
  }
  return std::move(**updated);
}

auto activity_repository::record_dispatch(const activity_dispatch& request) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot record activity dispatch in a closed database"));
  }
  if (request.state_ == dispatch_state::not_dispatched) {
    return std::unexpected(error(error_code::invalid_state, "activity dispatch state cannot move backwards"));
  }
  auto generation = sqlite_integer(request.lease_generation_, "activity dispatch generation");
  if (!generation) {
    return std::unexpected(std::move(generation.error()));
  }
  auto* connection = _database->_impl->connection;
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity dispatch update"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  statement verify_lease;
  if (auto prepared = verify_lease.prepare(connection, R"sql(
SELECT 1
FROM activities
WHERE id = ?1 AND status = 'running' AND lease_owner = ?2
  AND lease_generation = ?3 AND lease_expires_at > ?4
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, verify_lease.get(), 1, request.activity_id_, "bind dispatched activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, verify_lease.get(), 2, request.worker_id_, "bind dispatch worker id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(verify_lease.get(), 3, *generation) != SQLITE_OK ||
      sqlite3_bind_int64(verify_lease.get(), 4, to_milliseconds(request.observed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity dispatch lease proof"));
  }
  if (sqlite3_step(verify_lease.get()) != SQLITE_ROW) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity dispatch has stale or expired lease ownership"));
  }
  sqlite3_reset(verify_lease.get());

  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE activity_attempts
SET dispatch_state = ?1
WHERE id = ?2 AND activity_id = ?3 AND worker_id = ?4
  AND lease_generation = ?5 AND status = 'running'
  AND (
    (dispatch_state = 'not_dispatched' AND ?1 IN ('dispatched', 'ambiguous'))
    OR (dispatch_state = 'dispatched' AND ?1 IN ('acknowledged', 'ambiguous'))
    OR dispatch_state = ?1
  )
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update.get(), 1, dispatch_name(request.state_), "bind activity dispatch state");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  const std::array identity{
      std::tuple{2, std::string_view(request.attempt_id_)},
      std::tuple{3, std::string_view(request.activity_id_)},
      std::tuple{4, std::string_view(request.worker_id_)},
  };
  for (const auto& [index, text] : identity) {
    if (auto bound = bind_text(connection, update.get(), index, text, "bind activity dispatch identity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(update.get(), 5, *generation) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::invalid_state, "activity dispatch state transition is not allowed"));
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity dispatch update"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  return {};
}

auto activity_repository::complete(const complete_activity_request& request) -> std::expected<activity, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot complete an activity in a closed database"));
  }
  auto generation = sqlite_integer(request.lease_generation_, "activity completion generation");
  if (!generation) {
    return std::unexpected(std::move(generation.error()));
  }
  auto* connection = _database->_impl->connection;
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity completion"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto current = find(request.activity_id_);
  if (!current) {
    rollback(connection);
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, "completed activity does not exist"));
  }
  if ((**current).status_ != activity_status::running || (**current).lease_owner_ != request.worker_id_ ||
      (**current).lease_generation_ != request.lease_generation_ || !(**current).lease_expires_at_ ||
      request.completed_at_ >= *(**current).lease_expires_at_) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity completion has stale or expired lease ownership"));
  }
  workflow_repository runs(*_database);
  auto                run = runs.run((**current).run_id_);
  if (!run) {
    rollback(connection);
    return std::unexpected(std::move(run.error()));
  }
  if (!*run || (**run).status_ == run_status::cancelled || (**run).control_intent_ == run_control_intent::cancel ||
      (**run).cancellation_generation_ != (**current).cancellation_generation_) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity completion crossed the owning run cancellation fence"));
  }

  statement update_activity;
  if (auto prepared = update_activity.prepare(connection, R"sql(
UPDATE activities
SET status = 'completed', result_json = coalesce(result_json, ?1), error_json = NULL,
    lease_owner = NULL, lease_expires_at = NULL, heartbeat_at = NULL,
    completed_at = ?2
WHERE id = ?3 AND status = 'running' AND lease_owner = ?4
  AND lease_generation = ?5
  AND (result_json IS NULL OR result_json = ?1)
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 1, request.result_json_, "bind activity result"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 2, to_milliseconds(request.completed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity completion time"));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 3, request.activity_id_, "bind completed activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 4, request.worker_id_, "bind completed activity worker");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 5, *generation) != SQLITE_OK ||
      sqlite3_step(update_activity.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity changed or its result checkpoint conflicts during completion"));
  }

  statement update_attempt;
  if (auto prepared = update_attempt.prepare(connection, R"sql(
UPDATE activity_attempts
SET status = 'completed', dispatch_state = 'acknowledged', completed_at = ?1
WHERE id = ?2 AND activity_id = ?3 AND worker_id = ?4
  AND lease_generation = ?5 AND status = 'running'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_attempt.get(), 1, to_milliseconds(request.completed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind attempt completion time"));
  }
  const std::array completion_identity{
      std::tuple{2, std::string_view(request.attempt_id_)},
      std::tuple{3, std::string_view(request.activity_id_)},
      std::tuple{4, std::string_view(request.worker_id_)},
  };
  for (const auto& [index, text] : completion_identity) {
    if (auto bound = bind_text(connection, update_attempt.get(), index, text, "bind attempt completion identity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(update_attempt.get(), 5, *generation) != SQLITE_OK ||
      sqlite3_step(update_attempt.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity attempt changed during completion"));
  }

  if (!*run || (**run).status_ != run_status::waiting_activity) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run is not waiting for the completed activity"));
  }
  auto run_sequence = sqlite_integer((**run).last_event_sequence_, "workflow completion event sequence");
  if (!run_sequence) {
    rollback(connection);
    return std::unexpected(std::move(run_sequence.error()));
  }
  statement update_run;
  if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = CASE WHEN control_intent = 'pause' THEN status ELSE 'runnable' END,
    updated_at = ?1
WHERE id = ?2 AND status = 'waiting_activity' AND last_event_sequence = ?3
  AND control_intent IS NOT 'cancel' AND cancellation_generation = ?4
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 1, to_milliseconds(request.completed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity completion run time"));
  }
  if (auto bound = bind_text(connection, update_run.get(), 2, (**current).run_id_, "bind activity completion run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  auto run_cancellation_generation = sqlite_integer((**run).cancellation_generation_, "activity completion run fence");
  if (!run_cancellation_generation || sqlite3_bind_int64(update_run.get(), 3, *run_sequence) != SQLITE_OK ||
      sqlite3_bind_int64(update_run.get(), 4, *run_cancellation_generation) != SQLITE_OK ||
      sqlite3_step(update_run.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run changed during activity completion"));
  }

  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = (**current).run_id_,
      .sequence_           = (**run).last_event_sequence_ + 1,
      .event_type_         = "activity.completed",
      .command_key_        = (**current).command_key_,
      .activity_id_        = request.activity_id_,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = request.event_payload_json_,
      .created_at_         = request.completed_at_,
  };
  if (auto inserted_event = insert_event(connection, event); !inserted_event) {
    auto failure = std::move(inserted_event.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  const auto completion_run_id = std::string((**current).run_id_);
  const auto completion_seq    = (**run).last_event_sequence_ + 1U;
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity completion"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  {
    event_hook snap;
    {
      std::scoped_lock lock(_hook_mutex);
      snap = _hook;
    }
    if (snap) {
      snap(completion_run_id, completion_seq);
    }
  }
  auto completed = find(request.activity_id_);
  if (!completed) {
    return std::unexpected(std::move(completed.error()));
  }
  if (!*completed) {
    return std::unexpected(error(error_code::sqlite, "completed activity cannot be read back"));
  }
  return std::move(**completed);
}

auto activity_repository::fail(const fail_activity_request& request) -> std::expected<activity, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot fail an activity in a closed database"));
  }
  if (request.retry_at_.has_value() != request.timer_id_.has_value()) {
    return std::unexpected(error(error_code::invalid_data, "retry time and durable timer id are required together"));
  }
  if (request.retry_at_ && *request.retry_at_ <= request.failed_at_) {
    return std::unexpected(error(error_code::invalid_data, "activity retry time must follow its failed attempt"));
  }
  auto generation = sqlite_integer(request.lease_generation_, "activity failure generation");
  if (!generation) {
    return std::unexpected(std::move(generation.error()));
  }
  auto* connection = _database->_impl->connection;
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity failure"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto current = find(request.activity_id_);
  if (!current) {
    rollback(connection);
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, "failed activity does not exist"));
  }
  if ((**current).status_ != activity_status::running || (**current).lease_owner_ != request.worker_id_ ||
      (**current).lease_generation_ != request.lease_generation_ || !(**current).lease_expires_at_ ||
      request.failed_at_ >= *(**current).lease_expires_at_) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity failure has stale or expired lease ownership"));
  }

  statement dispatch_query;
  if (auto prepared = dispatch_query.prepare(connection, R"sql(
SELECT dispatch_state
FROM activity_attempts
WHERE id = ?1 AND activity_id = ?2 AND worker_id = ?3
  AND lease_generation = ?4 AND status = 'running'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  const std::array dispatch_identity{
      std::tuple{1, std::string_view(request.attempt_id_)},
      std::tuple{2, std::string_view(request.activity_id_)},
      std::tuple{3, std::string_view(request.worker_id_)},
  };
  for (const auto& [index, text] : dispatch_identity) {
    if (auto bound = bind_text(connection, dispatch_query.get(), index, text, "bind failed attempt identity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(dispatch_query.get(), 4, *generation) != SQLITE_OK || sqlite3_step(dispatch_query.get()) != SQLITE_ROW) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "failed activity attempt is no longer current"));
  }
  auto dispatch_text = required_text(dispatch_query.get(), 0, "activity_attempts.dispatch_state");
  if (!dispatch_text) {
    rollback(connection);
    return std::unexpected(std::move(dispatch_text.error()));
  }
  auto dispatch = parse_dispatch(*dispatch_text);
  if (!dispatch) {
    rollback(connection);
    return std::unexpected(std::move(dispatch.error()));
  }
  sqlite3_reset(dispatch_query.get());

  const auto retry_safe    = *dispatch == dispatch_state::not_dispatched || (**current).effect_ == activity_effect::pure ||
                             (**current).effect_ == activity_effect::idempotent;
  const auto target_status = request.retry_at_
                                 ? (retry_safe ? activity_status::waiting_retry : activity_status::reconciliation_required)
                                 : activity_status::failed;
  const auto event_type    = target_status == activity_status::waiting_retry ? std::string_view("activity.retry_scheduled")
                             : target_status == activity_status::reconciliation_required
                                 ? std::string_view("activity.reconciliation_required")
                                 : std::string_view("activity.failed");
  std::optional<timestamp> accepted_retry;
  if (target_status == activity_status::waiting_retry) {
    accepted_retry = request.retry_at_;
  }

  statement close_attempt;
  if (auto prepared = close_attempt.prepare(connection, R"sql(
UPDATE activity_attempts
SET status = 'failed', error_class = ?1, error_message = ?2,
    retry_after_at = ?3, completed_at = ?4
WHERE id = ?5 AND activity_id = ?6 AND worker_id = ?7
  AND lease_generation = ?8 AND status = 'running'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, close_attempt.get(), 1, request.error_class_, "bind attempt error class"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, close_attempt.get(), 2, request.error_message_, "bind attempt error message"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_timestamp(connection, close_attempt.get(), 3, accepted_retry, "bind attempt retry time");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(close_attempt.get(), 4, to_milliseconds(request.failed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind attempt failure time"));
  }
  const std::array attempt_identity{
      std::tuple{5, std::string_view(request.attempt_id_)},
      std::tuple{6, std::string_view(request.activity_id_)},
      std::tuple{7, std::string_view(request.worker_id_)},
  };
  for (const auto& [index, text] : attempt_identity) {
    if (auto bound = bind_text(connection, close_attempt.get(), index, text, "bind failed attempt identity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(close_attempt.get(), 8, *generation) != SQLITE_OK || sqlite3_step(close_attempt.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity attempt changed during failure"));
  }

  statement update_activity;
  if (auto prepared = update_activity.prepare(connection, R"sql(
UPDATE activities
SET status = ?1, result_json = NULL, error_json = ?2, next_attempt_at = ?3,
    lease_owner = NULL, lease_expires_at = NULL, heartbeat_at = NULL,
    completed_at = CASE WHEN ?1 = 'failed' THEN ?4 ELSE completed_at END
WHERE id = ?5 AND status = 'running' AND lease_owner = ?6
  AND lease_generation = ?7
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound =
          bind_text(connection, update_activity.get(), 1, activity_status_name(target_status), "bind failed activity status");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 2, request.error_json_, "bind activity failure"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_timestamp(connection, update_activity.get(), 3, accepted_retry, "bind activity retry time");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 4, to_milliseconds(request.failed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity failure time"));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 5, request.activity_id_, "bind failed activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 6, request.worker_id_, "bind failed activity worker"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 7, *generation) != SQLITE_OK ||
      sqlite3_step(update_activity.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity changed during failure"));
  }

  if (target_status == activity_status::waiting_retry) {
    statement insert_timer;
    if (auto prepared = insert_timer.prepare(connection, R"sql(
INSERT INTO durable_timers (id, activity_id, timer_type, fire_at, status, created_at)
VALUES (?1, ?2, 'activity_retry', ?3, 'pending', ?4)
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, insert_timer.get(), 1, *request.timer_id_, "bind retry timer id"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (auto bound = bind_text(connection, insert_timer.get(), 2, request.activity_id_, "bind retry timer activity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(insert_timer.get(), 3, to_milliseconds(*request.retry_at_)) != SQLITE_OK ||
        sqlite3_bind_int64(insert_timer.get(), 4, to_milliseconds(request.failed_at_)) != SQLITE_OK ||
        sqlite3_step(insert_timer.get()) != SQLITE_DONE) {
      auto failure = constraint_error(connection, "insert durable retry timer");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
  }

  workflow_repository runs(*_database);
  auto                run = runs.run((**current).run_id_);
  if (!run) {
    rollback(connection);
    return std::unexpected(std::move(run.error()));
  }
  if (!*run || (**run).status_ != run_status::waiting_activity) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run is not waiting for the failed activity"));
  }
  auto sequence = sqlite_integer((**run).last_event_sequence_, "activity failure event sequence");
  if (!sequence) {
    rollback(connection);
    return std::unexpected(std::move(sequence.error()));
  }
  const auto run_target = target_status == activity_status::failed ? run_status::runnable : run_status::waiting_activity;
  statement  update_run;
  if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = CASE WHEN control_intent = 'pause' THEN status ELSE ?1 END,
    updated_at = ?2
WHERE id = ?3 AND status = 'waiting_activity' AND last_event_sequence = ?4
  AND control_intent IS NOT 'cancel'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update_run.get(), 1, status_name(run_target), "bind failed activity run status");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 2, to_milliseconds(request.failed_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind failed activity run time"));
  }
  if (auto bound = bind_text(connection, update_run.get(), 3, (**current).run_id_, "bind failed activity run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 4, *sequence) != SQLITE_OK || sqlite3_step(update_run.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run changed during activity failure"));
  }
  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = (**current).run_id_,
      .sequence_           = (**run).last_event_sequence_ + 1,
      .event_type_         = std::string(event_type),
      .command_key_        = (**current).command_key_,
      .activity_id_        = request.activity_id_,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = request.event_payload_json_,
      .created_at_         = request.failed_at_,
  };
  if (auto inserted_event = insert_event(connection, event); !inserted_event) {
    auto failure = std::move(inserted_event.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  const auto failure_run_id = std::string((**current).run_id_);
  const auto failure_seq    = (**run).last_event_sequence_ + 1U;
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity failure"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  {
    event_hook snap;
    {
      std::scoped_lock lock(_hook_mutex);
      snap = _hook;
    }
    if (snap) {
      snap(failure_run_id, failure_seq);
    }
  }
  auto failed = find(request.activity_id_);
  if (!failed) {
    return std::unexpected(std::move(failed.error()));
  }
  if (!*failed) {
    return std::unexpected(error(error_code::sqlite, "failed activity cannot be read back"));
  }
  return std::move(**failed);
}

auto activity_repository::cancel(const cancel_activity_request& request) -> std::expected<activity, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot cancel an activity in a closed database"));
  }
  auto* connection = _database->_impl->connection;
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin activity cancellation"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto current = find(request.activity_id_);
  if (!current) {
    rollback(connection);
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    rollback(connection);
    return std::unexpected(error(error_code::not_found, "cancelled activity does not exist"));
  }
  const auto current_status = (**current).status_;
  if (current_status == activity_status::completed || current_status == activity_status::failed ||
      current_status == activity_status::cancelled || current_status == activity_status::abandoned) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity is already terminal"));
  }

  if (current_status == activity_status::running) {
    statement close_attempt;
    if (auto prepared = close_attempt.prepare(connection, R"sql(
UPDATE activity_attempts
SET status = 'cancelled', error_class = 'cancelled', error_message = ?1,
    completed_at = ?2
WHERE activity_id = ?3 AND lease_generation = ?4 AND status = 'running'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, close_attempt.get(), 1, request.reason_, "bind cancellation reason"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(close_attempt.get(), 2, to_milliseconds(request.cancelled_at_)) != SQLITE_OK) {
      rollback(connection);
      return std::unexpected(sqlite_error(connection, "bind attempt cancellation time"));
    }
    if (auto bound = bind_text(connection, close_attempt.get(), 3, request.activity_id_, "bind cancelled attempt activity");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    auto generation = sqlite_integer((**current).lease_generation_, "cancelled activity generation");
    if (!generation || sqlite3_bind_int64(close_attempt.get(), 4, *generation) != SQLITE_OK ||
        sqlite3_step(close_attempt.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "running activity attempt changed during cancellation"));
    }
  }

  if (current_status == activity_status::waiting_retry) {
    statement cancel_timer;
    if (auto prepared = cancel_timer.prepare(connection, R"sql(
UPDATE durable_timers
SET status = 'cancelled'
WHERE activity_id = ?1 AND status = 'pending'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, cancel_timer.get(), 1, request.activity_id_, "bind cancelled timer activity");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(cancel_timer.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "activity retry timer changed during cancellation"));
    }
  }

  statement update_activity;
  if (auto prepared = update_activity.prepare(connection, R"sql(
UPDATE activities
SET status = 'cancelled', result_json = NULL,
    error_json = '{"code":"cancelled"}', next_attempt_at = NULL,
    lease_owner = NULL, lease_expires_at = NULL, heartbeat_at = NULL,
    completed_at = ?1
WHERE id = ?2 AND status = ?3
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_activity.get(), 1, to_milliseconds(request.cancelled_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind activity cancellation time"));
  }
  if (auto bound = bind_text(connection, update_activity.get(), 2, request.activity_id_, "bind cancelled activity id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound =
          bind_text(connection, update_activity.get(), 3, activity_status_name(current_status), "bind prior activity status");
      !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(update_activity.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "activity changed during cancellation"));
  }

  workflow_repository runs(*_database);
  auto                run = runs.run((**current).run_id_);
  if (!run) {
    rollback(connection);
    return std::unexpected(std::move(run.error()));
  }
  if (!*run || (**run).status_ != run_status::waiting_activity) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run is not waiting for the cancelled activity"));
  }
  auto sequence = sqlite_integer((**run).last_event_sequence_, "activity cancellation event sequence");
  if (!sequence) {
    rollback(connection);
    return std::unexpected(std::move(sequence.error()));
  }
  statement update_run;
  if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = CASE WHEN control_intent = 'pause' THEN status ELSE 'runnable' END,
    updated_at = ?1
WHERE id = ?2 AND status = 'waiting_activity' AND last_event_sequence = ?3
  AND control_intent IS NOT 'cancel'
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 1, to_milliseconds(request.cancelled_at_)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind cancelled activity run time"));
  }
  if (auto bound = bind_text(connection, update_run.get(), 2, (**current).run_id_, "bind cancelled activity run id"); !bound) {
    rollback(connection);
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update_run.get(), 3, *sequence) != SQLITE_OK || sqlite3_step(update_run.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    rollback(connection);
    return std::unexpected(error(error_code::conflict, "workflow run changed during activity cancellation"));
  }
  auto event = workflow_event{
      .id_                 = request.event_id_,
      .run_id_             = (**current).run_id_,
      .sequence_           = (**run).last_event_sequence_ + 1,
      .event_type_         = "activity.cancelled",
      .command_key_        = (**current).command_key_,
      .activity_id_        = request.activity_id_,
      .interaction_id_     = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = request.correlation_id_,
      .payload_json_       = request.event_payload_json_,
      .created_at_         = request.cancelled_at_,
  };
  if (auto inserted_event = insert_event(connection, event); !inserted_event) {
    auto failure = std::move(inserted_event.error());
    rollback(connection);
    return std::unexpected(std::move(failure));
  }
  const auto cancel_run_id = std::string((**current).run_id_);
  const auto cancel_seq    = (**run).last_event_sequence_ + 1U;
  if (auto committed = execute_sql(connection, "COMMIT", "commit activity cancellation"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  {
    event_hook snap;
    {
      std::scoped_lock lock(_hook_mutex);
      snap = _hook;
    }
    if (snap) {
      snap(cancel_run_id, cancel_seq);
    }
  }
  auto cancelled = find(request.activity_id_);
  if (!cancelled) {
    return std::unexpected(std::move(cancelled.error()));
  }
  if (!*cancelled) {
    return std::unexpected(error(error_code::sqlite, "cancelled activity cannot be read back"));
  }
  return std::move(**cancelled);
}

auto activity_repository::fire_due_timers(timestamp now) -> std::expected<std::size_t, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot fire timers in a closed database"));
  }
  auto* connection = _database->_impl->connection;
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin durable timer scan"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, activity_id, fire_at, status, created_at, fired_at
FROM durable_timers
WHERE status = 'pending' AND fire_at <= ?1
  AND EXISTS (
    SELECT 1
    FROM activities
    INNER JOIN workflow_runs ON workflow_runs.id = activities.run_id
    WHERE activities.id = durable_timers.activity_id
      AND workflow_runs.control_intent IS NULL
      AND workflow_runs.cancellation_generation = activities.cancellation_generation
  )
ORDER BY fire_at, id
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(query.get(), 1, to_milliseconds(now)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind durable timer scan time"));
  }
  std::vector<durable_timer> due;
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      auto failure = sqlite_error(connection, "read due durable timers");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
    auto timer = read_timer_row(query.get());
    if (!timer) {
      rollback(connection);
      return std::unexpected(std::move(timer.error()));
    }
    due.push_back(std::move(*timer));
  }

  for (const auto& timer : due) {
    statement fire;
    if (auto prepared = fire.prepare(connection, R"sql(
UPDATE durable_timers
SET status = 'fired', fired_at = ?1
WHERE id = ?2 AND status = 'pending'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (sqlite3_bind_int64(fire.get(), 1, to_milliseconds(now)) != SQLITE_OK) {
      rollback(connection);
      return std::unexpected(sqlite_error(connection, "bind durable timer fire time"));
    }
    if (auto bound = bind_text(connection, fire.get(), 2, timer.id_, "bind fired durable timer id"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(fire.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "durable timer changed during firing"));
    }

    statement release;
    if (auto prepared = release.prepare(connection, R"sql(
UPDATE activities
SET status = 'pending', next_attempt_at = NULL
WHERE id = ?1 AND status = 'waiting_retry' AND next_attempt_at = ?2
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, release.get(), 1, timer.activity_id_, "bind retry activity id"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(release.get(), 2, to_milliseconds(timer.fire_at_)) != SQLITE_OK ||
        sqlite3_step(release.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "retry activity changed while its timer fired"));
    }
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit durable timer scan"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  return due.size();
}

auto activity_repository::recover_expired(timestamp now) -> std::expected<activity_recovery, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot recover activities in a closed database"));
  }
  auto* connection = _database->_impl->connection;
  if (auto begun = execute_sql(connection, "BEGIN IMMEDIATE", "begin expired activity recovery"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, run_id, command_key, activity_type, effect_class, idempotency_key,
       reconciliation_policy_json, late_result_policy_json, status, input_json,
       input_sha256, result_json, error_json, retry_policy_json, timeout_at,
       next_attempt_at, lease_owner, lease_expires_at, heartbeat_at,
       lease_generation, cancellation_generation, attempt_count, created_at,
       started_at, completed_at
FROM activities
WHERE status = 'running' AND lease_expires_at <= ?1
ORDER BY lease_expires_at, id
)sql");
      !prepared) {
    rollback(connection);
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(query.get(), 1, to_milliseconds(now)) != SQLITE_OK) {
    rollback(connection);
    return std::unexpected(sqlite_error(connection, "bind expired activity recovery time"));
  }
  std::vector<activity> expired;
  while (true) {
    const auto result = sqlite3_step(query.get());
    if (result == SQLITE_DONE) {
      break;
    }
    if (result != SQLITE_ROW) {
      auto failure = sqlite_error(connection, "read expired activities");
      rollback(connection);
      return std::unexpected(std::move(failure));
    }
    auto record = read_activity_row(query.get());
    if (!record) {
      rollback(connection);
      return std::unexpected(std::move(record.error()));
    }
    expired.push_back(std::move(*record));
  }

  activity_recovery recovery{};
  for (const auto& record : expired) {
    statement dispatch_query;
    if (auto prepared = dispatch_query.prepare(connection, R"sql(
SELECT dispatch_state
FROM activity_attempts
WHERE activity_id = ?1 AND lease_generation = ?2 AND status = 'running'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, dispatch_query.get(), 1, record.id_, "bind expired dispatch activity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    auto generation = sqlite_integer(record.lease_generation_, "expired activity generation");
    if (!generation || sqlite3_bind_int64(dispatch_query.get(), 2, *generation) != SQLITE_OK ||
        sqlite3_step(dispatch_query.get()) != SQLITE_ROW) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "expired activity attempt cannot be inspected"));
    }
    auto dispatch_text = required_text(dispatch_query.get(), 0, "activity_attempts.dispatch_state");
    if (!dispatch_text) {
      rollback(connection);
      return std::unexpected(std::move(dispatch_text.error()));
    }
    auto dispatch = parse_dispatch(*dispatch_text);
    if (!dispatch) {
      rollback(connection);
      return std::unexpected(std::move(dispatch.error()));
    }
    sqlite3_reset(dispatch_query.get());
    const auto retryable = *dispatch == dispatch_state::not_dispatched || record.effect_ == activity_effect::pure ||
                           record.effect_ == activity_effect::idempotent;
    statement  close_attempt;
    if (auto prepared = close_attempt.prepare(connection, R"sql(
UPDATE activity_attempts
SET status = 'abandoned', error_class = 'lease_expired',
    error_message = 'worker lease expired', completed_at = ?1
WHERE activity_id = ?2 AND lease_generation = ?3 AND status = 'running'
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    if (sqlite3_bind_int64(close_attempt.get(), 1, to_milliseconds(now)) != SQLITE_OK) {
      rollback(connection);
      return std::unexpected(sqlite_error(connection, "bind abandoned attempt time"));
    }
    if (auto bound = bind_text(connection, close_attempt.get(), 2, record.id_, "bind abandoned attempt activity"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (!generation || sqlite3_bind_int64(close_attempt.get(), 3, *generation) != SQLITE_OK ||
        sqlite3_step(close_attempt.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "expired activity attempt changed during recovery"));
    }

    statement recover;
    if (auto prepared = recover.prepare(connection, R"sql(
UPDATE activities
SET status = ?1,
    error_json = '{"code":"lease_expired","message":"worker lease expired"}',
    lease_owner = NULL, lease_expires_at = NULL, heartbeat_at = NULL
WHERE id = ?2 AND status = 'running' AND lease_generation = ?3
)sql");
        !prepared) {
      rollback(connection);
      return std::unexpected(std::move(prepared.error()));
    }
    const auto recovered_status = retryable ? activity_status::pending : activity_status::reconciliation_required;
    if (auto bound =
            bind_text(connection, recover.get(), 1, activity_status_name(recovered_status), "bind recovered activity status");
        !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (auto bound = bind_text(connection, recover.get(), 2, record.id_, "bind recovered activity id"); !bound) {
      rollback(connection);
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(recover.get(), 3, *generation) != SQLITE_OK || sqlite3_step(recover.get()) != SQLITE_DONE ||
        sqlite3_changes(connection) != 1) {
      rollback(connection);
      return std::unexpected(error(error_code::conflict, "expired activity changed during recovery"));
    }
    if (retryable) {
      ++recovery.retryable_;
    } else {
      ++recovery.reconciliation_required_;
    }
  }
  if (auto committed = execute_sql(connection, "COMMIT", "commit expired activity recovery"); !committed) {
    rollback(connection);
    return std::unexpected(std::move(committed.error()));
  }
  return recovery;
}

namespace {

class snapshot_transaction {
  sqlite3*    _connection{};
  bool        _active{};
  std::string _savepoint;

public:
  explicit snapshot_transaction(sqlite3* connection) : _connection(connection) {
  }
  ~snapshot_transaction() {
    if (_active) {
      if (_savepoint.empty()) {
        rollback(_connection);
      } else {
        static_cast<void>(execute_sql(_connection, std::format("ROLLBACK TO {}", _savepoint), "rollback nested snapshot"));
        static_cast<void>(execute_sql(_connection, std::format("RELEASE {}", _savepoint), "release rolled back snapshot"));
      }
    }
  }
  snapshot_transaction(const snapshot_transaction&)                    = delete;
  auto operator=(const snapshot_transaction&) -> snapshot_transaction& = delete;

  auto begin(std::string_view context) -> std::expected<void, error> {
    static std::atomic_uint64_t next_savepoint{};
    if (sqlite3_get_autocommit(_connection) == 0)
      _savepoint = std::format("centurion_snapshot_{}", next_savepoint.fetch_add(1U, std::memory_order_relaxed));
    auto result =
        execute_sql(_connection, _savepoint.empty() ? "BEGIN DEFERRED" : std::format("SAVEPOINT {}", _savepoint), context);
    _active = result.has_value();
    return result;
  }

  auto commit(std::string_view context) -> std::expected<void, error> {
    auto result = execute_sql(_connection, _savepoint.empty() ? "COMMIT" : std::format("RELEASE {}", _savepoint), context);
    if (result)
      _active = false;
    return result;
  }
};

auto workspace_registration_mode_name(workspace_registration_mode value) noexcept -> std::string_view {
  return value == workspace_registration_mode::host_native ? "host_native" : "installed_stack";
}

auto workspace_mount_mode_name(workspace_mount_mode value) noexcept -> std::string_view {
  return value == workspace_mount_mode::read_only ? "read_only" : "read_write";
}

auto workspace_status_name(workspace_status value) noexcept -> std::string_view {
  constexpr std::array values{
      std::pair{workspace_status::registering, std::string_view{"registering"}},
      std::pair{workspace_status::active, std::string_view{"active"}},
      std::pair{workspace_status::unavailable, std::string_view{"unavailable"}},
      std::pair{workspace_status::disabling, std::string_view{"disabling"}},
      std::pair{workspace_status::disabled, std::string_view{"disabled"}},
  };
  return std::ranges::find(values, value, &decltype(values)::value_type::first)->second;
}

auto parse_workspace_registration_mode(std::string_view value) -> std::expected<workspace_registration_mode, error> {
  if (value == "host_native")
    return workspace_registration_mode::host_native;
  if (value == "installed_stack")
    return workspace_registration_mode::installed_stack;
  return std::unexpected(error(error_code::sqlite, std::format("unknown workspace registration mode {}", value)));
}

auto parse_workspace_mount_mode(std::string_view value) -> std::expected<workspace_mount_mode, error> {
  if (value == "read_only")
    return workspace_mount_mode::read_only;
  if (value == "read_write")
    return workspace_mount_mode::read_write;
  return std::unexpected(error(error_code::sqlite, std::format("unknown workspace mount mode {}", value)));
}

auto parse_workspace_status(std::string_view value) -> std::expected<workspace_status, error> {
  constexpr std::array values{
      std::pair{std::string_view{"registering"}, workspace_status::registering},
      std::pair{std::string_view{"active"}, workspace_status::active},
      std::pair{std::string_view{"unavailable"}, workspace_status::unavailable},
      std::pair{std::string_view{"disabling"}, workspace_status::disabling},
      std::pair{std::string_view{"disabled"}, workspace_status::disabled},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end())
    return std::unexpected(error(error_code::sqlite, std::format("unknown workspace status {}", value)));
  return found->second;
}

constexpr std::string_view workspace_columns =
    "id, workspace_key, display_name, canonical_host_path, canonical_daemon_path, mount_mode, "
    "registration_mode, revision, status, created_at, updated_at, released_at";

auto read_workspace_row(sqlite3_stmt* row) -> std::expected<workspace, error> {
  auto id          = required_text(row, 0, "workspaces.id");
  auto key         = required_text(row, 1, "workspaces.workspace_key");
  auto host_path   = required_text(row, 3, "workspaces.canonical_host_path");
  auto daemon_path = required_text(row, 4, "workspaces.canonical_daemon_path");
  auto mount       = required_text(row, 5, "workspaces.mount_mode");
  auto mode        = required_text(row, 6, "workspaces.registration_mode");
  auto status      = required_text(row, 8, "workspaces.status");
  if (!id || !key || !host_path || !daemon_path || !mount || !mode || !status)
    return std::unexpected(error(error_code::sqlite, "workspace row is malformed"));
  auto parsed_mount  = parse_workspace_mount_mode(*mount);
  auto parsed_mode   = parse_workspace_registration_mode(*mode);
  auto parsed_status = parse_workspace_status(*status);
  if (!parsed_mount || !parsed_mode || !parsed_status)
    return std::unexpected(error(error_code::sqlite, "workspace row has an unknown enum value"));
  return workspace{
      .id_                    = std::move(*id),
      .workspace_key_         = std::move(*key),
      .display_name_          = optional_text(row, 2),
      .canonical_host_path_   = std::move(*host_path),
      .canonical_daemon_path_ = std::move(*daemon_path),
      .mount_mode_            = *parsed_mount,
      .registration_mode_     = *parsed_mode,
      .revision_              = static_cast<std::uint64_t>(sqlite3_column_int64(row, 7)),
      .status_                = *parsed_status,
      .created_at_            = from_milliseconds(sqlite3_column_int64(row, 9)),
      .updated_at_            = from_milliseconds(sqlite3_column_int64(row, 10)),
      .released_at_           = column_timestamp(row, 11),
  };
}

auto read_workspace_grant_row(sqlite3_stmt* row) -> std::expected<workspace_grant, error> {
  auto id        = required_text(row, 0, "workspace_grants.id");
  auto workspace = required_text(row, 1, "workspace_grants.workspace_id");
  auto principal = required_text(row, 2, "workspace_grants.principal");
  auto status    = required_text(row, 4, "workspace_grants.status");
  if (!id || !workspace || !principal || !status)
    return std::unexpected(error(error_code::sqlite, "workspace grant row is malformed"));
  return workspace_grant{
      .id_           = std::move(*id),
      .workspace_id_ = std::move(*workspace),
      .principal_    = std::move(*principal),
      .revision_     = static_cast<std::uint64_t>(sqlite3_column_int64(row, 3)),
      .active_       = *status == "active",
      .created_at_   = from_milliseconds(sqlite3_column_int64(row, 5)),
      .expires_at_   = column_timestamp(row, 6),
      .revoked_at_   = column_timestamp(row, 7),
  };
}

auto read_workspace_selection_row(sqlite3_stmt* row) -> std::expected<console_workspace_selection, error> {
  auto session   = required_text(row, 0, "console_session_workspaces.console_session_id");
  auto workspace = required_text(row, 1, "console_session_workspaces.workspace_id");
  auto grant     = required_text(row, 3, "console_session_workspaces.workspace_grant_id");
  if (!session || !workspace || !grant)
    return std::unexpected(error(error_code::sqlite, "console workspace selection row is malformed"));
  return console_workspace_selection{
      .console_session_id_ = std::move(*session),
      .workspace_id_       = std::move(*workspace),
      .workspace_revision_ = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
      .workspace_grant_id_ = std::move(*grant),
      .grant_revision_     = static_cast<std::uint64_t>(sqlite3_column_int64(row, 4)),
      .selected_at_        = from_milliseconds(sqlite3_column_int64(row, 5)),
      .updated_at_         = from_milliseconds(sqlite3_column_int64(row, 6)),
      .released_at_        = column_timestamp(row, 7),
  };
}

auto find_authorized_workspace(sqlite3* connection, std::string_view principal, std::string_view id)
    -> std::expected<std::optional<workspace>, error> {
  statement  query;
  const auto sql = std::format("SELECT {} FROM workspaces WHERE id = ?1 AND EXISTS "
                               "(SELECT 1 FROM workspace_grants WHERE workspace_id = workspaces.id AND principal = ?2)",
                               workspace_columns);
  if (auto prepared = query.prepare(connection, sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind workspace id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, principal, "bind workspace principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<workspace>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read authorized workspace"));
  auto result = read_workspace_row(query.get());
  if (!result)
    return std::unexpected(std::move(result.error()));
  return std::optional<workspace>{std::move(*result)};
}

} // namespace

workspace_repository::workspace_repository(database& target) noexcept : _database(&target) {
}

namespace {

// Prepare and step one `LIMIT 0` projection so the statement is compiled against
// the live schema without reading a row. A missing table or renamed column fails
// at prepare time, which is exactly the evidence a readiness probe needs, and the
// query touches no data so it costs one prepare and no page reads.
auto probe_schema(sqlite3* connection, std::string_view sql, std::string_view description) -> std::expected<void, error> {
  statement query;
  if (auto prepared = query.prepare(connection, sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_step(query.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, description));
  return {};
}

// Qualify every column of `workspace_columns` with one table alias. The registry
// probe joins two tables, so its projection cannot use the bare list: `id` is
// present in both `workspaces` and `workspace_grants` and would be ambiguous.
auto qualified_workspace_columns(std::string_view alias) -> std::string {
  std::string qualified;
  for (std::size_t start = 0; start <= workspace_columns.size();) {
    const auto separator = workspace_columns.find(", ", start);
    const auto column    = workspace_columns.substr(start, separator == std::string_view::npos ? separator : separator - start);
    if (!qualified.empty())
      qualified += ", ";
    qualified += alias;
    qualified += '.';
    qualified += column;
    if (separator == std::string_view::npos)
      break;
    start = separator + 2;
  }
  return qualified;
}

} // namespace

auto workspace_repository::probe_registry() const -> std::expected<void, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot probe the workspace registry in a closed database"));
  // The workspaces side of this projection is derived from `workspace_columns` —
  // the very list `register_root` and the show path format into their first
  // statement — rather than restated. A probe that named a narrower set would go
  // on reporting the registry queryable after a column those paths read was
  // renamed or dropped, and the failure would then surface at prepare time inside
  // an admitted operation instead of at the capability gate. Deriving it means the
  // probe cannot advertise a projection the read path could not compile.
  //
  // The grants side stays explicit: `workspace_grants` has its own column set, the
  // probe reads exactly the two columns the registry projection joins for, and
  // there is no shared list to derive them from.
  const auto sql = std::format("SELECT {}, g.principal, g.scopes_json "
                               "FROM workspaces AS w LEFT JOIN workspace_grants AS g ON g.workspace_id = w.id LIMIT 0",
                               qualified_workspace_columns("w"));
  return probe_schema(_database->_impl->connection, sql, "probe workspace registry schema");
}

auto workspace_repository::probe_selection() const -> std::expected<void, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot probe workspace selection in a closed database"));
  return probe_schema(_database->_impl->connection,
                      "SELECT console_session_id, workspace_id, workspace_revision, workspace_grant_id, released_at "
                      "FROM console_session_workspaces LIMIT 0",
                      "probe workspace selection schema");
}

auto workspace_repository::register_root(const workspace_registration& request) -> std::expected<registered_workspace, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot register a workspace in a closed database"));
  if (request.id_.empty() || request.grant_id_.empty() || request.workspace_key_.empty() ||
      request.canonical_host_path_.empty() || request.canonical_daemon_path_.empty() || request.owner_principal_.empty())
    return std::unexpected(error(error_code::invalid_data, "workspace registration is incomplete"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin workspace registration"); !begun)
    return std::unexpected(std::move(begun.error()));

  statement  existing;
  const auto existing_sql = std::format("SELECT {} FROM workspaces WHERE id = ?1 OR workspace_key = ?2", workspace_columns);
  if (auto prepared = existing.prepare(connection, existing_sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, existing.get(), 1, request.id_, "bind registration id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, existing.get(), 2, request.workspace_key_, "bind registration key"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(existing.get());
  if (step == SQLITE_ROW) {
    auto found = read_workspace_row(existing.get());
    if (!found)
      return std::unexpected(std::move(found.error()));
    if (found->id_ != request.id_ || found->workspace_key_ != request.workspace_key_ ||
        found->canonical_host_path_ != request.canonical_host_path_ ||
        found->canonical_daemon_path_ != request.canonical_daemon_path_ || found->mount_mode_ != request.mount_mode_ ||
        found->registration_mode_ != request.registration_mode_)
      return std::unexpected(error(error_code::conflict, "workspace registration identity is already used differently"));
    statement grant_query;
    if (auto prepared =
            grant_query.prepare(connection, "SELECT id, workspace_id, principal, revision, status, created_at, expires_at, "
                                            "revoked_at FROM workspace_grants WHERE workspace_id = ?1 AND principal = ?2");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, grant_query.get(), 1, request.id_, "bind replay grant workspace"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, grant_query.get(), 2, request.owner_principal_, "bind replay grant owner"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(grant_query.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::conflict, "workspace replay does not match its owner grant"));
    auto grant = read_workspace_grant_row(grant_query.get());
    if (!grant)
      return std::unexpected(std::move(grant.error()));
    if (found->status_ == workspace_status::disabled && !grant->active_) {
      statement reactivate_workspace;
      if (auto prepared = reactivate_workspace.prepare(connection, R"sql(
UPDATE workspaces
SET status = 'active', revision = revision + 1, updated_at = ?1, released_at = NULL
WHERE id = ?2 AND status = 'disabled'
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (sqlite3_bind_int64(reactivate_workspace.get(), 1, to_milliseconds(request.created_at_)) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind workspace reactivation time"));
      if (auto bound = bind_text(connection, reactivate_workspace.get(), 2, request.id_, "bind reactivated workspace"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_step(reactivate_workspace.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
        return std::unexpected(constraint_error(connection, "reactivate workspace"));

      statement reactivate_grant;
      if (auto prepared = reactivate_grant.prepare(connection, R"sql(
UPDATE workspace_grants
SET status = 'active', revision = revision + 1, revoked_at = NULL
WHERE id = ?1 AND workspace_id = ?2 AND status = 'revoked'
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, reactivate_grant.get(), 1, grant->id_, "bind reactivated grant"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (auto bound = bind_text(connection, reactivate_grant.get(), 2, request.id_, "bind reactivated grant workspace"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_step(reactivate_grant.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
        return std::unexpected(constraint_error(connection, "reactivate workspace grant"));
      auto reactivated = find_authorized_workspace(connection, request.owner_principal_, request.id_);
      if (!reactivated || !*reactivated)
        return std::unexpected(error(error_code::sqlite, "reactivated workspace cannot be read"));
      found          = std::move(**reactivated);
      grant->active_ = true;
      ++grant->revision_;
      grant->revoked_at_ = std::nullopt;
    }
    if (auto committed = transaction.commit("commit workspace registration replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return registered_workspace{.workspace_ = std::move(*found), .grant_ = std::move(*grant)};
  }
  if (step != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "inspect workspace registration replay"));

  statement insert_workspace;
  if (auto prepared = insert_workspace.prepare(connection, R"sql(
INSERT INTO workspaces
  (id, kind, workspace_key, display_name, canonical_host_path, canonical_daemon_path,
   mount_mode, registration_mode, revision, status, created_at, updated_at)
VALUES (?1, 'registered_root', ?2, ?3, ?4, ?5, ?6, ?7, 1, 'active', ?8, ?8)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array text_values{
      std::tuple{1, std::string_view(request.id_), std::string_view{"bind workspace id"}},
      std::tuple{2, std::string_view(request.workspace_key_), std::string_view{"bind workspace key"}},
      std::tuple{4, std::string_view(request.canonical_host_path_), std::string_view{"bind workspace host root"}},
      std::tuple{5, std::string_view(request.canonical_daemon_path_), std::string_view{"bind workspace daemon root"}},
      std::tuple{6, workspace_mount_mode_name(request.mount_mode_), std::string_view{"bind workspace mount mode"}},
      std::tuple{7, workspace_registration_mode_name(request.registration_mode_),
                 std::string_view{"bind workspace registration mode"}},
  };
  for (const auto& [index, value, context] : text_values)
    if (auto bound = bind_text(connection, insert_workspace.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, insert_workspace.get(), 3, request.display_name_, "bind workspace name");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert_workspace.get(), 8, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert_workspace.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert workspace"));

  statement insert_grant;
  if (auto prepared = insert_grant.prepare(connection, R"sql(
INSERT INTO workspace_grants
  (id, workspace_id, principal, scopes_json, revision, status, created_at)
VALUES (?1, ?2, ?3, '["filesystem.workspace.read"]', 1, 'active', ?4)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value, context] : std::array{
           std::tuple{1, std::string_view(request.grant_id_), std::string_view{"bind workspace grant id"}},
           std::tuple{2, std::string_view(request.id_), std::string_view{"bind workspace grant workspace"}},
           std::tuple{3, std::string_view(request.owner_principal_), std::string_view{"bind workspace grant owner"}},
       })
    if (auto bound = bind_text(connection, insert_grant.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert_grant.get(), 4, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert_grant.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert workspace grant"));

  auto created = find_authorized_workspace(connection, request.owner_principal_, request.id_);
  if (!created || !*created)
    return std::unexpected(error(error_code::sqlite, "created workspace cannot be read"));
  if (auto committed = transaction.commit("commit workspace registration"); !committed)
    return std::unexpected(std::move(committed.error()));
  return registered_workspace{
      .workspace_ = std::move(**created),
      .grant_     = workspace_grant{.id_           = request.grant_id_,
                                    .workspace_id_ = request.id_,
                                    .principal_    = request.owner_principal_,
                                    .revision_     = 1,
                                    .active_       = true,
                                    .created_at_   = request.created_at_,
                                    .expires_at_   = std::nullopt,
                                    .revoked_at_   = std::nullopt},
  };
}

auto workspace_repository::get(std::string_view principal, std::string_view id) const
    -> std::expected<std::optional<workspace>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read a workspace from a closed database"));
  return find_authorized_workspace(_database->_impl->connection, principal, id);
}

auto workspace_repository::list(std::string_view principal, std::size_t offset, std::size_t limit) const
    -> std::expected<std::vector<workspace>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot list workspaces from a closed database"));
  if (limit == 0U || limit > 101U || offset > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()))
    return std::unexpected(error(error_code::invalid_data, "workspace page parameters are invalid"));
  auto*      connection = _database->_impl->connection;
  statement  query;
  const auto sql = std::format("SELECT {} FROM workspaces WHERE EXISTS "
                               "(SELECT 1 FROM workspace_grants WHERE workspace_id = workspaces.id AND principal = ?1) "
                               "ORDER BY updated_at DESC, id ASC LIMIT ?2 OFFSET ?3",
                               workspace_columns);
  if (auto prepared = query.prepare(connection, sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, principal, "bind workspace list principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(query.get(), 2, static_cast<std::int64_t>(limit)) != SQLITE_OK ||
      sqlite3_bind_int64(query.get(), 3, static_cast<std::int64_t>(offset)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind workspace page bounds"));
  std::vector<workspace> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return result;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "list authorized workspaces"));
    auto record = read_workspace_row(query.get());
    if (!record)
      return std::unexpected(std::move(record.error()));
    result.push_back(std::move(*record));
  }
}

auto workspace_repository::select(std::string_view principal, std::string_view console_session_id, std::string_view workspace_id,
                                  std::uint64_t expected_revision, timestamp selected_at)
    -> std::expected<console_workspace_selection, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot select a workspace in a closed database"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin console workspace selection"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement authority;
  if (auto prepared = authority.prepare(connection, R"sql(
SELECT workspace_grants.id, workspace_grants.revision
FROM console_sessions
INNER JOIN workspaces ON workspaces.id = ?1
INNER JOIN workspace_grants ON workspace_grants.workspace_id = workspaces.id
WHERE console_sessions.id = ?2 AND console_sessions.owner_principal = ?3
  AND console_sessions.status = 'open' AND workspaces.status = 'active'
  AND workspaces.revision = ?4 AND workspace_grants.principal = ?3
  AND workspace_grants.status = 'active'
  AND (workspace_grants.expires_at IS NULL OR workspace_grants.expires_at > ?5)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value, context] : std::array{
           std::tuple{1, workspace_id, std::string_view{"bind selection workspace"}},
           std::tuple{2, console_session_id, std::string_view{"bind selection console"}},
           std::tuple{3, principal, std::string_view{"bind selection principal"}},
       })
    if (auto bound = bind_text(connection, authority.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  if (expected_revision > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ||
      sqlite3_bind_int64(authority.get(), 4, static_cast<std::int64_t>(expected_revision)) != SQLITE_OK ||
      sqlite3_bind_int64(authority.get(), 5, to_milliseconds(selected_at)) != SQLITE_OK)
    return std::unexpected(error(error_code::invalid_data, "workspace selection revision is invalid"));
  if (sqlite3_step(authority.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::not_found, "workspace selection authority was not found"));
  auto grant_id = required_text(authority.get(), 0, "workspace_grants.id");
  if (!grant_id)
    return std::unexpected(std::move(grant_id.error()));
  const auto grant_revision = sqlite3_column_int64(authority.get(), 1);

  statement existing;
  if (auto prepared = existing.prepare(connection, "SELECT console_session_id, workspace_id, workspace_revision, "
                                                   "workspace_grant_id, grant_revision, selected_at, updated_at, released_at "
                                                   "FROM console_session_workspaces WHERE console_session_id = ?1");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, existing.get(), 1, console_session_id, "bind existing selected console"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto existing_step = sqlite3_step(existing.get());
  if (existing_step == SQLITE_ROW) {
    auto selection = read_workspace_selection_row(existing.get());
    if (!selection)
      return std::unexpected(std::move(selection.error()));
    if (!selection->released_at_ && selection->workspace_id_ == workspace_id &&
        selection->workspace_revision_ == expected_revision && selection->workspace_grant_id_ == *grant_id &&
        selection->grant_revision_ == static_cast<std::uint64_t>(grant_revision)) {
      if (auto committed = transaction.commit("commit console workspace selection replay"); !committed)
        return std::unexpected(std::move(committed.error()));
      return selection;
    }
  } else if (existing_step != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "inspect existing console workspace selection"));
  }

  statement upsert;
  if (auto prepared = upsert.prepare(connection, R"sql(
INSERT INTO console_session_workspaces
  (console_session_id, workspace_id, workspace_revision, workspace_grant_id, grant_revision,
   selected_at, updated_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?6)
ON CONFLICT(console_session_id) DO UPDATE SET
  workspace_id = excluded.workspace_id,
  workspace_revision = excluded.workspace_revision,
  workspace_grant_id = excluded.workspace_grant_id,
  grant_revision = excluded.grant_revision,
  updated_at = excluded.updated_at,
  released_at = NULL
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value, context] : std::array{
           std::tuple{1, console_session_id, std::string_view{"bind selected console"}},
           std::tuple{2, workspace_id, std::string_view{"bind selected workspace"}},
           std::tuple{4, std::string_view(*grant_id), std::string_view{"bind selected grant"}},
       })
    if (auto bound = bind_text(connection, upsert.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(upsert.get(), 3, static_cast<std::int64_t>(expected_revision)) != SQLITE_OK ||
      sqlite3_bind_int64(upsert.get(), 5, grant_revision) != SQLITE_OK ||
      sqlite3_bind_int64(upsert.get(), 6, to_milliseconds(selected_at)) != SQLITE_OK || sqlite3_step(upsert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "select console workspace"));

  statement read;
  if (auto prepared = read.prepare(connection, "SELECT console_session_id, workspace_id, workspace_revision, "
                                               "workspace_grant_id, grant_revision, selected_at, updated_at, released_at "
                                               "FROM console_session_workspaces WHERE console_session_id = ?1");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, read.get(), 1, console_session_id, "bind selected console read"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(read.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::sqlite, "selected console workspace cannot be read"));
  auto result = read_workspace_selection_row(read.get());
  if (!result)
    return std::unexpected(std::move(result.error()));
  if (auto committed = transaction.commit("commit console workspace selection"); !committed)
    return std::unexpected(std::move(committed.error()));
  return result;
}

auto workspace_repository::release_selection(std::string_view principal, std::string_view console_session_id,
                                             timestamp released_at)
    -> std::expected<std::optional<console_workspace_selection>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot release a workspace selection in a closed database"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin console workspace release"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE console_session_workspaces
SET released_at = ?1, updated_at = ?1
WHERE console_session_id = ?2 AND released_at IS NULL
  AND EXISTS (
    SELECT 1 FROM console_sessions
    WHERE id = console_session_workspaces.console_session_id AND owner_principal = ?3
  )
RETURNING console_session_id, workspace_id, workspace_revision, workspace_grant_id,
          grant_revision, selected_at, updated_at, released_at
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(update.get(), 1, to_milliseconds(released_at)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind workspace selection release time"));
  if (auto bound = bind_text(connection, update.get(), 2, console_session_id, "bind released console"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, update.get(), 3, principal, "bind release principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(update.get());
  if (step == SQLITE_DONE) {
    if (auto committed = transaction.commit("commit empty console workspace release"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::optional<console_workspace_selection>{};
  }
  if (step != SQLITE_ROW)
    return std::unexpected(constraint_error(connection, "release console workspace"));
  auto result = read_workspace_selection_row(update.get());
  if (!result)
    return std::unexpected(std::move(result.error()));
  if (sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "finish workspace selection release"));
  if (auto committed = transaction.commit("commit console workspace release"); !committed)
    return std::unexpected(std::move(committed.error()));
  return std::optional<console_workspace_selection>{std::move(*result)};
}

auto workspace_repository::transition(std::string_view principal, std::string_view id, std::uint64_t expected_revision,
                                      workspace_status target, timestamp changed_at) -> std::expected<workspace, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot transition a workspace in a closed database"));
  if (expected_revision == 0U || expected_revision >= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
    return std::unexpected(error(error_code::invalid_data, "workspace revision is invalid"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin workspace transition"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto current = find_authorized_workspace(connection, principal, id);
  if (!current)
    return std::unexpected(std::move(current.error()));
  if (!*current)
    return std::unexpected(error(error_code::not_found, "workspace does not exist"));
  if ((**current).revision_ != expected_revision)
    return std::unexpected(error(error_code::conflict, "workspace revision does not match"));
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE workspaces
SET status = ?1, revision = revision + 1, updated_at = ?2,
    released_at = CASE WHEN ?1 = 'disabled' THEN ?2 ELSE NULL END
WHERE id = ?3 AND revision = ?4
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update.get(), 1, workspace_status_name(target), "bind workspace target status"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(changed_at)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind workspace transition time"));
  if (auto bound = bind_text(connection, update.get(), 3, id, "bind transitioning workspace"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 4, static_cast<std::int64_t>(expected_revision)) != SQLITE_OK ||
      sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(constraint_error(connection, "transition workspace"));
  if (target == workspace_status::disabled) {
    statement revoke;
    if (auto prepared = revoke.prepare(connection, R"sql(
UPDATE workspace_grants
SET status = 'revoked', revision = revision + 1, revoked_at = ?1
WHERE workspace_id = ?2 AND status = 'active'
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (sqlite3_bind_int64(revoke.get(), 1, to_milliseconds(changed_at)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind workspace grant revocation time"));
    if (auto bound = bind_text(connection, revoke.get(), 2, id, "bind revoked workspace grants"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(revoke.get()) != SQLITE_DONE)
      return std::unexpected(constraint_error(connection, "revoke workspace grants"));
  }
  auto changed = find_authorized_workspace(connection, principal, id);
  if (!changed || !*changed)
    return std::unexpected(error(error_code::sqlite, "transitioned workspace cannot be read"));
  auto result = std::move(**changed);
  if (auto committed = transaction.commit("commit workspace transition"); !committed)
    return std::unexpected(std::move(committed.error()));
  return result;
}

namespace {

constexpr std::string_view workspace_read_arguments_schema =
    R"json({"additionalProperties":false,"properties":{"length":{"minimum":0,"type":"integer"},"offset":{"minimum":0,"type":"integer"},"path":{"type":"string"}},"required":["path"],"type":"object"})json";
constexpr std::string_view workspace_read_result_schema =
    R"json({"additionalProperties":false,"properties":{"actual_length":{"minimum":0,"type":"integer"},"actual_offset":{"minimum":0,"type":"integer"},"content":{"type":"string"},"content_encoding":{"enum":["utf8","base64"]},"normalized_path":{"type":"string"},"requested_length":{"minimum":0,"type":["integer","null"]},"requested_offset":{"minimum":0,"type":"integer"},"sha256":{"pattern":"^[0-9a-f]{64}$","type":"string"},"truncated":{"type":"boolean"}},"required":["normalized_path","requested_offset","requested_length","actual_offset","actual_length","truncated","content_encoding","content","sha256"],"type":"object"})json";
constexpr std::string_view workspace_read_implementation_version = "centurion.workspace.read-file.v1";

auto tool_effect_class_name(tool_effect_class value) noexcept -> std::string_view {
  switch (value) {
  case tool_effect_class::idempotent_read:
    return "idempotent_read";
  }
  std::unreachable();
}

auto tool_limits_json(const workspace_read_tool_limits& limits) -> std::string {
  return std::format("{{\"blocking_queue_admission_ms\":{},\"maximum_continuations_per_turn\":{},\"maximum_path_bytes\":{},"
                     "\"maximum_read_bytes\":{},\"maximum_result_bytes\":{},\"maximum_sequential_calls_per_turn\":{},"
                     "\"read_deadline_ms\":{}}}",
                     limits.blocking_queue_admission_.count(), limits.maximum_continuations_per_turn_, limits.maximum_path_bytes_,
                     limits.maximum_read_bytes_, limits.maximum_result_bytes_, limits.maximum_sequential_calls_per_turn_,
                     limits.read_deadline_.count());
}

auto parse_tool_limits(std::string_view json) -> std::expected<workspace_read_tool_limits, error> {
  workspace_read_tool_limits   result{};
  constexpr std::array         prefixes{std::string_view{"{\"blocking_queue_admission_ms\":"},
                                        std::string_view{",\"maximum_continuations_per_turn\":"},
                                        std::string_view{",\"maximum_path_bytes\":"},
                                        std::string_view{",\"maximum_read_bytes\":"},
                                        std::string_view{",\"maximum_result_bytes\":"},
                                        std::string_view{",\"maximum_sequential_calls_per_turn\":"},
                                        std::string_view{",\"read_deadline_ms\":"}};
  std::array<std::uint64_t, 7> parsed{};
  auto                         remaining = json;
  for (std::size_t index = 0; index < prefixes.size(); ++index) {
    if (!remaining.starts_with(prefixes[index]))
      return std::unexpected(error(error_code::invalid_data, "tool limits are not canonical"));
    remaining.remove_prefix(prefixes[index].size());
    const auto* first = remaining.data();
    const auto* last  = first + remaining.size();
    const auto  value = std::from_chars(first, last, parsed[index]);
    if (value.ec != std::errc{})
      return std::unexpected(error(error_code::invalid_data, "tool limits contain an invalid integer"));
    remaining.remove_prefix(static_cast<std::size_t>(value.ptr - first));
  }
  if (remaining != "}")
    return std::unexpected(error(error_code::invalid_data, "tool limits contain trailing data"));
  constexpr auto maximum_duration = static_cast<std::uint64_t>(std::numeric_limits<std::chrono::milliseconds::rep>::max());
  if (parsed[0] > maximum_duration || parsed[6] > maximum_duration)
    return std::unexpected(error(error_code::invalid_data, "tool limits contain an out-of-range duration"));
  result.blocking_queue_admission_          = std::chrono::milliseconds(parsed[0]);
  result.maximum_continuations_per_turn_    = parsed[1];
  result.maximum_path_bytes_                = parsed[2];
  result.maximum_read_bytes_                = parsed[3];
  result.maximum_result_bytes_              = parsed[4];
  result.maximum_sequential_calls_per_turn_ = parsed[5];
  result.read_deadline_                     = std::chrono::milliseconds(parsed[6]);
  return result;
}

auto tool_definition_manifest(const tool_definition& definition) -> std::string {
  return std::format("{{\"arguments_schema\":{},\"capability\":\"{}\",\"effect_class\":\"{}\","
                     "\"implementation_version\":\"{}\",\"limits\":{},\"name\":\"{}\",\"result_schema\":{},\"version\":{}}}",
                     definition.arguments_schema_json_, definition.capability_, tool_effect_class_name(definition.effect_class_),
                     definition.implementation_version_, tool_limits_json(definition.limits_), definition.name_,
                     definition.result_schema_json_, definition.version_);
}

auto read_tool_definition_row(sqlite3_stmt* row) -> std::expected<tool_definition, error> {
  const auto id             = required_text(row, 0, "tool_definitions.id");
  const auto name           = required_text(row, 1, "tool_definitions.name");
  const auto effect         = required_text(row, 3, "tool_definitions.effect_class");
  const auto capability     = required_text(row, 4, "tool_definitions.capability");
  const auto arguments      = required_text(row, 5, "tool_definitions.arguments_schema_json");
  const auto result         = required_text(row, 6, "tool_definitions.result_schema_json");
  const auto implementation = required_text(row, 7, "tool_definitions.implementation_version");
  const auto digest         = required_text(row, 8, "tool_definitions.definition_sha256");
  const auto limits_json    = required_text(row, 9, "tool_definitions.limits_json");
  if (!id || !name || !effect || !capability || !arguments || !result || !implementation || !digest || !limits_json)
    return std::unexpected(error(error_code::sqlite, "tool definition row is malformed"));
  if (*effect != "idempotent_read")
    return std::unexpected(error(error_code::invalid_data, "tool definition effect class is unknown"));
  auto limits = parse_tool_limits(*limits_json);
  if (!limits)
    return std::unexpected(std::move(limits.error()));
  return tool_definition{
      .id_                     = *id,
      .name_                   = *name,
      .version_                = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
      .effect_class_           = tool_effect_class::idempotent_read,
      .capability_             = *capability,
      .arguments_schema_json_  = *arguments,
      .result_schema_json_     = *result,
      .implementation_version_ = *implementation,
      .definition_sha256_      = *digest,
      .limits_                 = *limits,
      .created_at_             = from_milliseconds(sqlite3_column_int64(row, 10)),
  };
}

auto same_tool_definition(const tool_definition& left, const tool_definition& right) -> bool {
  return left.id_ == right.id_ && left.name_ == right.name_ && left.version_ == right.version_ &&
         left.effect_class_ == right.effect_class_ && left.capability_ == right.capability_ &&
         left.arguments_schema_json_ == right.arguments_schema_json_ && left.result_schema_json_ == right.result_schema_json_ &&
         left.implementation_version_ == right.implementation_version_ && left.definition_sha256_ == right.definition_sha256_ &&
         left.limits_ == right.limits_;
}

auto valid_tool_limits(const workspace_read_tool_limits& limits) -> bool {
  const workspace_read_tool_limits defaults{};
  return limits.maximum_path_bytes_ > 0U && limits.maximum_path_bytes_ <= defaults.maximum_path_bytes_ &&
         limits.maximum_read_bytes_ > 0U && limits.maximum_read_bytes_ <= defaults.maximum_read_bytes_ &&
         limits.maximum_result_bytes_ > 0U && limits.maximum_result_bytes_ <= defaults.maximum_result_bytes_ &&
         limits.maximum_sequential_calls_per_turn_ > 0U &&
         limits.maximum_sequential_calls_per_turn_ <= defaults.maximum_sequential_calls_per_turn_ &&
         limits.maximum_continuations_per_turn_ > 0U &&
         limits.maximum_continuations_per_turn_ <= defaults.maximum_continuations_per_turn_ &&
         limits.read_deadline_ > std::chrono::milliseconds::zero() && limits.read_deadline_ <= defaults.read_deadline_ &&
         limits.blocking_queue_admission_ > std::chrono::milliseconds::zero() &&
         limits.blocking_queue_admission_ <= defaults.blocking_queue_admission_;
}

auto snapshot_manifest(const new_agent_tool_snapshot& request, const tool_definition& definition) -> std::string {
  const auto authority = request.authority_
                             ? std::format("{{\"grant_revision\":{},\"workspace_grant_id\":\"{}\","
                                           "\"workspace_id\":\"{}\",\"workspace_revision\":{}}}",
                                           request.authority_->grant_revision_, request.authority_->workspace_grant_id_,
                                           request.authority_->workspace_id_, request.authority_->workspace_revision_)
                             : std::string("null");
  const auto entries   = request.include_workspace_read_ ? std::format("[{{\"definition_sha256\":\"{}\",\"ordinal\":1,"
                                                                       "\"tool_definition_id\":\"{}\"}}]",
                                                                       definition.definition_sha256_, definition.id_)
                                                         : std::string("[]");
  return std::format("{{\"authority\":{},\"entries\":{},\"limits\":{},\"session_id\":\"{}\"}}", authority, entries,
                     tool_limits_json(request.limits_), request.session_id_);
}

auto read_agent_tool_snapshot(sqlite3* connection, std::string_view column, std::string_view value)
    -> std::expected<std::optional<agent_tool_snapshot>, error> {
  statement  query;
  const auto sql =
      std::format("SELECT id, session_id, workspace_id, workspace_revision, workspace_grant_id, grant_revision, limits_json, "
                  "snapshot_sha256, created_at FROM agent_tool_snapshots WHERE {} = ?1",
                  column);
  if (auto prepared = query.prepare(connection, sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, value, "bind agent tool snapshot lookup"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<agent_tool_snapshot>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read agent tool snapshot"));
  auto id          = required_text(query.get(), 0, "agent_tool_snapshots.id");
  auto session     = required_text(query.get(), 1, "agent_tool_snapshots.session_id");
  auto limits_text = required_text(query.get(), 6, "agent_tool_snapshots.limits_json");
  auto digest      = required_text(query.get(), 7, "agent_tool_snapshots.snapshot_sha256");
  if (!id || !session || !limits_text || !digest)
    return std::unexpected(error(error_code::sqlite, "agent tool snapshot row is malformed"));
  auto limits = parse_tool_limits(*limits_text);
  if (!limits)
    return std::unexpected(std::move(limits.error()));
  std::optional<tool_snapshot_authority> authority;
  if (sqlite3_column_type(query.get(), 2) != SQLITE_NULL) {
    authority = tool_snapshot_authority{
        .workspace_id_       = *required_text(query.get(), 2, "agent_tool_snapshots.workspace_id"),
        .workspace_revision_ = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 3)),
        .workspace_grant_id_ = *required_text(query.get(), 4, "agent_tool_snapshots.workspace_grant_id"),
        .grant_revision_     = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 5)),
    };
  }
  agent_tool_snapshot snapshot{.id_              = *id,
                               .session_id_      = *session,
                               .authority_       = std::move(authority),
                               .limits_          = *limits,
                               .snapshot_sha256_ = *digest,
                               .created_at_      = from_milliseconds(sqlite3_column_int64(query.get(), 8)),
                               .entries_         = {}};
  statement           entries;
  if (auto prepared = entries.prepare(connection, R"sql(
SELECT ordinal, tool_definition_id, definition_sha256
FROM agent_tool_snapshot_entries WHERE snapshot_id = ?1 ORDER BY ordinal
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, entries.get(), 1, snapshot.id_, "bind tool snapshot entries"); !bound)
    return std::unexpected(std::move(bound.error()));
  int entry_step = SQLITE_ROW;
  while ((entry_step = sqlite3_step(entries.get())) == SQLITE_ROW) {
    snapshot.entries_.push_back(agent_tool_snapshot_entry{
        .ordinal_            = static_cast<std::size_t>(sqlite3_column_int64(entries.get(), 0)),
        .tool_definition_id_ = *required_text(entries.get(), 1, "agent_tool_snapshot_entries.tool_definition_id"),
        .definition_sha256_  = *required_text(entries.get(), 2, "agent_tool_snapshot_entries.definition_sha256"),
    });
  }
  if (entry_step != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "read agent tool snapshot entries"));
  const auto includes_workspace_read = snapshot.entries_.size() == 1U && snapshot.entries_[0].ordinal_ == 1U &&
                                       snapshot.entries_[0].tool_definition_id_ == workspace_read_file_definition_id &&
                                       snapshot.entries_[0].definition_sha256_ == workspace_read_file_definition_sha256;
  if ((!snapshot.authority_ && !snapshot.entries_.empty()) ||
      (snapshot.authority_ && (!includes_workspace_read || snapshot.entries_.size() != 1U)))
    return std::unexpected(error(error_code::invalid_data, "agent tool snapshot shape or exact definition is invalid"));
  if (snapshot.authority_) {
    statement authority_query;
    if (auto prepared = authority_query.prepare(connection, R"sql(
SELECT 1
FROM agent_sessions
JOIN agent_context_snapshots ON agent_context_snapshots.id = agent_sessions.context_snapshot_id
JOIN console_sessions ON console_sessions.id = agent_context_snapshots.console_session_id
JOIN workspace_grants ON workspace_grants.id = ?2
WHERE agent_sessions.id = ?1
  AND workspace_grants.workspace_id = ?3
  AND console_sessions.owner_principal = workspace_grants.principal
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    for (const auto& [index, binding_value] : std::array{std::pair{1, std::string_view(snapshot.session_id_)},
                                                         std::pair{2, std::string_view(snapshot.authority_->workspace_grant_id_)},
                                                         std::pair{3, std::string_view(snapshot.authority_->workspace_id_)}}) {
      if (auto bound =
              bind_text(connection, authority_query.get(), index, binding_value, "bind tool snapshot authority validation");
          !bound)
        return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(authority_query.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::invalid_data, "agent tool snapshot context principal is invalid"));
  }
  const new_agent_tool_snapshot durable_request{
      .id_                     = snapshot.id_,
      .session_id_             = snapshot.session_id_,
      .authority_              = snapshot.authority_,
      .limits_                 = snapshot.limits_,
      .include_workspace_read_ = includes_workspace_read,
      .created_at_             = snapshot.created_at_,
  };
  const auto expected_digest =
      crypto::sha256_hex(snapshot_manifest(durable_request, compiled_workspace_read_file_definition(snapshot.created_at_)));
  if (snapshot.snapshot_sha256_ != expected_digest)
    return std::unexpected(error(error_code::invalid_data, "agent tool snapshot digest is invalid"));
  return std::optional<agent_tool_snapshot>{std::move(snapshot)};
}

auto reconciled_workspace_read_definition(sqlite3* connection, timestamp observed_at) -> std::expected<tool_definition, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, name, version, effect_class, capability, arguments_schema_json, result_schema_json,
       implementation_version, definition_sha256, limits_json, created_at
FROM tool_definitions WHERE id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, workspace_read_file_definition_id, "bind compiled tool identity");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::conflict, "compiled workspace read definition is not reconciled"));
  auto durable = read_tool_definition_row(query.get());
  if (!durable)
    return std::unexpected(std::move(durable.error()));
  const auto compiled = compiled_workspace_read_file_definition(observed_at);
  if (!same_tool_definition(*durable, compiled))
    return std::unexpected(error(error_code::conflict, "compiled workspace read definition is not reconciled"));
  return *durable;
}

auto freeze_tool_snapshot_row(sqlite3* connection, const new_agent_tool_snapshot& request, const tool_definition& compiled)
    -> std::expected<agent_tool_snapshot, error> {
  const auto digest   = crypto::sha256_hex(snapshot_manifest(request, compiled));
  auto       existing = read_agent_tool_snapshot(connection, "session_id", request.session_id_);
  if (!existing)
    return std::unexpected(std::move(existing.error()));
  if (*existing) {
    const auto& value         = **existing;
    const auto  entry_matches = request.include_workspace_read_
                                    ? value.entries_.size() == 1U && value.entries_[0].ordinal_ == 1U &&
                                          value.entries_[0].tool_definition_id_ == compiled.id_ &&
                                          value.entries_[0].definition_sha256_ == compiled.definition_sha256_
                                    : value.entries_.empty();
    if (value.id_ != request.id_ || value.authority_ != request.authority_ || value.limits_ != request.limits_ ||
        value.snapshot_sha256_ != digest || value.created_at_ != request.created_at_ || !entry_matches)
      return std::unexpected(error(error_code::conflict, "agent tool snapshot replay disagrees with durable lineage"));
    return value;
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO agent_tool_snapshots
  (id, session_id, workspace_id, workspace_revision, workspace_grant_id, grant_revision,
   limits_json, snapshot_sha256, created_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, insert.get(), 1, request.id_, "bind tool snapshot identity"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, insert.get(), 2, request.session_id_, "bind tool snapshot session"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto workspace_id = request.authority_ ? std::optional{request.authority_->workspace_id_} : std::nullopt;
  const auto grant_id     = request.authority_ ? std::optional{request.authority_->workspace_grant_id_} : std::nullopt;
  if (auto bound = bind_optional_text(connection, insert.get(), 3, workspace_id, "bind tool snapshot workspace"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (request.authority_) {
    if (sqlite3_bind_int64(insert.get(), 4, static_cast<sqlite3_int64>(request.authority_->workspace_revision_)) != SQLITE_OK ||
        sqlite3_bind_int64(insert.get(), 6, static_cast<sqlite3_int64>(request.authority_->grant_revision_)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind tool snapshot authority revisions"));
  } else if (sqlite3_bind_null(insert.get(), 4) != SQLITE_OK || sqlite3_bind_null(insert.get(), 6) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind empty tool snapshot authority revisions"));
  }
  if (auto bound = bind_optional_text(connection, insert.get(), 5, grant_id, "bind tool snapshot grant"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto limits = tool_limits_json(request.limits_);
  if (auto bound = bind_text(connection, insert.get(), 7, limits, "bind tool snapshot limits"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, insert.get(), 8, digest, "bind tool snapshot digest"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert.get(), 9, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert agent tool snapshot"));
  if (request.include_workspace_read_) {
    statement entry;
    if (auto prepared = entry.prepare(connection, R"sql(
INSERT INTO agent_tool_snapshot_entries (snapshot_id, ordinal, tool_definition_id, definition_sha256)
VALUES (?1, 1, ?2, ?3)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    for (const auto& [index, value] :
         std::array{std::pair{1, std::string_view(request.id_)}, std::pair{2, std::string_view(compiled.id_)},
                    std::pair{3, std::string_view(compiled.definition_sha256_)}}) {
      if (auto bound = bind_text(connection, entry.get(), index, value, "bind tool snapshot entry"); !bound)
        return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(entry.get()) != SQLITE_DONE)
      return std::unexpected(constraint_error(connection, "insert agent tool snapshot entry"));
  }
  auto created = read_agent_tool_snapshot(connection, "id", request.id_);
  if (!created || !*created)
    return std::unexpected(created ? error(error_code::sqlite, "inserted agent tool snapshot is missing")
                                   : std::move(created.error()));
  return std::move(**created);
}

} // namespace

auto compiled_workspace_read_file_definition(timestamp created_at) -> tool_definition {
  tool_definition definition{
      .id_                     = std::string(workspace_read_file_definition_id),
      .name_                   = std::string(workspace_read_file_tool_name),
      .version_                = 1U,
      .effect_class_           = tool_effect_class::idempotent_read,
      .capability_             = std::string(workspace_read_file_capability),
      .arguments_schema_json_  = std::string(workspace_read_arguments_schema),
      .result_schema_json_     = std::string(workspace_read_result_schema),
      .implementation_version_ = std::string(workspace_read_implementation_version),
      .definition_sha256_      = {},
      .limits_                 = {},
      .created_at_             = created_at,
  };
  definition.definition_sha256_ = std::string(workspace_read_file_definition_sha256);
  return definition;
}

tool_registry_repository::tool_registry_repository(database& target) noexcept : _database(&target) {
}

auto tool_registry_repository::definition(std::string_view id) const -> std::expected<std::optional<tool_definition>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read tool registry from a closed database"));
  statement query;
  if (auto prepared = query.prepare(_database->_impl->connection, R"sql(
SELECT id, name, version, effect_class, capability, arguments_schema_json, result_schema_json,
       implementation_version, definition_sha256, limits_json, created_at
FROM tool_definitions WHERE id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(_database->_impl->connection, query.get(), 1, id, "bind tool definition identity"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<tool_definition>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(_database->_impl->connection, "read tool definition"));
  auto result = read_tool_definition_row(query.get());
  if (!result)
    return std::unexpected(std::move(result.error()));
  return std::optional<tool_definition>{std::move(*result)};
}

auto tool_registry_repository::reconcile(const tool_definition& compiled) -> std::expected<void, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot reconcile tool registry on a closed database"));
  const auto expected = compiled_workspace_read_file_definition(compiled.created_at_);
  if (!same_tool_definition(compiled, expected) ||
      compiled.definition_sha256_ != crypto::sha256_hex(tool_definition_manifest(compiled)))
    return std::unexpected(error(error_code::invalid_data, "compiled workspace read definition is invalid"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin tool registry reconciliation"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement count;
  if (auto prepared = count.prepare(connection, "SELECT count(*) FROM tool_definitions WHERE id <> ?1"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, count.get(), 1, compiled.id_, "bind compiled tool identity"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(count.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "count unknown tool definitions"));
  if (sqlite3_column_int64(count.get(), 0) != 0)
    return std::unexpected(error(error_code::conflict, "durable tool registry contains an unknown definition"));
  auto existing = definition(compiled.id_);
  if (!existing)
    return std::unexpected(std::move(existing.error()));
  if (*existing) {
    if (!same_tool_definition(**existing, compiled))
      return std::unexpected(error(error_code::conflict, "durable tool definition disagrees with compiled metadata"));
    return transaction.commit("commit exact tool registry replay");
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO tool_definitions
  (id, name, version, effect_class, capability, arguments_schema_json, result_schema_json,
   implementation_version, definition_sha256, limits_json, created_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const auto limits = tool_limits_json(compiled.limits_);
  for (const auto& [index, value] : std::array{
           std::pair{1, std::string_view(compiled.id_)}, std::pair{2, std::string_view(compiled.name_)},
           std::pair{4, tool_effect_class_name(compiled.effect_class_)}, std::pair{5, std::string_view(compiled.capability_)},
           std::pair{6, std::string_view(compiled.arguments_schema_json_)},
           std::pair{7, std::string_view(compiled.result_schema_json_)},
           std::pair{8, std::string_view(compiled.implementation_version_)},
           std::pair{9, std::string_view(compiled.definition_sha256_)}, std::pair{10, std::string_view(limits)}}) {
    if (auto bound = bind_text(connection, insert.get(), index, value, "bind compiled tool definition"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert.get(), 3, static_cast<sqlite3_int64>(compiled.version_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 11, to_milliseconds(compiled.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert compiled tool definition"));
  return transaction.commit("commit tool registry reconciliation");
}

auto tool_registry_repository::snapshot_for_session(std::string_view session_id) const
    -> std::expected<std::optional<agent_tool_snapshot>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read tool snapshot from a closed database"));
  return read_agent_tool_snapshot(_database->_impl->connection, "session_id", session_id);
}

namespace {

constexpr std::string_view tool_call_columns =
    "id, session_id, model_attempt_id, call_key, tool_definition_id, tool_snapshot_id, tool_name, workspace_id, "
    "workspace_revision, workspace_grant_id, grant_revision, effect_class, capability, status, arguments_json, "
    "arguments_sha256, generation, provider_call_id, dispatch_evidence_json, result_json, result_sha256, error_json, "
    "authorization_json, reconciliation_policy_json, retention_status, audit_hold, started_at, completed_at, "
    "record_version, turn_id, input_checkpoint_id, batch_ordinal, batch_position";

auto parse_tool_call_status(std::string_view value) -> std::expected<tool_call_status, error> {
  if (value == "tool_call_accepted")
    return tool_call_status::accepted;
  if (value == "tool_pending")
    return tool_call_status::pending;
  if (value == "tool_dispatched")
    return tool_call_status::dispatched;
  if (value == "tool_succeeded")
    return tool_call_status::succeeded;
  if (value == "tool_failed")
    return tool_call_status::failed;
  return std::unexpected(error(error_code::sqlite, "tool call row has unknown status"));
}

auto tool_call_retention_name(tool_call_retention value) noexcept -> std::string_view {
  switch (value) {
  case tool_call_retention::retained:
    return "retained";
  case tool_call_retention::archive_eligible:
    return "archive_eligible";
  case tool_call_retention::archived:
    return "archived";
  }
  std::unreachable();
}

auto parse_tool_call_retention(std::string_view value) -> std::expected<tool_call_retention, error> {
  if (value == "retained")
    return tool_call_retention::retained;
  if (value == "archive_eligible")
    return tool_call_retention::archive_eligible;
  if (value == "archived")
    return tool_call_retention::archived;
  return std::unexpected(error(error_code::sqlite, "tool call row has unknown retention status"));
}

auto tool_call_attempt_state_name(tool_call_attempt_state value) noexcept -> std::string_view {
  switch (value) {
  case tool_call_attempt_state::prepared:
    return "prepared";
  case tool_call_attempt_state::dispatched:
    return "dispatched";
  case tool_call_attempt_state::ambiguous:
    return "ambiguous";
  case tool_call_attempt_state::completed:
    return "completed";
  }
  std::unreachable();
}

auto parse_tool_call_attempt_state(std::string_view value) -> std::expected<tool_call_attempt_state, error> {
  if (value == "prepared")
    return tool_call_attempt_state::prepared;
  if (value == "dispatched")
    return tool_call_attempt_state::dispatched;
  if (value == "ambiguous")
    return tool_call_attempt_state::ambiguous;
  if (value == "completed")
    return tool_call_attempt_state::completed;
  return std::unexpected(error(error_code::sqlite, "tool call attempt row has unknown state"));
}

auto tool_call_attempt_outcome_name(tool_call_attempt_outcome value) noexcept -> std::string_view {
  switch (value) {
  case tool_call_attempt_outcome::succeeded:
    return "succeeded";
  case tool_call_attempt_outcome::failed:
    return "failed";
  case tool_call_attempt_outcome::cancelled:
    return "cancelled";
  case tool_call_attempt_outcome::ambiguous:
    return "ambiguous";
  }
  std::unreachable();
}

auto parse_tool_call_attempt_outcome(std::string_view value) -> std::expected<tool_call_attempt_outcome, error> {
  if (value == "succeeded")
    return tool_call_attempt_outcome::succeeded;
  if (value == "failed")
    return tool_call_attempt_outcome::failed;
  if (value == "cancelled")
    return tool_call_attempt_outcome::cancelled;
  if (value == "ambiguous")
    return tool_call_attempt_outcome::ambiguous;
  return std::unexpected(error(error_code::sqlite, "tool call attempt row has unknown outcome"));
}

auto tool_json_string(std::string_view value) -> std::string {
  constexpr std::array digits{'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  std::string          result;
  result.reserve(value.size() + 2U);
  result.push_back('"');
  for (const auto character : value) {
    const auto byte = static_cast<unsigned char>(character);
    switch (character) {
    case '"':
      result += "\\\"";
      break;
    case '\\':
      result += "\\\\";
      break;
    case '\b':
      result += "\\b";
      break;
    case '\f':
      result += "\\f";
      break;
    case '\n':
      result += "\\n";
      break;
    case '\r':
      result += "\\r";
      break;
    case '\t':
      result += "\\t";
      break;
    default:
      if (byte < 0x20U) {
        result += "\\u00";
        result.push_back(digits[byte >> 4U]);
        result.push_back(digits[byte & 0x0fU]);
      } else {
        result.push_back(character);
      }
    }
  }
  result.push_back('"');
  return result;
}

auto canonical_workspace_read_arguments(const workspace_read_arguments& arguments, const workspace_read_tool_limits& limits)
    -> std::expected<std::string, error> {
  if (arguments.normalized_path_.empty() || arguments.normalized_path_.size() > limits.maximum_path_bytes_ ||
      !valid_utf8(arguments.normalized_path_) || arguments.normalized_path_.contains('\0'))
    return std::unexpected(error(error_code::invalid_data, "normalized workspace-read path is invalid or out of bounds"));
  if (arguments.normalized_path_.starts_with('/') || arguments.normalized_path_.ends_with('/') ||
      arguments.normalized_path_.contains("//"))
    return std::unexpected(error(error_code::invalid_data, "workspace-read path is absolute or not normalized"));
  for (auto remaining = std::string_view(arguments.normalized_path_); !remaining.empty();) {
    const auto separator = remaining.find('/');
    const auto component = remaining.substr(0, separator);
    if (component == "." || component == "..")
      return std::unexpected(error(error_code::invalid_data, "workspace-read path contains traversal or dot components"));
    if (separator == std::string_view::npos)
      break;
    remaining.remove_prefix(separator + 1U);
  }
  if (arguments.length_ && *arguments.length_ > limits.maximum_read_bytes_)
    return std::unexpected(error(error_code::invalid_data, "workspace-read length exceeds the frozen snapshot limit"));
  if (arguments.length_ && arguments.offset_ > std::numeric_limits<std::uint64_t>::max() - *arguments.length_)
    return std::unexpected(error(error_code::invalid_data, "workspace-read byte range overflows"));
  if (arguments.length_)
    return std::format("{{\"length\":{},\"offset\":{},\"path\":{}}}", *arguments.length_, arguments.offset_,
                       tool_json_string(arguments.normalized_path_));
  return std::format("{{\"offset\":{},\"path\":{}}}", arguments.offset_, tool_json_string(arguments.normalized_path_));
}

auto valid_bounded_json(sqlite3* connection, std::string_view value, std::size_t maximum_bytes, std::string_view field)
    -> std::expected<void, error> {
  if (value.empty() || value.size() > maximum_bytes || !valid_utf8(value))
    return std::unexpected(error(error_code::invalid_data, std::format("{} is invalid or out of bounds", field)));
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT json_valid(?1)"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, value, "bind JSON validation input"); !bound)
    return bound;
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "validate JSON input"));
  if (sqlite3_column_int(query.get(), 0) == 0)
    return std::unexpected(error(error_code::invalid_data, std::format("{} is not valid JSON", field)));
  return {};
}

auto read_tool_call_row(sqlite3_stmt* row) -> std::expected<tool_call, error> {
  std::array<std::expected<std::string, error>, 15> required{
      required_text(row, 0, "tool_calls.id"),
      required_text(row, 1, "tool_calls.session_id"),
      required_text(row, 2, "tool_calls.model_attempt_id"),
      required_text(row, 3, "tool_calls.call_key"),
      required_text(row, 4, "tool_calls.tool_definition_id"),
      required_text(row, 5, "tool_calls.tool_snapshot_id"),
      required_text(row, 6, "tool_calls.tool_name"),
      required_text(row, 7, "tool_calls.workspace_id"),
      required_text(row, 9, "tool_calls.workspace_grant_id"),
      required_text(row, 11, "tool_calls.effect_class"),
      required_text(row, 12, "tool_calls.capability"),
      required_text(row, 13, "tool_calls.status"),
      required_text(row, 14, "tool_calls.arguments_json"),
      required_text(row, 15, "tool_calls.arguments_sha256"),
      required_text(row, 24, "tool_calls.retention_status"),
  };
  if (std::ranges::any_of(required, [](const auto& value) { return !value.has_value(); }))
    return std::unexpected(error(error_code::sqlite, "tool call row is malformed"));
  auto authorization  = required_text(row, 22, "tool_calls.authorization_json");
  auto reconciliation = required_text(row, 23, "tool_calls.reconciliation_policy_json");
  auto status         = parse_tool_call_status(*required[11]);
  auto retention      = parse_tool_call_retention(*required[14]);
  if (!authorization || !reconciliation || !status || !retention || *required[9] != "idempotent_read")
    return std::unexpected(error(error_code::sqlite, "tool call row contains invalid lineage or state"));
  return tool_call{
      .id_                         = std::move(*required[0]),
      .session_id_                 = std::move(*required[1]),
      .model_attempt_id_           = std::move(*required[2]),
      .call_key_                   = std::move(*required[3]),
      .tool_definition_id_         = std::move(*required[4]),
      .tool_snapshot_id_           = std::move(*required[5]),
      .tool_name_                  = std::move(*required[6]),
      .workspace_id_               = std::move(*required[7]),
      .workspace_revision_         = static_cast<std::uint64_t>(sqlite3_column_int64(row, 8)),
      .workspace_grant_id_         = std::move(*required[8]),
      .grant_revision_             = static_cast<std::uint64_t>(sqlite3_column_int64(row, 10)),
      .effect_class_               = tool_effect_class::idempotent_read,
      .capability_                 = std::move(*required[10]),
      .status_                     = *status,
      .arguments_json_             = std::move(*required[12]),
      .arguments_sha256_           = std::move(*required[13]),
      .generation_                 = static_cast<std::uint64_t>(sqlite3_column_int64(row, 16)),
      .provider_call_id_           = optional_text(row, 17),
      .dispatch_evidence_json_     = optional_text(row, 18),
      .result_json_                = optional_text(row, 19),
      .result_sha256_              = optional_text(row, 20),
      .error_json_                 = optional_text(row, 21),
      .authorization_json_         = std::move(*authorization),
      .reconciliation_policy_json_ = std::move(*reconciliation),
      .retention_                  = *retention,
      .audit_hold_                 = sqlite3_column_int(row, 25) != 0,
      .started_at_                 = from_milliseconds(sqlite3_column_int64(row, 26)),
      .completed_at_               = column_timestamp(row, 27),
      .record_version_             = static_cast<std::size_t>(sqlite3_column_int64(row, 28)),
      .turn_id_                    = optional_text(row, 29),
      .input_checkpoint_id_        = optional_text(row, 30),
      .batch_ordinal_              = sqlite3_column_type(row, 31) == SQLITE_NULL
                                         ? std::nullopt
                                         : std::optional{static_cast<std::size_t>(sqlite3_column_int64(row, 31))},
      .batch_position_             = sqlite3_column_type(row, 32) == SQLITE_NULL
                                         ? std::nullopt
                                         : std::optional{static_cast<std::size_t>(sqlite3_column_int64(row, 32))},
  };
}

auto read_tool_call(sqlite3* connection, std::string_view predicate, std::string_view first,
                    std::optional<std::string_view> second = std::nullopt) -> std::expected<std::optional<tool_call>, error> {
  statement  query;
  const auto sql = std::format("SELECT {} FROM tool_calls WHERE {}", tool_call_columns, predicate);
  if (auto prepared = query.prepare(connection, sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, first, "bind tool call lookup"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (second) {
    if (auto bound = bind_text(connection, query.get(), 2, *second, "bind tool call secondary lookup"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<tool_call>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read tool call"));
  auto result = read_tool_call_row(query.get());
  if (!result)
    return std::unexpected(std::move(result.error()));
  return std::optional<tool_call>{std::move(*result)};
}

auto read_tool_call_attempt_row(sqlite3_stmt* row) -> std::expected<tool_call_attempt, error> {
  auto id       = required_text(row, 0, "tool_call_attempts.id");
  auto call_id  = required_text(row, 1, "tool_call_attempts.tool_call_id");
  auto state    = required_text(row, 4, "tool_call_attempts.dispatch_state");
  auto evidence = required_text(row, 6, "tool_call_attempts.evidence_json");
  if (!id || !call_id || !state || !evidence)
    return std::unexpected(error(error_code::sqlite, "tool call attempt row is malformed"));
  auto parsed_state = parse_tool_call_attempt_state(*state);
  if (!parsed_state)
    return std::unexpected(std::move(parsed_state.error()));
  std::optional<tool_call_attempt_outcome> outcome;
  if (auto value = optional_text(row, 7)) {
    auto parsed = parse_tool_call_attempt_outcome(*value);
    if (!parsed)
      return std::unexpected(std::move(parsed.error()));
    outcome = *parsed;
  }
  return tool_call_attempt{
      .id_                  = std::move(*id),
      .tool_call_id_        = std::move(*call_id),
      .ordinal_             = static_cast<std::size_t>(sqlite3_column_int64(row, 2)),
      .captured_generation_ = static_cast<std::uint64_t>(sqlite3_column_int64(row, 3)),
      .state_               = *parsed_state,
      .worker_id_           = optional_text(row, 5),
      .evidence_json_       = std::move(*evidence),
      .outcome_             = outcome,
      .error_class_         = optional_text(row, 8),
      .started_at_          = from_milliseconds(sqlite3_column_int64(row, 9)),
      .completed_at_        = column_timestamp(row, 10),
  };
}

auto read_tool_call_attempt(sqlite3* connection, std::string_view id) -> std::expected<std::optional<tool_call_attempt>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, tool_call_id, ordinal, captured_generation, dispatch_state, worker_id,
       evidence_json, outcome, error_class, started_at, completed_at
FROM tool_call_attempts WHERE id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind tool call attempt lookup"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<tool_call_attempt>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read tool call attempt"));
  auto result = read_tool_call_attempt_row(query.get());
  if (!result)
    return std::unexpected(std::move(result.error()));
  return std::optional<tool_call_attempt>{std::move(*result)};
}

auto tool_call_limits(sqlite3* connection, std::string_view id) -> std::expected<workspace_read_tool_limits, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT snapshots.limits_json
FROM tool_calls AS calls
JOIN agent_tool_snapshots AS snapshots ON snapshots.id = calls.tool_snapshot_id
WHERE calls.id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind tool-call limit lookup"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::not_found, "tool call does not have frozen limits"));
  auto limits_json = required_text(query.get(), 0, "agent_tool_snapshots.limits_json");
  if (!limits_json)
    return std::unexpected(std::move(limits_json.error()));
  return parse_tool_limits(*limits_json);
}

auto require_updated_tool_call(sqlite3* connection, std::string_view id, std::string_view operation)
    -> std::expected<tool_call, error> {
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, std::format("{} rejected stale or illegal tool call state", operation)));
  auto result = read_tool_call(connection, "id = ?1", id);
  if (!result || !*result)
    return std::unexpected(result ? error(error_code::not_found, "updated tool call is missing") : std::move(result.error()));
  return std::move(**result);
}

} // namespace

tool_call_repository::tool_call_repository(database& target) noexcept : _database(&target) {
}

auto tool_call_repository::get(std::string_view id) const -> std::expected<std::optional<tool_call>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read a tool call from a closed database"));
  return read_tool_call(_database->_impl->connection, "id = ?1", id);
}

auto tool_call_repository::for_session(std::string_view session_id) const -> std::expected<std::vector<tool_call>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot list tool calls from a closed database"));
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, std::format(R"sql(
SELECT {} FROM tool_calls WHERE session_id = ?1 ORDER BY started_at, id
)sql",
                                                            tool_call_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, session_id, "bind tool call session"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<tool_call> result;
  int                    step{};
  while ((step = sqlite3_step(query.get())) == SQLITE_ROW) {
    auto row = read_tool_call_row(query.get());
    if (!row)
      return std::unexpected(std::move(row.error()));
    result.push_back(std::move(*row));
  }
  if (step != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "list tool calls for agent session"));
  return result;
}

auto tool_call_repository::admit(const new_tool_call& request) -> std::expected<tool_call, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot admit a tool call into a closed database"));
  if (!is_canonical_uuid_v7(request.id_) || !is_canonical_uuid_v7(request.session_id_) ||
      !is_canonical_uuid_v7(request.model_attempt_id_) || !is_canonical_uuid_v7(request.tool_snapshot_id_) ||
      request.call_key_.empty() || request.call_key_.size() > 512U ||
      (request.provider_call_id_ && (request.provider_call_id_->empty() || request.provider_call_id_->size() > 512U)) ||
      (request.turn_id_.has_value() != request.input_checkpoint_id_.has_value()) ||
      (request.turn_id_.has_value() != request.batch_ordinal_.has_value()) ||
      (request.turn_id_.has_value() != request.batch_position_.has_value()) ||
      (request.turn_id_ && (!is_canonical_uuid_v7(*request.turn_id_) || !is_canonical_uuid_v7(*request.input_checkpoint_id_) ||
                            *request.batch_ordinal_ == 0U || *request.batch_position_ == 0U)))
    return std::unexpected(error(error_code::invalid_data, "tool call identity or provider provenance is invalid"));
  auto* connection = _database->_impl->connection;
  if (auto valid = valid_bounded_json(connection, request.authorization_json_, 16384U, "tool authorization"); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = valid_bounded_json(connection, request.reconciliation_policy_json_, 16384U, "tool reconciliation policy");
      !valid)
    return std::unexpected(std::move(valid.error()));

  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin tool call admission"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement lineage;
  if (auto prepared = lineage.prepare(connection, R"sql(
SELECT entries.tool_definition_id, definitions.name, definitions.effect_class, definitions.capability,
       snapshots.workspace_id, snapshots.workspace_revision, snapshots.workspace_grant_id, snapshots.grant_revision,
       snapshots.limits_json
FROM agent_tool_snapshots AS snapshots
JOIN agent_tool_snapshot_entries AS entries ON entries.snapshot_id = snapshots.id AND entries.ordinal = 1
JOIN tool_definitions AS definitions ON definitions.id = entries.tool_definition_id
JOIN model_attempts ON model_attempts.id = ?3 AND model_attempts.session_id = snapshots.session_id
JOIN workspaces ON workspaces.id = snapshots.workspace_id AND workspaces.revision = snapshots.workspace_revision
JOIN workspace_grants ON workspace_grants.id = snapshots.workspace_grant_id
WHERE snapshots.id = ?1 AND snapshots.session_id = ?2
  AND workspaces.status = 'active'
  AND workspace_grants.workspace_id = snapshots.workspace_id
  AND workspace_grants.revision = snapshots.grant_revision
  AND workspace_grants.status = 'active'
  AND workspace_grants.scopes_json = '["filesystem.workspace.read"]'
  AND definitions.capability = 'filesystem.workspace.read'
  AND (workspace_grants.expires_at IS NULL OR workspace_grants.expires_at > ?4)
  AND NOT EXISTS (
    SELECT 1 FROM agent_tool_snapshot_entries AS extra
    WHERE extra.snapshot_id = snapshots.id AND extra.ordinal <> 1
  )
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] :
       std::array{std::pair{1, std::string_view(request.tool_snapshot_id_)}, std::pair{2, std::string_view(request.session_id_)},
                  std::pair{3, std::string_view(request.model_attempt_id_)}}) {
    if (auto bound = bind_text(connection, lineage.get(), index, value, "bind tool call lineage"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(lineage.get(), 4, to_milliseconds(request.started_at_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind tool call authorization time"));
  if (sqlite3_step(lineage.get()) != SQLITE_ROW)
    return std::unexpected(
        error(error_code::invalid_data, "tool call agent, model, snapshot, workspace, or grant lineage is invalid"));
  auto definition_id = required_text(lineage.get(), 0, "tool lineage definition");
  auto tool_name     = required_text(lineage.get(), 1, "tool lineage name");
  auto effect        = required_text(lineage.get(), 2, "tool lineage effect");
  auto capability    = required_text(lineage.get(), 3, "tool lineage capability");
  auto workspace_id  = required_text(lineage.get(), 4, "tool lineage workspace");
  auto grant_id      = required_text(lineage.get(), 6, "tool lineage grant");
  auto limits_json   = required_text(lineage.get(), 8, "tool lineage limits");
  if (!definition_id || !tool_name || !effect || !capability || !workspace_id || !grant_id || !limits_json ||
      *tool_name != workspace_read_file_tool_name || *effect != "idempotent_read" ||
      *capability != workspace_read_file_capability)
    return std::unexpected(error(error_code::invalid_data, "tool call snapshot does not expose the compiled read tool"));
  auto limits = parse_tool_limits(*limits_json);
  if (!limits)
    return std::unexpected(std::move(limits.error()));
  auto arguments = canonical_workspace_read_arguments(request.arguments_, *limits);
  if (!arguments)
    return std::unexpected(std::move(arguments.error()));
  const auto arguments_digest = crypto::sha256_hex(*arguments);

  auto existing = read_tool_call(connection, "session_id = ?1 AND call_key = ?2", request.session_id_, request.call_key_);
  if (!existing)
    return std::unexpected(std::move(existing.error()));
  if (*existing) {
    const auto& value = **existing;
    if (value.model_attempt_id_ != request.model_attempt_id_ || value.tool_snapshot_id_ != request.tool_snapshot_id_ ||
        value.arguments_json_ != *arguments || value.arguments_sha256_ != arguments_digest ||
        value.provider_call_id_ != request.provider_call_id_ || value.authorization_json_ != request.authorization_json_ ||
        value.reconciliation_policy_json_ != request.reconciliation_policy_json_ || value.turn_id_ != request.turn_id_ ||
        value.input_checkpoint_id_ != request.input_checkpoint_id_ || value.batch_ordinal_ != request.batch_ordinal_ ||
        value.batch_position_ != request.batch_position_)
      return std::unexpected(error(error_code::conflict, "tool call replay disagrees with durable logical identity"));
    if (auto committed = transaction.commit("commit exact tool call replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return value;
  }

  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO tool_calls (
  id, session_id, model_attempt_id, call_key, tool_definition_id, tool_snapshot_id, tool_name,
  workspace_id, workspace_revision, workspace_grant_id, grant_revision, effect_class, capability,
  status, arguments_json, arguments_sha256, generation, provider_call_id, authorization_json,
  reconciliation_policy_json, started_at, record_version, turn_id, input_checkpoint_id, batch_ordinal, batch_position
) VALUES (
  ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13,
  'tool_call_accepted', ?14, ?15, 1, ?16, ?17, ?18, ?19, ?20, ?21, ?22, ?23, ?24
)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array text_values{
      std::pair{1, std::string_view(request.id_)},
      std::pair{2, std::string_view(request.session_id_)},
      std::pair{3, std::string_view(request.model_attempt_id_)},
      std::pair{4, std::string_view(request.call_key_)},
      std::pair{5, std::string_view(*definition_id)},
      std::pair{6, std::string_view(request.tool_snapshot_id_)},
      std::pair{7, std::string_view(*tool_name)},
      std::pair{8, std::string_view(*workspace_id)},
      std::pair{10, std::string_view(*grant_id)},
      std::pair{12, std::string_view(*effect)},
      std::pair{13, std::string_view(*capability)},
      std::pair{14, std::string_view(*arguments)},
      std::pair{15, std::string_view(arguments_digest)},
      std::pair{17, std::string_view(request.authorization_json_)},
      std::pair{18, std::string_view(request.reconciliation_policy_json_)},
  };
  for (const auto& [index, value] : text_values) {
    if (auto bound = bind_text(connection, insert.get(), index, value, "bind admitted tool call"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, insert.get(), 16, request.provider_call_id_, "bind provider tool call id");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, insert.get(), 21, request.turn_id_, "bind generalized tool turn"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound =
          bind_optional_text(connection, insert.get(), 22, request.input_checkpoint_id_, "bind generalized tool checkpoint");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert.get(), 9, sqlite3_column_int64(lineage.get(), 5)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 11, sqlite3_column_int64(lineage.get(), 7)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 19, to_milliseconds(request.started_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 20, request.turn_id_ ? 2 : 1) != SQLITE_OK ||
      (request.batch_ordinal_ ? sqlite3_bind_int64(insert.get(), 23, static_cast<sqlite3_int64>(*request.batch_ordinal_))
                              : sqlite3_bind_null(insert.get(), 23)) != SQLITE_OK ||
      (request.batch_position_ ? sqlite3_bind_int64(insert.get(), 24, static_cast<sqlite3_int64>(*request.batch_position_))
                               : sqlite3_bind_null(insert.get(), 24)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert admitted tool call"));
  auto created = read_tool_call(connection, "id = ?1", request.id_);
  if (!created || !*created)
    return std::unexpected(created ? error(error_code::sqlite, "inserted tool call is missing") : std::move(created.error()));
  auto result = std::move(**created);
  if (auto committed = transaction.commit("commit tool call admission"); !committed)
    return std::unexpected(std::move(committed.error()));
  return result;
}

auto tool_call_repository::admit_batch(std::span<const new_tool_call> requests) -> std::expected<std::vector<tool_call>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot admit a tool batch into a closed database"));
  if (requests.empty())
    return std::unexpected(error(error_code::invalid_data, "generalized tool batch must be non-empty"));
  const auto& first = requests.front();
  if (!first.turn_id_ || !first.input_checkpoint_id_ || !first.batch_ordinal_ || *first.batch_ordinal_ == 0U)
    return std::unexpected(error(error_code::invalid_data, "generalized tool batch lineage is incomplete"));
  std::unordered_set<std::string_view> call_keys;
  for (std::size_t index = 0; index < requests.size(); ++index) {
    const auto& request = requests[index];
    if (!is_canonical_uuid_v7(request.id_) || !is_canonical_uuid_v7(request.session_id_) ||
        !is_canonical_uuid_v7(request.model_attempt_id_) || !is_canonical_uuid_v7(request.tool_snapshot_id_) ||
        request.call_key_.empty() || request.call_key_.size() > 512U ||
        (request.provider_call_id_ && (request.provider_call_id_->empty() || request.provider_call_id_->size() > 512U)) ||
        request.turn_id_ != first.turn_id_ || request.input_checkpoint_id_ != first.input_checkpoint_id_ ||
        request.batch_ordinal_ != first.batch_ordinal_ || request.batch_position_ != index + 1U ||
        !call_keys.emplace(request.call_key_).second)
      return std::unexpected(error(error_code::invalid_data, "generalized tool batch identity, order, or lineage is invalid"));
  }

  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin generalized tool batch admission"); !begun)
    return std::unexpected(std::move(begun.error()));
  std::vector<tool_call> result;
  result.reserve(requests.size());
  for (const auto& request : requests) {
    if (auto valid = valid_bounded_json(connection, request.authorization_json_, 16384U, "tool authorization"); !valid)
      return std::unexpected(std::move(valid.error()));
    if (auto valid = valid_bounded_json(connection, request.reconciliation_policy_json_, 16384U, "tool reconciliation policy");
        !valid)
      return std::unexpected(std::move(valid.error()));
    statement lineage;
    if (auto prepared = lineage.prepare(connection, R"sql(
SELECT entries.tool_definition_id, definitions.name, definitions.effect_class, definitions.capability,
       snapshots.workspace_id, snapshots.workspace_revision, snapshots.workspace_grant_id, snapshots.grant_revision,
       snapshots.limits_json
FROM agent_tool_snapshots AS snapshots
JOIN agent_tool_snapshot_entries AS entries ON entries.snapshot_id = snapshots.id AND entries.ordinal = 1
JOIN tool_definitions AS definitions ON definitions.id = entries.tool_definition_id
JOIN model_attempts ON model_attempts.id = ?3 AND model_attempts.session_id = snapshots.session_id
JOIN agent_turns ON agent_turns.id = ?5 AND agent_turns.session_id = snapshots.session_id
  AND agent_turns.status = 'tool_calls_pending'
JOIN agent_turn_checkpoints ON agent_turn_checkpoints.id = ?6 AND agent_turn_checkpoints.turn_id = agent_turns.id
JOIN workflow_runs ON workflow_runs.id = agent_turns.run_id
  AND workflow_runs.control_generation = agent_turns.run_control_generation
  AND workflow_runs.cancellation_generation = agent_turns.cancellation_generation
JOIN workspaces ON workspaces.id = snapshots.workspace_id AND workspaces.revision = snapshots.workspace_revision
JOIN workspace_grants ON workspace_grants.id = snapshots.workspace_grant_id
WHERE snapshots.id = ?1 AND snapshots.session_id = ?2
  AND model_attempts.turn_id = agent_turns.id AND model_attempts.input_checkpoint_id = agent_turn_checkpoints.id
  AND model_attempts.record_version = 2
  AND workspaces.status = 'active'
  AND workspace_grants.workspace_id = snapshots.workspace_id
  AND workspace_grants.revision = snapshots.grant_revision
  AND workspace_grants.status = 'active'
  AND workspace_grants.scopes_json = '["filesystem.workspace.read"]'
  AND definitions.capability = 'filesystem.workspace.read'
  AND (workspace_grants.expires_at IS NULL OR workspace_grants.expires_at > ?4)
  AND NOT EXISTS (
    SELECT 1 FROM agent_tool_snapshot_entries AS extra
    WHERE extra.snapshot_id = snapshots.id AND extra.ordinal <> 1
  )
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    const std::array values{
        std::pair{1, std::string_view(request.tool_snapshot_id_)},     std::pair{2, std::string_view(request.session_id_)},
        std::pair{3, std::string_view(request.model_attempt_id_)},     std::pair{5, std::string_view(*request.turn_id_)},
        std::pair{6, std::string_view(*request.input_checkpoint_id_)},
    };
    for (const auto& [index, value] : values) {
      if (auto bound = bind_text(connection, lineage.get(), index, value, "bind generalized tool batch lineage"); !bound)
        return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(lineage.get(), 4, to_milliseconds(request.started_at_)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind generalized tool authorization time"));
    if (sqlite3_step(lineage.get()) != SQLITE_ROW)
      return std::unexpected(
          error(error_code::invalid_state, "generalized tool batch authority or live turn fence no longer matches"));
    auto definition_id = required_text(lineage.get(), 0, "tool lineage definition");
    auto tool_name     = required_text(lineage.get(), 1, "tool lineage name");
    auto effect        = required_text(lineage.get(), 2, "tool lineage effect");
    auto capability    = required_text(lineage.get(), 3, "tool lineage capability");
    auto workspace_id  = required_text(lineage.get(), 4, "tool lineage workspace");
    auto grant_id      = required_text(lineage.get(), 6, "tool lineage grant");
    auto limits_json   = required_text(lineage.get(), 8, "tool lineage limits");
    if (!definition_id || !tool_name || !effect || !capability || !workspace_id || !grant_id || !limits_json ||
        *tool_name != workspace_read_file_tool_name || *effect != "idempotent_read" ||
        *capability != workspace_read_file_capability)
      return std::unexpected(error(error_code::invalid_data, "generalized tool batch definition is not frozen authority"));
    auto limits = parse_tool_limits(*limits_json);
    if (!limits || requests.size() > limits->maximum_sequential_calls_per_turn_)
      return std::unexpected(error(error_code::invalid_data, "generalized tool batch exceeds its frozen ceiling"));
    auto arguments = canonical_workspace_read_arguments(request.arguments_, *limits);
    if (!arguments)
      return std::unexpected(std::move(arguments.error()));
    const auto arguments_digest = crypto::sha256_hex(*arguments);

    auto existing = read_tool_call(connection, "session_id = ?1 AND call_key = ?2", request.session_id_, request.call_key_);
    if (!existing)
      return std::unexpected(std::move(existing.error()));
    if (*existing) {
      const auto& value        = **existing;
      const auto  exact_effect = value.tool_snapshot_id_ == request.tool_snapshot_id_ && value.arguments_json_ == *arguments &&
                                 value.arguments_sha256_ == arguments_digest &&
                                 value.provider_call_id_ == request.provider_call_id_ &&
                                 value.reconciliation_policy_json_ == request.reconciliation_policy_json_;
      const auto  exact_admission =
          value.model_attempt_id_ == request.model_attempt_id_ && value.authorization_json_ == request.authorization_json_ &&
          value.turn_id_ == request.turn_id_ && value.input_checkpoint_id_ == request.input_checkpoint_id_ &&
          value.batch_ordinal_ == request.batch_ordinal_ && value.batch_position_ == request.batch_position_;
      const auto terminal = value.status_ == tool_call_status::succeeded || value.status_ == tool_call_status::failed;
      if (!exact_effect || (!terminal && !exact_admission))
        return std::unexpected(error(error_code::conflict, "generalized tool batch replay disagrees with durable identity"));
      result.push_back(value);
      continue;
    }

    statement insert;
    if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO tool_calls (
  id, session_id, model_attempt_id, call_key, tool_definition_id, tool_snapshot_id, tool_name,
  workspace_id, workspace_revision, workspace_grant_id, grant_revision, effect_class, capability,
  status, arguments_json, arguments_sha256, generation, provider_call_id, authorization_json,
  reconciliation_policy_json, started_at, record_version, turn_id, input_checkpoint_id, batch_ordinal, batch_position
) VALUES (
  ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13,
  'tool_call_accepted', ?14, ?15, 1, ?16, ?17, ?18, ?19, 2, ?20, ?21, ?22, ?23
)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    const std::array text_values{
        std::pair{1, std::string_view(request.id_)},
        std::pair{2, std::string_view(request.session_id_)},
        std::pair{3, std::string_view(request.model_attempt_id_)},
        std::pair{4, std::string_view(request.call_key_)},
        std::pair{5, std::string_view(*definition_id)},
        std::pair{6, std::string_view(request.tool_snapshot_id_)},
        std::pair{7, std::string_view(*tool_name)},
        std::pair{8, std::string_view(*workspace_id)},
        std::pair{10, std::string_view(*grant_id)},
        std::pair{12, std::string_view(*effect)},
        std::pair{13, std::string_view(*capability)},
        std::pair{14, std::string_view(*arguments)},
        std::pair{15, std::string_view(arguments_digest)},
        std::pair{17, std::string_view(request.authorization_json_)},
        std::pair{18, std::string_view(request.reconciliation_policy_json_)},
        std::pair{20, std::string_view(*request.turn_id_)},
        std::pair{21, std::string_view(*request.input_checkpoint_id_)},
    };
    for (const auto& [index, value] : text_values) {
      if (auto bound = bind_text(connection, insert.get(), index, value, "bind admitted generalized tool call"); !bound)
        return std::unexpected(std::move(bound.error()));
    }
    if (auto bound = bind_optional_text(connection, insert.get(), 16, request.provider_call_id_, "bind provider tool call id");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(insert.get(), 9, sqlite3_column_int64(lineage.get(), 5)) != SQLITE_OK ||
        sqlite3_bind_int64(insert.get(), 11, sqlite3_column_int64(lineage.get(), 7)) != SQLITE_OK ||
        sqlite3_bind_int64(insert.get(), 19, to_milliseconds(request.started_at_)) != SQLITE_OK ||
        sqlite3_bind_int64(insert.get(), 22, static_cast<sqlite3_int64>(*request.batch_ordinal_)) != SQLITE_OK ||
        sqlite3_bind_int64(insert.get(), 23, static_cast<sqlite3_int64>(*request.batch_position_)) != SQLITE_OK ||
        sqlite3_step(insert.get()) != SQLITE_DONE)
      return std::unexpected(constraint_error(connection, "insert admitted generalized tool batch call"));
    auto created = read_tool_call(connection, "id = ?1", request.id_);
    if (!created || !*created)
      return std::unexpected(created ? error(error_code::sqlite, "inserted generalized tool call is missing")
                                     : std::move(created.error()));
    result.push_back(std::move(**created));
  }
  if (auto committed = transaction.commit("commit generalized tool batch admission"); !committed)
    return std::unexpected(std::move(committed.error()));
  return result;
}

auto tool_call_repository::mark_pending(std::string_view id, std::uint64_t expected_generation)
    -> std::expected<tool_call, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot advance a tool call in a closed database"));
  auto*     connection = _database->_impl->connection;
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE tool_calls SET status = 'tool_pending'
WHERE id = ?1 AND status = 'tool_call_accepted' AND generation = ?2
  AND (record_version = 1 OR EXISTS (
    SELECT 1 FROM agent_turns
    JOIN workflow_runs ON workflow_runs.id = agent_turns.run_id
    WHERE agent_turns.id = tool_calls.turn_id AND agent_turns.status = 'tool_calls_pending'
      AND workflow_runs.control_generation = agent_turns.run_control_generation
      AND workflow_runs.cancellation_generation = agent_turns.cancellation_generation
  ))
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update.get(), 1, id, "bind pending tool call identity"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 2, static_cast<sqlite3_int64>(expected_generation)) != SQLITE_OK ||
      sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(constraint_error(connection, "advance tool call to pending"));
  return require_updated_tool_call(connection, id, "advance to pending");
}

auto tool_call_repository::record_dispatch(const new_tool_call_attempt& request) -> std::expected<tool_call_attempt, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot dispatch a tool call in a closed database"));
  if (!is_canonical_uuid_v7(request.id_) || !is_canonical_uuid_v7(request.tool_call_id_) ||
      (request.worker_id_ && (request.worker_id_->empty() || request.worker_id_->size() > 512U)))
    return std::unexpected(error(error_code::invalid_data, "tool call attempt identity or worker is invalid"));
  auto* connection = _database->_impl->connection;
  if (auto valid = valid_bounded_json(connection, request.evidence_json_, 16384U, "tool attempt evidence"); !valid)
    return std::unexpected(std::move(valid.error()));
  if (auto valid = valid_bounded_json(connection, request.dispatch_evidence_json_, 16384U, "tool dispatch evidence"); !valid)
    return std::unexpected(std::move(valid.error()));
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin tool call dispatch"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement authority;
  if (auto prepared = authority.prepare(connection, R"sql(
SELECT 1
FROM tool_calls AS calls
JOIN agent_tool_snapshots AS snapshots
  ON snapshots.id = calls.tool_snapshot_id AND snapshots.session_id = calls.session_id
JOIN agent_sessions AS sessions ON sessions.id = calls.session_id
JOIN agent_context_snapshots AS contexts ON contexts.id = sessions.context_snapshot_id
JOIN console_sessions AS consoles ON consoles.id = contexts.console_session_id
JOIN workspaces ON workspaces.id = calls.workspace_id
JOIN workspace_grants AS grants
  ON grants.id = calls.workspace_grant_id AND grants.workspace_id = calls.workspace_id
WHERE calls.id = ?1 AND calls.status = 'tool_pending' AND calls.generation = ?2
  AND snapshots.workspace_id = calls.workspace_id
  AND snapshots.workspace_revision = calls.workspace_revision
  AND snapshots.workspace_grant_id = calls.workspace_grant_id
  AND snapshots.grant_revision = calls.grant_revision
  AND workspaces.revision = calls.workspace_revision AND workspaces.status = 'active'
  AND grants.revision = calls.grant_revision AND grants.status = 'active' AND grants.revoked_at IS NULL
  AND grants.principal = consoles.owner_principal
  AND grants.scopes_json = '["filesystem.workspace.read"]'
  AND calls.capability = 'filesystem.workspace.read'
  AND (grants.expires_at IS NULL OR grants.expires_at > ?3)
  AND (calls.record_version = 1 OR EXISTS (
    SELECT 1 FROM agent_turns
    JOIN workflow_runs ON workflow_runs.id = agent_turns.run_id
    WHERE agent_turns.id = calls.turn_id AND agent_turns.status = 'tool_calls_pending'
      AND workflow_runs.control_generation = agent_turns.run_control_generation
      AND workflow_runs.cancellation_generation = agent_turns.cancellation_generation
  ))
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, authority.get(), 1, request.tool_call_id_, "bind dispatch authority call"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(authority.get(), 2, static_cast<sqlite3_int64>(request.expected_generation_)) != SQLITE_OK ||
      sqlite3_bind_int64(authority.get(), 3, to_milliseconds(request.started_at_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind dispatch authority fence"));
  const auto authority_step = sqlite3_step(authority.get());
  if (authority_step == SQLITE_DONE)
    return std::unexpected(error(error_code::invalid_state, "tool dispatch authority no longer matches its frozen snapshot"));
  if (authority_step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "revalidate frozen tool dispatch authority"));
  statement ordinal;
  if (auto prepared =
          ordinal.prepare(connection, "SELECT coalesce(max(ordinal), 0) + 1 FROM tool_call_attempts WHERE tool_call_id = ?1");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, ordinal.get(), 1, request.tool_call_id_, "bind tool attempt ordinal lookup"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(ordinal.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read next tool attempt ordinal"));
  const auto next = sqlite3_column_int64(ordinal.get(), 0);
  statement  insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO tool_call_attempts (
  id, tool_call_id, ordinal, captured_generation, dispatch_state, worker_id, evidence_json, started_at
) VALUES (?1, ?2, ?3, ?4, 'dispatched', ?5, ?6, ?7)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, insert.get(), 1, request.id_, "bind tool attempt identity"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, insert.get(), 2, request.tool_call_id_, "bind tool attempt call"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, insert.get(), 5, request.worker_id_, "bind tool attempt worker"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, insert.get(), 6, request.evidence_json_, "bind tool attempt evidence"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert.get(), 3, next) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 4, static_cast<sqlite3_int64>(request.expected_generation_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 7, to_milliseconds(request.started_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert dispatched tool attempt"));
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE tool_calls SET status = 'tool_dispatched', dispatch_evidence_json = ?1
WHERE id = ?2 AND status = 'tool_pending' AND generation = ?3
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update.get(), 1, request.dispatch_evidence_json_, "bind tool dispatch evidence"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, update.get(), 2, request.tool_call_id_, "bind dispatched tool call"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 3, static_cast<sqlite3_int64>(request.expected_generation_)) != SQLITE_OK ||
      sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "tool dispatch rejected stale or illegal call state"));
  auto created = read_tool_call_attempt(connection, request.id_);
  if (!created || !*created)
    return std::unexpected(created ? error(error_code::sqlite, "inserted tool attempt is missing") : std::move(created.error()));
  auto result = std::move(**created);
  if (auto committed = transaction.commit("commit tool call dispatch"); !committed)
    return std::unexpected(std::move(committed.error()));
  return result;
}

auto tool_call_repository::fence_generation(std::string_view id, std::uint64_t expected_generation, timestamp fenced_at)
    -> std::expected<tool_call, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot fence a tool call in a closed database"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin tool call generation fence"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement attempts;
  if (auto prepared = attempts.prepare(connection, R"sql(
UPDATE tool_call_attempts
SET dispatch_state = 'ambiguous', outcome = 'ambiguous', error_class = 'generation_fenced', completed_at = ?1
WHERE tool_call_id = ?2 AND captured_generation = ?3
  AND dispatch_state = 'dispatched' AND completed_at IS NULL
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, attempts.get(), 2, id, "bind generation-fenced attempts"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(attempts.get(), 1, to_milliseconds(fenced_at)) != SQLITE_OK ||
      sqlite3_bind_int64(attempts.get(), 3, static_cast<sqlite3_int64>(expected_generation)) != SQLITE_OK ||
      sqlite3_step(attempts.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "classify generation-fenced attempts"));
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE tool_calls SET generation = generation + 1
WHERE id = ?1 AND generation = ?2 AND status NOT IN ('tool_succeeded', 'tool_failed')
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update.get(), 1, id, "bind fenced tool call"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 2, static_cast<sqlite3_int64>(expected_generation)) != SQLITE_OK ||
      sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "fence tool call generation"));
  auto result = require_updated_tool_call(connection, id, "generation fence");
  if (!result)
    return std::unexpected(std::move(result.error()));
  if (auto committed = transaction.commit("commit tool call generation fence"); !committed)
    return std::unexpected(std::move(committed.error()));
  return *result;
}

auto tool_call_repository::succeed(std::string_view id, std::string_view attempt_id, std::uint64_t expected_generation,
                                   std::string_view result_json, timestamp completed_at) -> std::expected<tool_call, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot complete a tool call in a closed database"));
  auto* connection = _database->_impl->connection;
  auto  limits     = tool_call_limits(connection, id);
  if (!limits)
    return std::unexpected(std::move(limits.error()));
  if (auto valid = valid_bounded_json(connection, result_json, limits->maximum_result_bytes_, "tool result"); !valid)
    return std::unexpected(std::move(valid.error()));
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin successful tool result"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement attempt;
  if (auto prepared = attempt.prepare(connection, R"sql(
UPDATE tool_call_attempts
SET dispatch_state = 'completed', outcome = 'succeeded', completed_at = ?1
WHERE id = ?2 AND tool_call_id = ?3 AND captured_generation = ?4
  AND dispatch_state = 'dispatched' AND completed_at IS NULL
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, attempt.get(), 2, attempt_id, "bind successful tool attempt"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, attempt.get(), 3, id, "bind successful tool call"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(attempt.get(), 1, to_milliseconds(completed_at)) != SQLITE_OK ||
      sqlite3_bind_int64(attempt.get(), 4, static_cast<sqlite3_int64>(expected_generation)) != SQLITE_OK ||
      sqlite3_step(attempt.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "successful tool attempt is stale or terminal"));
  statement call;
  if (auto prepared = call.prepare(connection, R"sql(
UPDATE tool_calls
SET status = 'tool_succeeded', result_json = ?1, result_sha256 = ?2, completed_at = ?3
WHERE id = ?4 AND status = 'tool_dispatched' AND generation = ?5
  AND (record_version = 1 OR EXISTS (
    SELECT 1 FROM agent_turns
    JOIN workflow_runs ON workflow_runs.id = agent_turns.run_id
    WHERE agent_turns.id = tool_calls.turn_id AND agent_turns.status = 'tool_calls_pending'
      AND workflow_runs.control_generation = agent_turns.run_control_generation
      AND workflow_runs.cancellation_generation = agent_turns.cancellation_generation
  ))
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const auto digest = crypto::sha256_hex(result_json);
  if (auto bound = bind_text(connection, call.get(), 1, result_json, "bind canonical tool result"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, call.get(), 2, digest, "bind canonical tool result digest"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, call.get(), 4, id, "bind completed tool call"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(call.get(), 3, to_milliseconds(completed_at)) != SQLITE_OK ||
      sqlite3_bind_int64(call.get(), 5, static_cast<sqlite3_int64>(expected_generation)) != SQLITE_OK ||
      sqlite3_step(call.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(constraint_error(connection, "commit successful tool result"));
  auto result = require_updated_tool_call(connection, id, "successful completion");
  if (!result)
    return std::unexpected(std::move(result.error()));
  if (auto committed = transaction.commit("commit successful tool result"); !committed)
    return std::unexpected(std::move(committed.error()));
  return *result;
}

auto tool_call_repository::fail(std::string_view id, std::optional<std::string_view> attempt_id,
                                std::uint64_t expected_generation, std::string_view error_json, tool_call_attempt_outcome outcome,
                                std::optional<std::string_view> error_class, timestamp completed_at)
    -> std::expected<tool_call, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot fail a tool call in a closed database"));
  auto* connection = _database->_impl->connection;
  if (auto valid = valid_bounded_json(connection, error_json, 16384U, "tool failure"); !valid)
    return std::unexpected(std::move(valid.error()));
  if (outcome == tool_call_attempt_outcome::succeeded)
    return std::unexpected(error(error_code::invalid_data, "failed tool attempt cannot have a successful outcome"));
  if (error_class && (error_class->empty() || error_class->size() > 128U))
    return std::unexpected(error(error_code::invalid_data, "tool attempt error class is invalid"));
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin failed tool result"); !begun)
    return std::unexpected(std::move(begun.error()));
  if (attempt_id) {
    statement attempt;
    if (auto prepared = attempt.prepare(connection, R"sql(
UPDATE tool_call_attempts
SET dispatch_state = ?1, outcome = ?2, error_class = ?3, completed_at = ?4
WHERE id = ?5 AND tool_call_id = ?6 AND captured_generation = ?7
  AND dispatch_state = 'dispatched' AND completed_at IS NULL
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    const auto state =
        outcome == tool_call_attempt_outcome::ambiguous ? tool_call_attempt_state::ambiguous : tool_call_attempt_state::completed;
    if (auto bound = bind_text(connection, attempt.get(), 1, tool_call_attempt_state_name(state), "bind failed attempt state");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound =
            bind_text(connection, attempt.get(), 2, tool_call_attempt_outcome_name(outcome), "bind failed attempt outcome");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (error_class) {
      if (auto bound = bind_text(connection, attempt.get(), 3, *error_class, "bind tool attempt error class"); !bound)
        return std::unexpected(std::move(bound.error()));
    } else if (sqlite3_bind_null(attempt.get(), 3) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind empty tool attempt error class"));
    }
    if (auto bound = bind_text(connection, attempt.get(), 5, *attempt_id, "bind failed tool attempt"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, attempt.get(), 6, id, "bind failed tool call attempt"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(attempt.get(), 4, to_milliseconds(completed_at)) != SQLITE_OK ||
        sqlite3_bind_int64(attempt.get(), 7, static_cast<sqlite3_int64>(expected_generation)) != SQLITE_OK ||
        sqlite3_step(attempt.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
      return std::unexpected(error(error_code::conflict, "failed tool attempt is stale or terminal"));
  }
  statement call;
  if (auto prepared = call.prepare(connection, R"sql(
UPDATE tool_calls SET status = 'tool_failed', error_json = ?1, completed_at = ?2
WHERE id = ?3 AND generation = ?4 AND status NOT IN ('tool_succeeded', 'tool_failed')
  AND (record_version = 1 OR EXISTS (
    SELECT 1 FROM agent_turns
    JOIN workflow_runs ON workflow_runs.id = agent_turns.run_id
    WHERE agent_turns.id = tool_calls.turn_id AND agent_turns.status = 'tool_calls_pending'
      AND workflow_runs.control_generation = agent_turns.run_control_generation
      AND workflow_runs.cancellation_generation = agent_turns.cancellation_generation
  ))
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, call.get(), 1, error_json, "bind canonical tool failure"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, call.get(), 3, id, "bind failed tool call"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(call.get(), 2, to_milliseconds(completed_at)) != SQLITE_OK ||
      sqlite3_bind_int64(call.get(), 4, static_cast<sqlite3_int64>(expected_generation)) != SQLITE_OK ||
      sqlite3_step(call.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(constraint_error(connection, "commit failed tool result"));
  auto result = require_updated_tool_call(connection, id, "failed completion");
  if (!result)
    return std::unexpected(std::move(result.error()));
  if (auto committed = transaction.commit("commit failed tool result"); !committed)
    return std::unexpected(std::move(committed.error()));
  return *result;
}

auto tool_call_repository::attempts(std::string_view id) const -> std::expected<std::vector<tool_call_attempt>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot list tool attempts from a closed database"));
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, tool_call_id, ordinal, captured_generation, dispatch_state, worker_id,
       evidence_json, outcome, error_class, started_at, completed_at
FROM tool_call_attempts WHERE tool_call_id = ?1 ORDER BY ordinal
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind tool attempt list"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<tool_call_attempt> result;
  while (sqlite3_step(query.get()) == SQLITE_ROW) {
    auto row = read_tool_call_attempt_row(query.get());
    if (!row)
      return std::unexpected(std::move(row.error()));
    result.push_back(std::move(*row));
  }
  if (sqlite3_errcode(connection) != SQLITE_OK && sqlite3_errcode(connection) != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "list tool call attempts"));
  return result;
}

auto tool_call_repository::advance_retention(std::string_view id, tool_call_retention expected, tool_call_retention target)
    -> std::expected<tool_call, error> {
  const auto legal = (expected == tool_call_retention::retained && target == tool_call_retention::archive_eligible) ||
                     (expected == tool_call_retention::archive_eligible && target == tool_call_retention::archived);
  if (!legal)
    return std::unexpected(error(error_code::invalid_state, "illegal tool call retention transition"));
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot retain a tool call in a closed database"));
  auto*     connection = _database->_impl->connection;
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE tool_calls SET retention_status = ?1
WHERE id = ?2 AND retention_status = ?3 AND audit_hold = 0
  AND status IN ('tool_succeeded', 'tool_failed')
  AND EXISTS (
    SELECT 1
    FROM agent_sessions
    JOIN workflow_runs AS owning_run ON owning_run.id = agent_sessions.run_id
    JOIN workflow_runs AS root_run ON root_run.id = owning_run.root_run_id
    WHERE agent_sessions.id = tool_calls.session_id
      AND agent_sessions.status <> 'running'
      AND owning_run.status IN ('completed', 'failed', 'cancelled', 'nondeterministic')
      AND root_run.status IN ('completed', 'failed', 'cancelled', 'nondeterministic')
  )
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update.get(), 1, tool_call_retention_name(target), "bind target tool retention"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, update.get(), 2, id, "bind retained tool call"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, update.get(), 3, tool_call_retention_name(expected), "bind expected tool retention");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "advance tool call retention"));
  return require_updated_tool_call(connection, id, "retention transition");
}

auto tool_call_repository::set_audit_hold(std::string_view id, bool held) -> std::expected<tool_call, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot update tool retention in a closed database"));
  auto*     connection = _database->_impl->connection;
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE tool_calls SET audit_hold = ?1
WHERE id = ?2 AND status IN ('tool_succeeded', 'tool_failed') AND retention_status <> 'archived'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int(update.get(), 1, held ? 1 : 0) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind tool call audit hold"));
  if (auto bound = bind_text(connection, update.get(), 2, id, "bind audit-held tool call"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "set tool call audit hold"));
  return require_updated_tool_call(connection, id, "audit hold update");
}

namespace {

auto console_entry_kind_name(console_entry_kind value) noexcept -> std::string_view {
  switch (value) {
  case console_entry_kind::user_input:
    return "user_input";
  case console_entry_kind::assistant_output:
    return "assistant_output";
  case console_entry_kind::command_request:
    return "command_request";
  case console_entry_kind::command_result:
    return "command_result";
  case console_entry_kind::daemon_notice:
    return "daemon_notice";
  }
  std::unreachable();
}

auto console_turn_status_name(console_turn_status value) noexcept -> std::string_view {
  switch (value) {
  case console_turn_status::accepted:
    return "accepted";
  case console_turn_status::running:
    return "running";
  case console_turn_status::waiting:
    return "waiting";
  case console_turn_status::completed:
    return "completed";
  case console_turn_status::failed:
    return "failed";
  case console_turn_status::cancelled:
    return "cancelled";
  }
  std::unreachable();
}

auto console_relationship_name(console_run_relationship value) noexcept -> std::string_view {
  return value == console_run_relationship::chat_turn ? "chat_turn" : "workflow_command";
}

auto parse_console_session_status(std::string_view value) -> std::expected<console_session_status, error> {
  if (value == "open") {
    return console_session_status::open;
  }
  if (value == "closed") {
    return console_session_status::closed;
  }
  return std::unexpected(error(error_code::sqlite, std::format("unknown console session status {}", value)));
}

auto parse_console_entry_kind(std::string_view value) -> std::expected<console_entry_kind, error> {
  constexpr std::array values{
      std::pair{std::string_view{"user_input"}, console_entry_kind::user_input},
      std::pair{std::string_view{"assistant_output"}, console_entry_kind::assistant_output},
      std::pair{std::string_view{"command_request"}, console_entry_kind::command_request},
      std::pair{std::string_view{"command_result"}, console_entry_kind::command_result},
      std::pair{std::string_view{"daemon_notice"}, console_entry_kind::daemon_notice},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end()) {
    return std::unexpected(error(error_code::sqlite, std::format("unknown console entry kind {}", value)));
  }
  return found->second;
}

auto parse_console_turn_status(std::string_view value) -> std::expected<console_turn_status, error> {
  constexpr std::array values{
      std::pair{std::string_view{"accepted"}, console_turn_status::accepted},
      std::pair{std::string_view{"running"}, console_turn_status::running},
      std::pair{std::string_view{"waiting"}, console_turn_status::waiting},
      std::pair{std::string_view{"completed"}, console_turn_status::completed},
      std::pair{std::string_view{"failed"}, console_turn_status::failed},
      std::pair{std::string_view{"cancelled"}, console_turn_status::cancelled},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end()) {
    return std::unexpected(error(error_code::sqlite, std::format("unknown console turn status {}", value)));
  }
  return found->second;
}

auto read_console_session_row(sqlite3_stmt* row) -> std::expected<console_session, error> {
  auto id        = required_text(row, 0, "console_sessions.id");
  auto principal = required_text(row, 1, "console_sessions.owner_principal");
  auto status    = required_text(row, 3, "console_sessions.status");
  if (!id || !principal || !status) {
    return std::unexpected(error(error_code::sqlite, "console session row is malformed"));
  }
  auto parsed = parse_console_session_status(*status);
  if (!parsed) {
    return std::unexpected(std::move(parsed.error()));
  }
  return console_session{
      .id_                  = std::move(*id),
      .owner_principal_     = std::move(*principal),
      .title_               = optional_text(row, 2),
      .status_              = *parsed,
      .last_entry_sequence_ = static_cast<std::uint64_t>(sqlite3_column_int64(row, 4)),
      .created_at_          = from_milliseconds(sqlite3_column_int64(row, 5)),
      .updated_at_          = from_milliseconds(sqlite3_column_int64(row, 6)),
      .closed_at_           = column_timestamp(row, 7),
  };
}

auto read_console_entry_row(sqlite3_stmt* row) -> std::expected<console_entry, error> {
  auto id         = required_text(row, 0, "console_entries.id");
  auto session_id = required_text(row, 1, "console_entries.console_session_id");
  auto kind       = required_text(row, 3, "console_entries.kind");
  auto content    = required_text(row, 6, "console_entries.content_json");
  if (!id || !session_id || !kind || !content) {
    return std::unexpected(error(error_code::sqlite, "console entry row is malformed"));
  }
  auto parsed = parse_console_entry_kind(*kind);
  if (!parsed) {
    return std::unexpected(std::move(parsed.error()));
  }
  return console_entry{
      .id_                 = std::move(*id),
      .console_session_id_ = std::move(*session_id),
      .sequence_           = static_cast<std::uint64_t>(sqlite3_column_int64(row, 2)),
      .kind_               = *parsed,
      .rpc_request_id_ = sqlite3_column_type(row, 4) == SQLITE_NULL ? std::nullopt : std::optional{sqlite3_column_int64(row, 4)},
      .commit_key_     = optional_text(row, 5),
      .content_json_   = std::move(*content),
      .created_at_     = from_milliseconds(sqlite3_column_int64(row, 7)),
  };
}

auto read_console_turn_row(sqlite3_stmt* row) -> std::expected<console_turn, error> {
  auto id           = required_text(row, 0, "console_turns.id");
  auto session_id   = required_text(row, 1, "console_turns.console_session_id");
  auto input_id     = required_text(row, 2, "console_turns.input_entry_id");
  auto run_id       = required_text(row, 3, "console_turns.run_id");
  auto response_key = required_text(row, 6, "console_turns.response_commit_key");
  auto notice_key   = required_text(row, 7, "console_turns.terminal_notice_commit_key");
  auto status       = required_text(row, 8, "console_turns.status");
  if (!id || !session_id || !input_id || !run_id || !response_key || !notice_key || !status) {
    return std::unexpected(error(error_code::sqlite, "console turn row is malformed"));
  }
  auto parsed = parse_console_turn_status(*status);
  if (!parsed) {
    return std::unexpected(std::move(parsed.error()));
  }
  return console_turn{
      .id_                         = std::move(*id),
      .console_session_id_         = std::move(*session_id),
      .input_entry_id_             = std::move(*input_id),
      .run_id_                     = std::move(*run_id),
      .response_entry_id_          = optional_text(row, 4),
      .terminal_notice_entry_id_   = optional_text(row, 5),
      .response_commit_key_        = std::move(*response_key),
      .terminal_notice_commit_key_ = std::move(*notice_key),
      .status_                     = *parsed,
      .created_at_                 = from_milliseconds(sqlite3_column_int64(row, 9)),
      .updated_at_                 = from_milliseconds(sqlite3_column_int64(row, 10)),
      .completed_at_               = column_timestamp(row, 11),
  };
}

constexpr std::string_view console_session_columns =
    "id, owner_principal, title, status, last_entry_sequence, created_at, updated_at, closed_at";
constexpr std::string_view console_entry_columns =
    "id, console_session_id, sequence, kind, rpc_request_id, commit_key, content_json, created_at";
constexpr std::string_view console_turn_columns =
    "id, console_session_id, input_entry_id, run_id, response_entry_id, terminal_notice_entry_id, "
    "response_commit_key, terminal_notice_commit_key, status, created_at, updated_at, completed_at";

struct ledger_admission {
  std::optional<std::string> replay_ref;
  std::optional<error>       replay_failure;
  std::int64_t               row_id{};
};

auto admit_ledger(sqlite3* connection, const rpc_request_identity& identity, timestamp created_at,
                  bool preserve_failure_type = false, bool defer_replay_failure = false)
    -> std::expected<ledger_admission, error> {
  if (identity.principal_.empty() || identity.api_version_.empty() || identity.service_.empty() || identity.method_.empty() ||
      !is_canonical_uuid_v7(identity.request_id_) || identity.request_sha256_.size() != 64U ||
      !std::ranges::all_of(identity.request_sha256_, is_lower_hex)) {
    return std::unexpected(error(error_code::invalid_data, "authenticated RPC operation identity is invalid"));
  }
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, api_version, service, method, request_sha256, status, response_ref, error_code, error_message
FROM rpc_requests WHERE principal = ?1 AND request_id = ?2
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, identity.principal_, "bind ledger principal"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 2, identity.request_id_, "bind ledger request id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_ROW) {
    auto api     = required_text(query.get(), 1, "rpc_requests.api_version");
    auto service = required_text(query.get(), 2, "rpc_requests.service");
    auto method  = required_text(query.get(), 3, "rpc_requests.method");
    auto hash    = required_text(query.get(), 4, "rpc_requests.request_sha256");
    auto status  = required_text(query.get(), 5, "rpc_requests.status");
    if (!api || !service || !method || !hash || !status) {
      return std::unexpected(error(error_code::sqlite, "durable RPC request row is malformed"));
    }
    if (*api != identity.api_version_ || *service != identity.service_ || *method != identity.method_ ||
        *hash != identity.request_sha256_) {
      return std::unexpected(error(error_code::conflict, "request_id was already used for a different operation"));
    }
    if (*status == "failed") {
      auto code    = required_text(query.get(), 7, "rpc_requests.error_code");
      auto message = required_text(query.get(), 8, "rpc_requests.error_message");
      if (!code || !message) {
        return std::unexpected(error(error_code::sqlite, "durable RPC failure outcome is malformed"));
      }
      if (preserve_failure_type) {
        const auto stored_code = *code == "not_found"             ? error_code::not_found
                                 : *code == "conflict"            ? error_code::conflict
                                 : *code == "invalid_argument"    ? error_code::invalid_data
                                 : *code == "failed_precondition" ? error_code::invalid_state
                                                                  : error_code::invalid_state;
        if (defer_replay_failure)
          return ledger_admission{.replay_ref     = std::nullopt,
                                  .replay_failure = error(stored_code, std::move(*message)),
                                  .row_id         = sqlite3_column_int64(query.get(), 0)};
        return std::unexpected(error(stored_code, std::move(*message)));
      }
      return std::unexpected(error(error_code::invalid_state, std::format("{}\n{}", *code, *message)));
    }
    if (*status != "completed") {
      return std::unexpected(error(error_code::invalid_state, "durable RPC request outcome is not replayable"));
    }
    auto response = required_text(query.get(), 6, "rpc_requests.response_ref");
    if (!response) {
      return std::unexpected(std::move(response.error()));
    }
    return ledger_admission{
        .replay_ref = std::move(*response), .replay_failure = std::nullopt, .row_id = sqlite3_column_int64(query.get(), 0)};
  }
  if (step != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "read durable RPC request"));
  }

  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO rpc_requests
  (request_id, principal, api_version, service, method, request_sha256, status, created_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, 'running', ?7)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  const std::array values{
      std::tuple{1, std::string_view(identity.request_id_), std::string_view("bind ledger request id")},
      std::tuple{2, std::string_view(identity.principal_), std::string_view("bind ledger principal")},
      std::tuple{3, std::string_view(identity.api_version_), std::string_view("bind ledger API version")},
      std::tuple{4, std::string_view(identity.service_), std::string_view("bind ledger service")},
      std::tuple{5, std::string_view(identity.method_), std::string_view("bind ledger method")},
      std::tuple{6, std::string_view(identity.request_sha256_), std::string_view("bind ledger hash")},
  };
  for (const auto& [index, value, context] : values) {
    if (auto bound = bind_text(connection, insert.get(), index, value, context); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(insert.get(), 7, to_milliseconds(created_at)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "admit durable RPC request"));
  }
  return ledger_admission{
      .replay_ref = std::nullopt, .replay_failure = std::nullopt, .row_id = sqlite3_last_insert_rowid(connection)};
}

auto complete_ledger(sqlite3* connection, std::int64_t row_id, std::string_view response_type, std::string_view response_ref,
                     timestamp completed_at) -> std::expected<void, error> {
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE rpc_requests
SET status = 'completed', response_type = ?1, response_ref = ?2, completed_at = ?3
WHERE id = ?4 AND status = 'running'
)sql");
      !prepared) {
    return prepared;
  }
  if (auto bound = bind_text(connection, update.get(), 1, response_type, "bind ledger response type"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, update.get(), 2, response_ref, "bind ledger response reference"); !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(update.get(), 3, to_milliseconds(completed_at)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 4, row_id) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    return std::unexpected(error(error_code::conflict, "durable RPC request changed before completion"));
  }
  return {};
}

auto fail_ledger(sqlite3* connection, std::int64_t row_id, const rpc_failure_outcome& failure, timestamp completed_at)
    -> std::expected<void, error> {
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE rpc_requests
SET status = 'failed', error_code = ?1, error_message = ?2, completed_at = ?3
WHERE id = ?4 AND status = 'running'
)sql");
      !prepared) {
    return prepared;
  }
  if (failure.error_code_.empty() || failure.error_message_.empty()) {
    return std::unexpected(error(error_code::invalid_data, "durable RPC failure must be stable and redacted"));
  }
  if (auto bound = bind_text(connection, update.get(), 1, failure.error_code_, "bind ledger failure code"); !bound) {
    return bound;
  }
  if (auto bound = bind_text(connection, update.get(), 2, failure.error_message_, "bind ledger failure message"); !bound) {
    return bound;
  }
  if (sqlite3_bind_int64(update.get(), 3, to_milliseconds(completed_at)) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 4, row_id) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1) {
    return std::unexpected(error(error_code::conflict, "durable RPC request changed before failure completion"));
  }
  return {};
}

} // namespace

rpc_request_repository::rpc_request_repository(database& target) noexcept : _database(std::addressof(target)) {
}

auto rpc_request_repository::execute(const rpc_request_identity& identity, timestamp executed_at, const rpc_mutation& mutation)
    -> std::expected<rpc_request_admission, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot execute a request in a closed database"));
  if (!mutation)
    return std::unexpected(error(error_code::invalid_data, "durable RPC mutation is empty"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin atomic RPC request"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto admitted = admit_ledger(connection, identity, executed_at, true, true);
  if (!admitted)
    return std::unexpected(std::move(admitted.error()));
  rpc_request_admission result{.row_id_         = admitted->row_id,
                               .replay_payload_ = std::move(admitted->replay_ref),
                               .replay_failure_ = std::nullopt,
                               .executed_       = false};
  if (admitted->replay_failure) {
    const auto code = admitted->replay_failure->code() == error_code::not_found      ? "not_found"
                      : admitted->replay_failure->code() == error_code::conflict     ? "conflict"
                      : admitted->replay_failure->code() == error_code::invalid_data ? "invalid_argument"
                                                                                     : "failed_precondition";
    result.replay_failure_ =
        rpc_failure_outcome{.error_code_ = code, .error_message_ = std::string(admitted->replay_failure->message())};
  }
  if (result.replay_payload_ || result.replay_failure_) {
    if (auto committed = transaction.commit("commit atomic RPC replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return result;
  }
  if (auto saved = execute_sql(connection, "SAVEPOINT centurion_rpc_domain", "begin RPC domain mutation"); !saved)
    return std::unexpected(std::move(saved.error()));
  auto outcome = mutation();
  if (!outcome) {
    if (auto rolled = execute_sql(connection, "ROLLBACK TO centurion_rpc_domain", "rollback RPC domain mutation"); !rolled)
      return std::unexpected(std::move(rolled.error()));
    if (auto released = execute_sql(connection, "RELEASE centurion_rpc_domain", "release failed RPC domain mutation"); !released)
      return std::unexpected(std::move(released.error()));
    if (auto failed = fail_ledger(connection, admitted->row_id, outcome.error(), executed_at); !failed)
      return std::unexpected(std::move(failed.error()));
    result.replay_failure_ = std::move(outcome.error());
  } else {
    if (outcome->response_payload_.empty() || outcome->response_payload_.size() > 1024U * 1024U)
      return std::unexpected(error(error_code::invalid_data, "durable RPC response payload exceeds its bound"));
    if (auto released = execute_sql(connection, "RELEASE centurion_rpc_domain", "commit RPC domain mutation"); !released)
      return std::unexpected(std::move(released.error()));
    if (auto completed =
            complete_ledger(connection, admitted->row_id, outcome->response_type_, outcome->response_payload_, executed_at);
        !completed)
      return std::unexpected(std::move(completed.error()));
    result.replay_payload_ = std::move(outcome->response_payload_);
    result.executed_       = true;
  }
  if (auto committed = transaction.commit("commit atomic RPC request"); !committed)
    return std::unexpected(std::move(committed.error()));
  return result;
}

namespace {

auto find_console_session(sqlite3* connection, std::string_view principal, std::string_view id)
    -> std::expected<std::optional<console_session>, error> {
  statement query;
  if (auto prepared =
          query.prepare(connection, std::format("SELECT {} FROM console_sessions WHERE owner_principal = ?1 AND id = ?2",
                                                console_session_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, principal, "bind console principal"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 2, id, "bind console session id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<console_session>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read console session"));
  }
  auto result = read_console_session_row(query.get());
  if (!result) {
    return std::unexpected(std::move(result.error()));
  }
  return std::optional<console_session>{std::move(*result)};
}

auto find_console_turn(sqlite3* connection, std::string_view id) -> std::expected<std::optional<console_turn>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, std::format("SELECT {} FROM console_turns WHERE id = ?1", console_turn_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind console turn id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<console_turn>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read console turn"));
  }
  auto result = read_console_turn_row(query.get());
  if (!result) {
    return std::unexpected(std::move(result.error()));
  }
  return std::optional<console_turn>{std::move(*result)};
}

auto find_console_entry(sqlite3* connection, std::string_view id) -> std::expected<std::optional<console_entry>, error> {
  statement query;
  if (auto prepared =
          query.prepare(connection, std::format("SELECT {} FROM console_entries WHERE id = ?1", console_entry_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind console entry id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<console_entry>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read console entry"));
  }
  auto result = read_console_entry_row(query.get());
  if (!result) {
    return std::unexpected(std::move(result.error()));
  }
  return std::optional<console_entry>{std::move(*result)};
}

auto workflow_admission_result(sqlite3* connection, std::string_view result_entry_id)
    -> std::expected<console_workflow_admission_result, error> {
  auto result_entry = find_console_entry(connection, result_entry_id);
  if (!result_entry || !*result_entry) {
    return std::unexpected(result_entry ? error(error_code::sqlite, "ledger references a missing command result entry")
                                        : std::move(result_entry.error()));
  }
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT l.console_session_id, l.run_id, l.source_entry_id, l.created_at
FROM console_run_links l
JOIN console_entries result ON result.console_session_id = l.console_session_id
JOIN console_entries source ON source.id = l.source_entry_id
WHERE result.id = ?1 AND l.relationship = 'workflow_command'
  AND source.rpc_request_id = result.rpc_request_id
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, result_entry_id, "bind command result entry id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(query.get()) != SQLITE_ROW) {
    return std::unexpected(error(error_code::sqlite, "command result has no workflow link"));
  }
  auto session_id = required_text(query.get(), 0, "console_run_links.console_session_id");
  auto run_id     = required_text(query.get(), 1, "console_run_links.run_id");
  auto request_id = required_text(query.get(), 2, "console_run_links.source_entry_id");
  if (!session_id || !run_id || !request_id) {
    return std::unexpected(error(error_code::sqlite, "command workflow link is malformed"));
  }
  auto request_entry = find_console_entry(connection, *request_id);
  auto run           = initial_run_projection(connection, *run_id);
  if (!request_entry || !*request_entry || !run || !*run) {
    return std::unexpected(error(error_code::sqlite, "command workflow admission is incomplete"));
  }
  return console_workflow_admission_result{
      .request_entry_ = std::move(**request_entry),
      .result_entry_  = std::move(**result_entry),
      .run_           = std::move(**run),
      .link_          = {.console_session_id_ = std::move(*session_id),
                         .run_id_             = std::move(*run_id),
                         .source_entry_id_    = std::move(*request_id),
                         .relationship_       = console_run_relationship::workflow_command,
                         .created_at_         = from_milliseconds(sqlite3_column_int64(query.get(), 3))},
  };
}

auto insert_console_entry(sqlite3* connection, const new_console_entry& request, std::optional<std::int64_t> ledger_id)
    -> std::expected<console_entry, error> {
  constexpr std::size_t maximum_console_entry_content_bytes = 128U * 1024U;
  if (request.content_json_.size() > maximum_console_entry_content_bytes) {
    return std::unexpected(error(error_code::invalid_data, "console entry content exceeds the persistence bound"));
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO console_entries
  (id, console_session_id, sequence, kind, rpc_request_id, commit_key, content_json, created_at)
SELECT ?1, id, last_entry_sequence + 1, ?2, ?3, ?4, ?5, ?6
FROM console_sessions WHERE id = ?7
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, insert.get(), 1, request.id_, "bind console entry id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, insert.get(), 2, console_entry_kind_name(request.kind_), "bind console entry kind");
      !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if ((ledger_id ? sqlite3_bind_int64(insert.get(), 3, *ledger_id) : sqlite3_bind_null(insert.get(), 3)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind console entry ledger reference"));
  }
  if (auto bound = bind_optional_text(connection, insert.get(), 4, request.commit_key_, "bind console entry commit key");
      !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, insert.get(), 5, request.content_json_, "bind console entry content"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert.get(), 6, to_milliseconds(request.created_at_)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind console entry time"));
  }
  if (auto bound = bind_text(connection, insert.get(), 7, request.console_session_id_, "bind console entry session"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(insert.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "append console entry"));
  }
  if (sqlite3_changes(connection) != 1) {
    return std::unexpected(error(error_code::not_found, "console session does not exist"));
  }
  statement query;
  if (auto prepared =
          query.prepare(connection, std::format("SELECT {} FROM console_entries WHERE id = ?1", console_entry_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, request.id_, "bind appended console entry id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(query.get()) != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read appended console entry"));
  }
  return read_console_entry_row(query.get());
}

auto insert_root_run(sqlite3* connection, const new_workflow_run& request) -> std::expected<void, error> {
  if (request.parent_run_id_ || request.continued_from_run_id_ || request.parent_command_key_ ||
      (request.root_run_id_ && *request.root_run_id_ != request.id_) || request.history_generation_ != 0) {
    return std::unexpected(error(error_code::invalid_data, "console chat workflow must be a root generation-zero run"));
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO workflow_runs
  (id, definition_id, root_run_id, history_generation, status, input_json, policy_snapshot_json,
   budget_snapshot_json, auto_resume, created_at, updated_at)
VALUES (?1, ?2, ?1, 0, 'pending', ?3, ?4, ?5, ?6, ?7, ?7)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  const std::array values{
      std::tuple{1, std::string_view(request.id_), std::string_view("bind console run id")},
      std::tuple{2, std::string_view(request.definition_id_), std::string_view("bind console run definition")},
      std::tuple{3, std::string_view(request.input_json_), std::string_view("bind console run input")},
      std::tuple{4, std::string_view(request.policy_snapshot_json_), std::string_view("bind console run policy")},
      std::tuple{5, std::string_view(request.budget_snapshot_json_), std::string_view("bind console run budget")},
  };
  for (const auto& [index, value, context] : values) {
    if (auto bound = bind_text(connection, insert.get(), index, value, context); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int(insert.get(), 6, request.auto_resume_ ? 1 : 0) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 7, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert console workflow run"));
  }
  return insert_event(connection, workflow_event{
                                      .id_                 = request.event_id_,
                                      .run_id_             = request.id_,
                                      .sequence_           = 1,
                                      .event_type_         = "workflow.started",
                                      .command_key_        = std::nullopt,
                                      .activity_id_        = std::nullopt,
                                      .interaction_id_     = std::nullopt,
                                      .causation_event_id_ = std::nullopt,
                                      .correlation_id_     = request.correlation_id_,
                                      .payload_json_       = request.started_payload_json_,
                                      .created_at_         = request.created_at_,
                                  });
}

} // namespace

namespace {

struct control_tree_entry {
  workflow_run run;
  std::size_t  depth;
};

auto control_operation_name(run_control_operation operation) noexcept -> std::string_view {
  switch (operation) {
  case run_control_operation::pause:
    return "pause";
  case run_control_operation::resume:
    return "resume";
  case run_control_operation::cancel:
    return "cancel";
  }
  std::unreachable();
}

auto control_response_type(run_control_operation operation) noexcept -> std::string_view {
  switch (operation) {
  case run_control_operation::pause:
    return "centurion.v1.PauseRunResponse";
  case run_control_operation::resume:
    return "centurion.v1.ResumeRunResponse";
  case run_control_operation::cancel:
    return "centurion.v1.CancelRunResponse";
  }
  std::unreachable();
}

auto load_control_tree(sqlite3* connection, std::string_view root_id) -> std::expected<std::vector<control_tree_entry>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
WITH RECURSIVE tree(id, depth) AS (
  SELECT id, 0 FROM workflow_runs WHERE id = ?1
  UNION ALL
  SELECT child.id, tree.depth + 1
  FROM workflow_runs AS child
  INNER JOIN tree ON child.parent_run_id = tree.id
)
SELECT run.id, run.definition_id, run.parent_run_id, run.root_run_id,
       run.continued_from_run_id, run.history_generation,
       run.parent_command_key, run.status, run.input_json, run.result_json,
       run.error_json, run.policy_snapshot_json, run.budget_snapshot_json,
       run.auto_resume, run.control_intent, run.control_generation,
       run.control_origin_run_id, run.control_requested_at,
       run.cancellation_generation, run.replay_count, run.resume_count,
       run.last_event_sequence, run.started_at, run.suspended_at,
       run.completed_at, run.created_at, run.updated_at, tree.depth
FROM tree
INNER JOIN workflow_runs AS run ON run.id = tree.id
ORDER BY tree.depth, run.id
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, root_id, "bind controlled tree root"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<control_tree_entry> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return result;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read controlled workflow tree"));
    auto run = read_run_row(query.get());
    if (!run)
      return std::unexpected(std::move(run.error()));
    result.push_back({.run = std::move(*run), .depth = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 27))});
  }
}

auto authorized_control_target(sqlite3* connection, const run_control_request& request) -> std::expected<bool, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT 1
FROM console_sessions
INNER JOIN console_run_links
  ON console_run_links.console_session_id = console_sessions.id
WHERE console_sessions.owner_principal = ?1
  AND console_sessions.id = ?2
  AND console_run_links.run_id = ?3
LIMIT 1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, request.rpc_request_.principal_, "bind control principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, request.console_session_id_, "bind control console"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 3, request.run_id_, "bind control run"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_ROW)
    return true;
  if (step == SQLITE_DONE)
    return false;
  return std::unexpected(sqlite_error(connection, "authorize controlled workflow run"));
}

auto store_control_outcome(sqlite3* connection, std::int64_t ledger_id, run_control_operation operation,
                           const run_control_result& result) -> std::expected<void, error> {
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO run_control_outcomes (
    rpc_request_id, run_id, operation, definition_id, parent_run_id,
    root_run_id, continued_from_run_id, history_generation, parent_command_key,
    run_status, input_json, result_json, error_json, policy_snapshot_json,
    budget_snapshot_json, auto_resume, control_intent, control_generation,
    control_origin_run_id, control_requested_at, cancellation_generation,
    replay_count, resume_count, event_sequence, started_at, suspended_at,
    completed_at, created_at, updated_at, achieved_state, quiesced
) VALUES (
    ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14,
    ?15, ?16, ?17, ?18, ?19, ?20, ?21, ?22, ?23, ?24, ?25, ?26,
    ?27, ?28, ?29, ?30, ?31
)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(insert.get(), 1, ledger_id) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind control outcome ledger"));
  const std::array values{
      std::tuple{2, std::string_view(result.run_.id_), std::string_view("bind control outcome run")},
      std::tuple{3, control_operation_name(operation), std::string_view("bind control outcome operation")},
      std::tuple{4, std::string_view(result.run_.definition_id_), std::string_view("bind control outcome definition")},
      std::tuple{6, std::string_view(result.run_.root_run_id_), std::string_view("bind control outcome root")},
      std::tuple{10, status_name(result.run_.status_), std::string_view("bind control outcome status")},
      std::tuple{11, std::string_view(result.run_.input_json_), std::string_view("bind control outcome input")},
      std::tuple{14, std::string_view(result.run_.policy_snapshot_json_), std::string_view("bind control outcome policy")},
      std::tuple{15, std::string_view(result.run_.budget_snapshot_json_), std::string_view("bind control outcome budget")},
  };
  for (const auto& [index, value, context] : values)
    if (auto bound = bind_text(connection, insert.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  const auto       intent = result.intent_ ? std::optional<std::string>{control_intent_name(*result.intent_)} : std::nullopt;
  const std::array optional_values{
      std::tuple{5, result.run_.parent_run_id_, std::string_view("bind control outcome parent")},
      std::tuple{7, result.run_.continued_from_run_id_, std::string_view("bind control outcome continuation")},
      std::tuple{9, result.run_.parent_command_key_, std::string_view("bind control outcome parent command")},
      std::tuple{12, result.run_.result_json_, std::string_view("bind control outcome result")},
      std::tuple{13, result.run_.error_json_, std::string_view("bind control outcome error")},
      std::tuple{17, intent, std::string_view("bind control outcome intent")},
      std::tuple{19, result.run_.control_origin_run_id_, std::string_view("bind control outcome origin")},
  };
  for (const auto& [index, value, context] : optional_values)
    if (auto bound = bind_optional_text(connection, insert.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  const std::array optional_timestamps{
      std::tuple{20, result.run_.control_requested_at_, std::string_view("bind control outcome requested time")},
      std::tuple{25, result.run_.started_at_, std::string_view("bind control outcome started time")},
      std::tuple{26, result.run_.suspended_at_, std::string_view("bind control outcome suspended time")},
      std::tuple{27, result.run_.completed_at_, std::string_view("bind control outcome completed time")},
  };
  for (const auto& [index, value, context] : optional_timestamps)
    if (auto bound = bind_optional_timestamp(connection, insert.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  const std::array integers{
      std::tuple{8, result.run_.history_generation_, std::string_view("control outcome history generation")},
      std::tuple{18, result.control_generation_, std::string_view("control outcome generation")},
      std::tuple{21, result.cancellation_generation_, std::string_view("control outcome cancellation generation")},
      std::tuple{22, result.run_.replay_count_, std::string_view("control outcome replay count")},
      std::tuple{23, result.run_.resume_count_, std::string_view("control outcome resume count")},
      std::tuple{24, result.run_.last_event_sequence_, std::string_view("control outcome sequence")},
  };
  for (const auto& [index, value, context] : integers) {
    auto converted = sqlite_integer(value, context);
    if (!converted)
      return std::unexpected(std::move(converted.error()));
    if (sqlite3_bind_int64(insert.get(), index, *converted) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, context));
  }
  if (sqlite3_bind_int(insert.get(), 16, result.run_.auto_resume_ ? 1 : 0) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 28, to_milliseconds(result.run_.created_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 29, to_milliseconds(result.run_.updated_at_)) != SQLITE_OK ||
      sqlite3_bind_int(insert.get(), 30, result.achieved_state_ ? 1 : 0) != SQLITE_OK ||
      sqlite3_bind_int(insert.get(), 31, result.quiesced_ ? 1 : 0) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind control outcome values"));
  if (sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert durable control outcome"));
  return {};
}

auto replay_control_outcome(database&, sqlite3* connection, std::int64_t ledger_id) -> std::expected<run_control_result, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT run_id, definition_id, parent_run_id, root_run_id, continued_from_run_id,
       history_generation, parent_command_key, run_status, input_json, result_json,
       error_json, policy_snapshot_json, budget_snapshot_json, auto_resume,
       control_intent, control_generation, control_origin_run_id,
       control_requested_at, cancellation_generation, replay_count, resume_count,
       event_sequence, started_at, suspended_at, completed_at, created_at, updated_at,
       achieved_state, quiesced
FROM run_control_outcomes
WHERE rpc_request_id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(query.get(), 1, ledger_id) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind replayed control ledger"));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::sqlite, "durable control outcome is missing"));
  auto snapshot = read_run_row(query.get());
  if (!snapshot)
    return std::unexpected(std::move(snapshot.error()));
  const auto intent = snapshot->control_intent_;
  return run_control_result{.run_                     = std::move(*snapshot),
                            .intent_                  = intent,
                            .control_generation_      = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 15)),
                            .cancellation_generation_ = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 18)),
                            .replayed_                = true,
                            .achieved_state_          = sqlite3_column_int(query.get(), 27) != 0,
                            .quiesced_                = sqlite3_column_int(query.get(), 28) != 0};
}

auto append_interaction_event(sqlite3* connection, const interaction& value, std::string_view event_id,
                              std::string_view event_type, std::string_view correlation_id, timestamp created_at,
                              std::uint64_t sequence) -> std::expected<void, error>;

} // namespace

run_control_repository::run_control_repository(database& target, event_hook hook) noexcept
    : _database(std::addressof(target)), _hook(std::move(hook)) {
}

auto run_control_repository::control(const run_control_request& request) -> std::expected<run_control_result, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot control a workflow run in a closed database"));
  if (!request.event_factory_ || request.run_id_.empty() || request.console_session_id_.empty() || request.reason_.size() > 1024U)
    return std::unexpected(error(error_code::invalid_data, "run control request is incomplete or exceeds its bounds"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin run control"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto ledger = admit_ledger(connection, request.rpc_request_, request.requested_at_, true);
  if (!ledger)
    return std::unexpected(std::move(ledger.error()));
  if (ledger->replay_ref) {
    auto replay = replay_control_outcome(*_database, connection, ledger->row_id);
    if (!replay)
      return std::unexpected(std::move(replay.error()));
    if (auto committed = transaction.commit("commit run control replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return replay;
  }
  const auto finish_failure = [&](error_code code, std::string message) -> std::expected<run_control_result, error> {
    const auto wire_code = code == error_code::not_found      ? "not_found"
                           : code == error_code::conflict     ? "conflict"
                           : code == error_code::invalid_data ? "invalid_argument"
                                                              : "failed_precondition";
    if (auto failed =
            fail_ledger(connection, ledger->row_id, {.error_code_ = wire_code, .error_message_ = message}, request.requested_at_);
        !failed)
      return std::unexpected(std::move(failed.error()));
    if (auto committed = transaction.commit("commit run control failure"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::unexpected(error(code, std::move(message)));
  };
  auto authorized = authorized_control_target(connection, request);
  if (!authorized)
    return std::unexpected(std::move(authorized.error()));
  if (!*authorized)
    return finish_failure(error_code::not_found, "workflow run does not exist");
  auto tree = load_control_tree(connection, request.run_id_);
  if (!tree)
    return std::unexpected(std::move(tree.error()));
  if (tree->empty())
    return finish_failure(error_code::not_found, "workflow run does not exist");
  auto& root = tree->front().run;
  if (root.last_event_sequence_ != request.expected_event_sequence_)
    return finish_failure(error_code::conflict, "workflow run event sequence changed");

  const auto direct_lineage        = root.control_generation_ > 0U && root.control_origin_run_id_ == root.id_;
  const auto lineage_event_matches = [&](std::string_view event_type) -> std::expected<bool, error> {
    statement latest;
    if (auto prepared = latest.prepare(connection, R"sql(
SELECT json_extract(payload_json, '$.control_origin_run_id'),
       json_extract(payload_json, '$.control_generation')
FROM workflow_events
WHERE run_id = ?1 AND event_type = ?2
ORDER BY sequence DESC LIMIT 1
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, latest.get(), 1, root.id_, "bind achieved control run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, latest.get(), 2, event_type, "bind achieved control event"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(latest.get()) != SQLITE_ROW)
      return false;
    return optional_text(latest.get(), 0) == root.id_ &&
           static_cast<std::uint64_t>(sqlite3_column_int64(latest.get(), 1)) == root.control_generation_;
  };
  bool achieved = false;
  if (direct_lineage && request.operation_ == run_control_operation::pause && root.status_ == run_status::paused &&
      root.control_intent_ == run_control_intent::pause) {
    auto matches = lineage_event_matches("workflow.paused");
    if (!matches)
      return std::unexpected(std::move(matches.error()));
    achieved = *matches;
  } else if (direct_lineage && request.operation_ == run_control_operation::cancel && root.status_ == run_status::cancelled &&
             root.control_intent_ == run_control_intent::cancel) {
    auto matches = lineage_event_matches("workflow.cancel_requested");
    if (!matches)
      return std::unexpected(std::move(matches.error()));
    achieved = *matches;
  }
  bool resume_achieved = false;
  if (request.operation_ == run_control_operation::resume && root.status_ == run_status::runnable && !root.control_intent_) {
    statement latest;
    if (auto prepared = latest.prepare(connection, R"sql(
SELECT event_type,
       json_extract(payload_json, '$.control_origin_run_id'),
       json_extract(payload_json, '$.control_generation')
FROM workflow_events WHERE run_id = ?1 ORDER BY sequence DESC LIMIT 1
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, latest.get(), 1, root.id_, "bind achieved resume run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(latest.get()) == SQLITE_ROW) {
      auto       event_type = required_text(latest.get(), 0, "workflow_events.event_type");
      const auto origin     = optional_text(latest.get(), 1);
      const auto generation = static_cast<std::uint64_t>(sqlite3_column_int64(latest.get(), 2));
      resume_achieved =
          event_type && *event_type == "workflow.resumed" && origin == root.id_ && generation == root.control_generation_;
    }
  }
  std::map<std::string, std::uint64_t> high_watermarks;
  const auto append = [&](workflow_run& run, std::string_view event_type, std::optional<std::string_view> event_activity_id,
                          std::optional<std::string_view> payload_entity_id) -> std::expected<void, error> {
    auto values =
        request.event_factory_(run.id_, event_type, payload_entity_id, run.control_generation_, run.cancellation_generation_);
    if (!values)
      return std::unexpected(std::move(values.error()));
    auto event = workflow_event{.id_          = std::move(values->id_),
                                .run_id_      = run.id_,
                                .sequence_    = run.last_event_sequence_ + 1U,
                                .event_type_  = std::string(event_type),
                                .command_key_ = std::nullopt,
                                .activity_id_ = event_activity_id ? std::optional<std::string>{*event_activity_id} : std::nullopt,
                                .interaction_id_     = std::nullopt,
                                .causation_event_id_ = std::nullopt,
                                .correlation_id_     = request.correlation_id_,
                                .payload_json_       = std::move(values->payload_json_),
                                .created_at_         = request.requested_at_};
    if (auto inserted = insert_event(connection, event); !inserted)
      return inserted;
    run.last_event_sequence_ = event.sequence_;
    high_watermarks[run.id_] = event.sequence_;
    return {};
  };

  bool achieved_state = achieved || resume_achieved;
  if (!achieved_state && is_terminal(root.status_))
    return finish_failure(error_code::invalid_state, "workflow run state is incompatible with control");

  if (!achieved_state && request.operation_ == run_control_operation::pause) {
    constexpr std::array allowed{run_status::pending,          run_status::runnable,      run_status::running,
                                 run_status::waiting_activity, run_status::waiting_retry, run_status::waiting_user,
                                 run_status::suspended};
    if (!std::ranges::contains(allowed, root.status_) || root.control_intent_)
      return finish_failure(error_code::invalid_state, "workflow run cannot accept pause intent");
    std::set<std::string> blocked;
    for (auto& entry : *tree) {
      auto& run = entry.run;
      if ((run.parent_run_id_ && blocked.contains(*run.parent_run_id_)) || is_terminal(run.status_) || run.control_intent_) {
        blocked.insert(run.id_);
        continue;
      }
      statement update;
      if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET control_intent = 'pause', control_generation = control_generation + 1,
    control_origin_run_id = ?1, control_requested_at = ?2, updated_at = ?2
WHERE id = ?3 AND control_intent IS NULL
  AND status NOT IN ('completed', 'failed', 'cancelled', 'nondeterministic')
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, update.get(), 1, root.id_, "bind pause origin"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(request.requested_at_)) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind pause time"));
      if (auto bound = bind_text(connection, update.get(), 3, run.id_, "bind paused-intent run"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
        return std::unexpected(error(error_code::conflict, "workflow tree changed during pause admission"));
      run.control_intent_ = run_control_intent::pause;
      run.control_generation_ += 1U;
      run.control_origin_run_id_ = root.id_;
      run.control_requested_at_  = request.requested_at_;
      run.updated_at_            = request.requested_at_;
      if (auto inserted = append(run, "workflow.pause_requested", std::nullopt, std::nullopt); !inserted)
        return std::unexpected(std::move(inserted.error()));
    }
  } else if (!achieved_state && request.operation_ == run_control_operation::resume) {
    if (root.status_ != run_status::paused || root.control_intent_ != run_control_intent::pause ||
        root.control_origin_run_id_ != root.id_)
      return finish_failure(error_code::invalid_state, "workflow run is not safely paused by this control lineage");
    statement unresolved;
    if (auto prepared = unresolved.prepare(connection, R"sql(
SELECT 1
FROM activities
INNER JOIN workflow_runs ON workflow_runs.id = activities.run_id
WHERE workflow_runs.control_intent = 'pause'
  AND workflow_runs.control_origin_run_id = ?1
  AND (workflow_runs.status <> 'paused' OR activities.status = 'reconciliation_required')
LIMIT 1
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, unresolved.get(), 1, root.id_, "bind resume origin"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(unresolved.get()) == SQLITE_ROW)
      return finish_failure(error_code::invalid_state, "workflow pause lineage has unresolved reconciliation");
    for (auto iterator = tree->rbegin(); iterator != tree->rend(); ++iterator) {
      auto& run = iterator->run;
      if (run.control_intent_ != run_control_intent::pause || run.control_origin_run_id_ != root.id_)
        continue;
      if (run.status_ != run_status::paused)
        return finish_failure(error_code::invalid_state, "workflow pause lineage is not safely quiesced");
      statement update;
      if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = 'runnable', control_intent = NULL,
    control_generation = control_generation + 1,
    control_origin_run_id = NULL, control_requested_at = NULL, updated_at = ?1
WHERE id = ?2 AND status = 'paused' AND control_intent = 'pause'
  AND control_origin_run_id = ?3 AND control_generation = ?4
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      auto prior_generation = sqlite_integer(run.control_generation_, "resumed control generation");
      if (!prior_generation)
        return std::unexpected(std::move(prior_generation.error()));
      if (sqlite3_bind_int64(update.get(), 1, to_milliseconds(request.requested_at_)) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind resume time"));
      if (auto bound = bind_text(connection, update.get(), 2, run.id_, "bind resumed run"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (auto bound = bind_text(connection, update.get(), 3, root.id_, "bind resumed origin"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_bind_int64(update.get(), 4, *prior_generation) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
          sqlite3_changes(connection) != 1)
        return std::unexpected(error(error_code::conflict, "workflow tree changed during resume"));
      run.status_ = run_status::runnable;
      run.control_generation_ += 1U;
      run.control_intent_.reset();
      run.control_origin_run_id_.reset();
      run.control_requested_at_.reset();
      run.updated_at_ = request.requested_at_;
      if (auto inserted = append(run, "workflow.resumed", std::nullopt, std::nullopt); !inserted)
        return std::unexpected(std::move(inserted.error()));
    }
  } else if (!achieved_state && request.operation_ == run_control_operation::cancel) {
    for (auto& entry : *tree) {
      auto& run = entry.run;
      if (is_terminal(run.status_))
        continue;
      statement update;
      if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = 'cancelled', control_intent = 'cancel',
    control_generation = control_generation + 1,
    control_origin_run_id = ?1, control_requested_at = ?2,
    cancellation_generation = cancellation_generation + 1,
    completed_at = ?2, updated_at = ?2
WHERE id = ?3 AND status NOT IN ('completed', 'failed', 'cancelled', 'nondeterministic')
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, update.get(), 1, root.id_, "bind cancellation origin"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(request.requested_at_)) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind cancellation time"));
      if (auto bound = bind_text(connection, update.get(), 3, run.id_, "bind cancelled run"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
        return std::unexpected(error(error_code::conflict, "workflow tree changed during cancellation"));
      run.status_         = run_status::cancelled;
      run.control_intent_ = run_control_intent::cancel;
      run.control_generation_ += 1U;
      run.control_origin_run_id_ = root.id_;
      run.control_requested_at_  = request.requested_at_;
      run.cancellation_generation_ += 1U;
      run.completed_at_ = request.requested_at_;
      run.updated_at_   = request.requested_at_;
      if (auto inserted = append(run, "workflow.cancel_requested", std::nullopt, std::nullopt); !inserted)
        return std::unexpected(std::move(inserted.error()));

      statement activities;
      if (auto prepared = activities.prepare(connection, R"sql(
SELECT id FROM activities
WHERE run_id = ?1 AND status NOT IN ('completed', 'failed', 'cancelled', 'abandoned')
ORDER BY id
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, activities.get(), 1, run.id_, "bind cancellation activity run"); !bound)
        return std::unexpected(std::move(bound.error()));
      std::vector<std::string> activity_ids;
      while (true) {
        const auto step = sqlite3_step(activities.get());
        if (step == SQLITE_DONE)
          break;
        if (step != SQLITE_ROW)
          return std::unexpected(sqlite_error(connection, "read cancellable activities"));
        auto id = required_text(activities.get(), 0, "activities.id");
        if (!id)
          return std::unexpected(std::move(id.error()));
        activity_ids.push_back(std::move(*id));
      }
      for (const auto& activity_id : activity_ids) {
        statement cancel_attempt;
        if (auto prepared = cancel_attempt.prepare(connection, R"sql(
UPDATE activity_attempts
SET status = 'cancelled', error_class = 'cancelled', error_message = ?1,
    completed_at = ?2
WHERE activity_id = ?3 AND status = 'running'
)sql");
            !prepared)
          return std::unexpected(std::move(prepared.error()));
        if (auto bound = bind_text(connection, cancel_attempt.get(), 1, request.reason_, "bind activity cancellation reason");
            !bound)
          return std::unexpected(std::move(bound.error()));
        if (sqlite3_bind_int64(cancel_attempt.get(), 2, to_milliseconds(request.requested_at_)) != SQLITE_OK)
          return std::unexpected(sqlite_error(connection, "bind attempt cancellation time"));
        if (auto bound = bind_text(connection, cancel_attempt.get(), 3, activity_id, "bind cancelled attempt activity"); !bound)
          return std::unexpected(std::move(bound.error()));
        if (sqlite3_step(cancel_attempt.get()) != SQLITE_DONE)
          return std::unexpected(sqlite_error(connection, "cancel activity attempts"));
        statement cancel_activity;
        if (auto prepared = cancel_activity.prepare(connection, R"sql(
UPDATE activities
SET status = 'cancelled', error_json = json_object('reason', ?1),
    lease_generation = lease_generation + 1, lease_owner = NULL,
    lease_expires_at = NULL, heartbeat_at = NULL, next_attempt_at = NULL,
    completed_at = ?2
WHERE id = ?3 AND status NOT IN ('completed', 'failed', 'cancelled', 'abandoned')
)sql");
            !prepared)
          return std::unexpected(std::move(prepared.error()));
        if (auto bound = bind_text(connection, cancel_activity.get(), 1, request.reason_, "bind activity cancellation JSON");
            !bound)
          return std::unexpected(std::move(bound.error()));
        if (sqlite3_bind_int64(cancel_activity.get(), 2, to_milliseconds(request.requested_at_)) != SQLITE_OK)
          return std::unexpected(sqlite_error(connection, "bind activity cancelled time"));
        if (auto bound = bind_text(connection, cancel_activity.get(), 3, activity_id, "bind cancelled activity"); !bound)
          return std::unexpected(std::move(bound.error()));
        if (sqlite3_step(cancel_activity.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
          return std::unexpected(error(error_code::conflict, "activity changed during run cancellation"));
        if (auto inserted = append(run, "activity.cancelled", activity_id, activity_id); !inserted)
          return std::unexpected(std::move(inserted.error()));
      }

      statement timers;
      if (auto prepared = timers.prepare(connection, R"sql(
SELECT durable_timers.id, durable_timers.activity_id
FROM durable_timers
INNER JOIN activities ON activities.id = durable_timers.activity_id
WHERE activities.run_id = ?1 AND durable_timers.status = 'pending'
ORDER BY durable_timers.id
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, timers.get(), 1, run.id_, "bind cancellation timer run"); !bound)
        return std::unexpected(std::move(bound.error()));
      std::vector<std::pair<std::string, std::string>> timer_ids;
      while (true) {
        const auto step = sqlite3_step(timers.get());
        if (step == SQLITE_DONE)
          break;
        if (step != SQLITE_ROW)
          return std::unexpected(sqlite_error(connection, "read cancellable timers"));
        auto timer_id    = required_text(timers.get(), 0, "durable_timers.id");
        auto activity_id = required_text(timers.get(), 1, "durable_timers.activity_id");
        if (!timer_id || !activity_id)
          return std::unexpected(error(error_code::sqlite, "durable cancellation timer row is malformed"));
        timer_ids.emplace_back(std::move(*timer_id), std::move(*activity_id));
      }
      for (const auto& [timer_id, activity_id] : timer_ids) {
        statement cancel_timer;
        if (auto prepared = cancel_timer.prepare(connection, R"sql(
UPDATE durable_timers SET status = 'cancelled' WHERE id = ?1 AND status = 'pending'
)sql");
            !prepared)
          return std::unexpected(std::move(prepared.error()));
        if (auto bound = bind_text(connection, cancel_timer.get(), 1, timer_id, "bind cancelled timer"); !bound)
          return std::unexpected(std::move(bound.error()));
        if (sqlite3_step(cancel_timer.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
          return std::unexpected(error(error_code::conflict, "durable timer changed during run cancellation"));
        if (auto inserted = append(run, "timer.cancelled", activity_id, timer_id); !inserted)
          return std::unexpected(std::move(inserted.error()));
      }

      statement pending_interactions;
      if (auto prepared = pending_interactions.prepare(connection, R"sql(
SELECT id FROM interactions
WHERE run_id = ?1 AND status = 'pending'
ORDER BY id
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, pending_interactions.get(), 1, run.id_, "bind cancellation interaction run"); !bound)
        return std::unexpected(std::move(bound.error()));
      std::vector<std::string> interaction_ids;
      while (true) {
        const auto step = sqlite3_step(pending_interactions.get());
        if (step == SQLITE_DONE)
          break;
        if (step != SQLITE_ROW)
          return std::unexpected(sqlite_error(connection, "read cancellable interactions"));
        auto id = required_text(pending_interactions.get(), 0, "interactions.id");
        if (!id)
          return std::unexpected(std::move(id.error()));
        interaction_ids.push_back(std::move(*id));
      }
      for (const auto& interaction_id : interaction_ids) {
        auto value = find_interaction(connection, interaction_id);
        if (!value || !*value)
          return std::unexpected(value ? error(error_code::sqlite, "pending interaction disappeared during cancellation")
                                       : std::move(value.error()));
        const auto terminal_sequence = run.last_event_sequence_ + 1U;
        statement  cancel_interaction;
        if (auto prepared = cancel_interaction.prepare(connection, R"sql(
UPDATE interactions
SET status = 'cancelled', terminal_event_sequence = ?1, resolved_at = ?2
WHERE id = ?3 AND status = 'pending'
)sql");
            !prepared)
          return std::unexpected(std::move(prepared.error()));
        auto sequence = sqlite_integer(terminal_sequence, "cancelled interaction sequence");
        if (!sequence || sqlite3_bind_int64(cancel_interaction.get(), 1, *sequence) != SQLITE_OK ||
            sqlite3_bind_int64(cancel_interaction.get(), 2, to_milliseconds(request.requested_at_)) != SQLITE_OK)
          return std::unexpected(sqlite_error(connection, "bind cancelled interaction values"));
        if (auto bound = bind_text(connection, cancel_interaction.get(), 3, interaction_id, "bind cancelled interaction"); !bound)
          return std::unexpected(std::move(bound.error()));
        if (sqlite3_step(cancel_interaction.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
          return std::unexpected(error(error_code::conflict, "interaction changed during run cancellation"));
        (**value).status_                  = interaction_status::cancelled;
        (**value).terminal_event_sequence_ = terminal_sequence;
        (**value).resolved_at_             = request.requested_at_;
        auto event_values = request.event_factory_(run.id_, "interaction.cancelled", interaction_id, run.control_generation_,
                                                   run.cancellation_generation_);
        if (!event_values)
          return std::unexpected(std::move(event_values.error()));
        if (auto inserted = append_interaction_event(connection, **value, event_values->id_, "interaction.cancelled",
                                                     request.correlation_id_, request.requested_at_, terminal_sequence);
            !inserted)
          return std::unexpected(std::move(inserted.error()));
        run.last_event_sequence_ = terminal_sequence;
        high_watermarks[run.id_] = terminal_sequence;
      }
      if (auto inserted = append(run, "workflow.cancelled", std::nullopt, std::nullopt); !inserted)
        return std::unexpected(std::move(inserted.error()));
    }
  }

  workflow_repository workflows(*_database);
  auto                final_run = workflows.run(request.run_id_);
  if (!final_run || !*final_run)
    return std::unexpected(final_run ? error(error_code::sqlite, "controlled workflow run disappeared")
                                     : std::move(final_run.error()));
  const auto intent                  = (**final_run).control_intent_;
  const auto control_generation      = (**final_run).control_generation_;
  const auto cancellation_generation = (**final_run).cancellation_generation_;
  const auto quiesced = (**final_run).status_ == run_status::paused || (**final_run).status_ == run_status::cancelled;
  auto       result   = run_control_result{.run_                     = std::move(**final_run),
                                           .intent_                  = intent,
                                           .control_generation_      = control_generation,
                                           .cancellation_generation_ = cancellation_generation,
                                           .replayed_                = false,
                                           .achieved_state_          = achieved_state,
                                           .quiesced_                = quiesced};
  if (auto stored = store_control_outcome(connection, ledger->row_id, request.operation_, result); !stored)
    return std::unexpected(std::move(stored.error()));
  if (auto completed = complete_ledger(connection, ledger->row_id, control_response_type(request.operation_), request.run_id_,
                                       request.requested_at_);
      !completed)
    return std::unexpected(std::move(completed.error()));
  if (auto committed = transaction.commit("commit run control"); !committed)
    return std::unexpected(std::move(committed.error()));
  event_hook hook;
  {
    std::scoped_lock lock(_hook_mutex);
    hook = _hook;
  }
  if (hook)
    for (const auto& [run_id, sequence] : high_watermarks)
      hook(run_id, sequence);
  return result;
}

auto run_control_repository::quiesce(const run_quiescence_request& request) -> std::expected<std::size_t, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot quiesce a workflow run in a closed database"));
  if (!request.event_factory_)
    return std::unexpected(error(error_code::invalid_data, "run quiescence requires an event factory"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin run quiescence"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto tree = load_control_tree(connection, request.run_id_);
  if (!tree)
    return std::unexpected(std::move(tree.error()));
  if (tree->empty())
    return std::unexpected(error(error_code::not_found, "controlled workflow run does not exist"));
  std::map<std::string, std::uint64_t> high_watermarks;
  std::size_t                          quiesced = 0;
  for (auto iterator = tree->rbegin(); iterator != tree->rend(); ++iterator) {
    auto& run = iterator->run;
    if (run.control_intent_ != run_control_intent::pause || run.status_ == run_status::paused)
      continue;
    if (!request.evaluator_drained_run_ids_.contains(run.id_))
      continue;
    statement unsafe;
    if (auto prepared = unsafe.prepare(connection, R"sql(
SELECT 1
WHERE EXISTS (
  SELECT 1 FROM activities
  WHERE run_id = ?1 AND status IN ('running', 'reconciliation_required')
)
OR EXISTS (
  SELECT 1 FROM workflow_runs
  WHERE parent_run_id = ?1
    AND status NOT IN ('paused', 'completed', 'failed', 'cancelled', 'nondeterministic')
)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, unsafe.get(), 1, run.id_, "bind quiescence run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(unsafe.get()) == SQLITE_ROW)
      continue;
    statement update;
    if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = 'paused', updated_at = ?1
WHERE id = ?2 AND control_intent = 'pause' AND control_generation = ?3
  AND status NOT IN ('paused', 'completed', 'failed', 'cancelled', 'nondeterministic')
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    auto generation = sqlite_integer(run.control_generation_, "quiesced control generation");
    if (!generation)
      return std::unexpected(std::move(generation.error()));
    if (sqlite3_bind_int64(update.get(), 1, to_milliseconds(request.quiesced_at_)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind quiescence time"));
    if (auto bound = bind_text(connection, update.get(), 2, run.id_, "bind quiesced run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(update.get(), 3, *generation) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
        sqlite3_changes(connection) != 1)
      return std::unexpected(error(error_code::conflict, "workflow run changed during quiescence"));
    run.status_     = run_status::paused;
    run.updated_at_ = request.quiesced_at_;
    auto values =
        request.event_factory_(run.id_, "workflow.paused", std::nullopt, run.control_generation_, run.cancellation_generation_);
    if (!values)
      return std::unexpected(std::move(values.error()));
    auto event = workflow_event{.id_                 = std::move(values->id_),
                                .run_id_             = run.id_,
                                .sequence_           = run.last_event_sequence_ + 1U,
                                .event_type_         = "workflow.paused",
                                .command_key_        = std::nullopt,
                                .activity_id_        = std::nullopt,
                                .interaction_id_     = std::nullopt,
                                .causation_event_id_ = std::nullopt,
                                .correlation_id_     = request.correlation_id_,
                                .payload_json_       = std::move(values->payload_json_),
                                .created_at_         = request.quiesced_at_};
    if (auto inserted = insert_event(connection, event); !inserted)
      return std::unexpected(std::move(inserted.error()));
    run.last_event_sequence_ = event.sequence_;
    high_watermarks[run.id_] = event.sequence_;
    ++quiesced;
  }
  if (auto committed = transaction.commit("commit run quiescence"); !committed)
    return std::unexpected(std::move(committed.error()));
  event_hook hook;
  {
    std::scoped_lock lock(_hook_mutex);
    hook = _hook;
  }
  if (hook)
    for (const auto& [run_id, sequence] : high_watermarks)
      hook(run_id, sequence);
  return quiesced;
}

auto run_control_repository::probe() const -> std::expected<void, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot probe run control in a closed database"));
  statement query;
  if (auto prepared =
          query.prepare(_database->_impl->connection, "SELECT control_intent, control_generation, cancellation_generation "
                                                      "FROM workflow_runs LIMIT 0");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_step(query.get()) != SQLITE_DONE)
    return std::unexpected(sqlite_error(_database->_impl->connection, "probe run-control schema"));
  return {};
}

auto run_control_repository::controlled_runs() const -> std::expected<std::vector<controlled_run>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot scan control intent in a closed database"));
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
WITH RECURSIVE depths(id, depth) AS (
  SELECT id, 0 FROM workflow_runs WHERE parent_run_id IS NULL
  UNION ALL
  SELECT child.id, depths.depth + 1
  FROM workflow_runs AS child
  INNER JOIN depths ON child.parent_run_id = depths.id
)
SELECT run.id, run.definition_id, run.parent_run_id, run.root_run_id,
       run.continued_from_run_id, run.history_generation,
       run.parent_command_key, run.status, run.input_json, run.result_json,
       run.error_json, run.policy_snapshot_json, run.budget_snapshot_json,
       run.auto_resume, run.control_intent, run.control_generation,
       run.control_origin_run_id, run.control_requested_at,
       run.cancellation_generation, run.replay_count, run.resume_count,
       run.last_event_sequence, run.started_at, run.suspended_at,
       run.completed_at, run.created_at, run.updated_at, depths.depth
FROM workflow_runs AS run
INNER JOIN depths ON depths.id = run.id
WHERE run.control_intent IS NOT NULL
ORDER BY run.root_run_id, depths.depth, run.id
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  std::vector<controlled_run> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return result;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "scan controlled workflow runs"));
    auto run = read_run_row(query.get());
    if (!run)
      return std::unexpected(std::move(run.error()));
    result.push_back({.run_ = std::move(*run), .depth_ = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 27))});
  }
}

auto run_control_repository::clear_event_hook() noexcept -> void {
  std::scoped_lock lock(_hook_mutex);
  _hook = {};
}

namespace {

auto validate_interaction_spec(sqlite3* connection, const interaction& value) -> std::expected<void, error> {
  if (value.interaction_version_ != 1U || value.status_ != interaction_status::pending || value.command_key_.empty() ||
      value.command_key_.size() > 256U || value.prompt_.empty() || value.prompt_.size() > 16U * 1024U ||
      value.spec_json_.empty() || value.spec_json_.size() > 64U * 1024U || !valid_utf8(value.command_key_) ||
      !valid_utf8(value.prompt_) || !valid_utf8(value.spec_json_) || value.spec_sha256_ != crypto::sha256_hex(value.spec_json_) ||
      value.response_json_ || value.response_sha256_ || value.terminal_event_sequence_ || value.resolved_at_) {
    return std::unexpected(error(error_code::invalid_data, "interaction specification is invalid or exceeds its bounds"));
  }
  if ((value.type_ == interaction_type::choice) != value.options_json_.has_value())
    return std::unexpected(error(error_code::invalid_data, "interaction options do not match its type"));
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT json_extract(?1, '$.version'), json_extract(?1, '$.type'),
       json_extract(?1, '$.prompt'), json_type(?1, '$.options'),
       json_extract(?1, '$.options'), json_type(?1, '$.expires_at'),
       json_extract(?1, '$.expires_at'),
       (SELECT count(*) FROM json_each(?1)),
       (SELECT count(*) FROM json_each(?1)
        WHERE key NOT IN ('version', 'type', 'prompt', 'options', 'expires_at')),
       (SELECT count(*) FROM json_each(?1) WHERE key = 'options'),
       (SELECT count(*) FROM json_each(?1) WHERE key = 'expires_at')
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, value.spec_json_, "bind interaction specification"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::invalid_data, "interaction specification must be a JSON object"));
  auto type   = required_text(query.get(), 1, "interaction specification type");
  auto prompt = required_text(query.get(), 2, "interaction specification prompt");
  if (!type || !prompt || sqlite3_column_int64(query.get(), 0) != 1 || *type != interaction_type_name(value.type_) ||
      *prompt != value.prompt_ || sqlite3_column_int64(query.get(), 8) != 0)
    return std::unexpected(error(error_code::invalid_data, "interaction specification fields are invalid"));
  const auto options_count = sqlite3_column_int64(query.get(), 9);
  if (value.options_json_) {
    auto extracted = required_text(query.get(), 4, "interaction specification options");
    if (!extracted || optional_text(query.get(), 3) != "array" || options_count != 1 || *extracted != *value.options_json_)
      return std::unexpected(error(error_code::invalid_data, "interaction choice options are invalid"));
    statement choices;
    if (auto prepared = choices.prepare(connection, R"sql(
SELECT count(*), count(DISTINCT value),
       count(*) FILTER (WHERE type <> 'text' OR length(cast(value AS blob)) NOT BETWEEN 1 AND 1024)
FROM json_each(?1)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, choices.get(), 1, *value.options_json_, "bind interaction choices"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(choices.get()) != SQLITE_ROW || sqlite3_column_int64(choices.get(), 0) < 1 ||
        sqlite3_column_int64(choices.get(), 0) > 64 ||
        sqlite3_column_int64(choices.get(), 0) != sqlite3_column_int64(choices.get(), 1) ||
        sqlite3_column_int64(choices.get(), 2) != 0)
      return std::unexpected(error(error_code::invalid_data, "interaction choices are invalid or exceed their bounds"));
  } else if (options_count != 0) {
    return std::unexpected(error(error_code::invalid_data, "interaction options must be absent"));
  }
  const auto expiry_count = sqlite3_column_int64(query.get(), 10);
  if (value.expires_at_) {
    if (expiry_count != 1 || optional_text(query.get(), 5) != "integer" ||
        sqlite3_column_int64(query.get(), 6) != to_milliseconds(*value.expires_at_))
      return std::unexpected(error(error_code::invalid_data, "interaction expiry is invalid"));
  } else if (expiry_count != 0) {
    return std::unexpected(error(error_code::invalid_data, "interaction expiry must be absent"));
  }
  const auto expected_fields = 3 + (value.options_json_ ? 1 : 0) + (value.expires_at_ ? 1 : 0);
  if (sqlite3_column_int64(query.get(), 7) != expected_fields)
    return std::unexpected(error(error_code::invalid_data, "interaction specification has unexpected fields"));
  return {};
}

auto insert_interaction(sqlite3* connection, const interaction& value) -> std::expected<void, error> {
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO interactions (
    id, run_id, command_key, activity_id, session_id, interaction_version,
    interaction_type, status, prompt, options_json, spec_json, spec_sha256,
    response_json, response_sha256, requested_event_sequence,
    terminal_event_sequence, requested_at, resolved_at, expires_at
) VALUES (
    ?1, ?2, ?3, ?4, ?5, ?6, ?7, 'pending', ?8, ?9, ?10, ?11,
    NULL, NULL, ?12, NULL, ?13, NULL, ?14
)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array text_values{
      std::tuple{1, std::string_view(value.id_), std::string_view("bind interaction id")},
      std::tuple{2, std::string_view(value.run_id_), std::string_view("bind interaction run")},
      std::tuple{3, std::string_view(value.command_key_), std::string_view("bind interaction command")},
      std::tuple{7, interaction_type_name(value.type_), std::string_view("bind interaction type")},
      std::tuple{8, std::string_view(value.prompt_), std::string_view("bind interaction prompt")},
      std::tuple{10, std::string_view(value.spec_json_), std::string_view("bind interaction specification")},
      std::tuple{11, std::string_view(value.spec_sha256_), std::string_view("bind interaction specification hash")},
  };
  for (const auto& [index, text, context] : text_values)
    if (auto bound = bind_text(connection, insert.get(), index, text, context); !bound)
      return std::unexpected(std::move(bound.error()));
  for (const auto& [index, text, context] : std::array{
           std::tuple{4, value.activity_id_, std::string_view("bind interaction activity")},
           std::tuple{5, value.session_id_, std::string_view("bind interaction session")},
           std::tuple{9, value.options_json_, std::string_view("bind interaction options")},
       })
    if (auto bound = bind_optional_text(connection, insert.get(), index, text, context); !bound)
      return std::unexpected(std::move(bound.error()));
  const auto version  = sqlite_integer(value.interaction_version_, "interaction version");
  const auto sequence = sqlite_integer(value.requested_event_sequence_, "interaction requested sequence");
  if (!version || !sequence)
    return std::unexpected(error(error_code::invalid_data, "interaction integer exceeds SQLite range"));
  if (sqlite3_bind_int64(insert.get(), 6, *version) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 12, *sequence) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 13, to_milliseconds(value.requested_at_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind interaction values"));
  if (value.expires_at_) {
    if (sqlite3_bind_int64(insert.get(), 14, to_milliseconds(*value.expires_at_)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind interaction expiry"));
  } else if (sqlite3_bind_null(insert.get(), 14) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind null interaction expiry"));
  }
  if (sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert interaction"));
  return {};
}

auto interaction_event_payload(const interaction& value, std::string_view event_type) -> std::string {
  const auto response = value.response_sha256_ ? std::format("\"{}\"", *value.response_sha256_) : "null";
  const auto expiry   = value.expires_at_ ? std::to_string(to_milliseconds(*value.expires_at_)) : "null";
  return std::format(
      R"json({{"event_type":"{}","expires_at":{},"interaction_id":"{}","interaction_type":"{}","response_sha256":{},"schema_version":1,"spec_sha256":"{}"}})json",
      event_type, expiry, value.id_, interaction_type_name(value.type_), response, value.spec_sha256_);
}

auto append_interaction_event(sqlite3* connection, const interaction& value, std::string_view event_id,
                              std::string_view event_type, std::string_view correlation_id, timestamp created_at,
                              std::uint64_t sequence) -> std::expected<void, error> {
  return insert_event(connection, {.id_                 = std::string(event_id),
                                   .run_id_             = value.run_id_,
                                   .sequence_           = sequence,
                                   .event_type_         = std::string(event_type),
                                   .command_key_        = value.command_key_,
                                   .activity_id_        = value.activity_id_,
                                   .interaction_id_     = value.id_,
                                   .causation_event_id_ = std::nullopt,
                                   .correlation_id_     = std::string(correlation_id),
                                   .payload_json_       = interaction_event_payload(value, event_type),
                                   .created_at_         = created_at});
}

auto same_interaction_command(const interaction& left, const interaction& right) noexcept -> bool {
  return left.run_id_ == right.run_id_ && left.command_key_ == right.command_key_ && left.activity_id_ == right.activity_id_ &&
         left.session_id_ == right.session_id_ && left.interaction_version_ == right.interaction_version_ &&
         left.type_ == right.type_ && left.prompt_ == right.prompt_ && left.options_json_ == right.options_json_ &&
         left.spec_json_ == right.spec_json_ && left.spec_sha256_ == right.spec_sha256_ &&
         left.requested_event_sequence_ == right.requested_event_sequence_ && left.expires_at_ == right.expires_at_;
}

auto authorized_interaction(sqlite3* connection, std::string_view principal, std::string_view console_session_id,
                            std::string_view interaction_id) -> std::expected<std::optional<interaction>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, std::format(R"sql(
SELECT {}
FROM interactions
WHERE interactions.id = ?1 AND EXISTS (
  SELECT 1
  FROM console_run_links
  INNER JOIN console_sessions
    ON console_sessions.id = console_run_links.console_session_id
  WHERE console_run_links.run_id = interactions.run_id
    AND console_sessions.id = ?2 AND console_sessions.owner_principal = ?3
)
)sql",
                                                            interaction_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, text, context] : std::array{
           std::tuple{1, interaction_id, std::string_view("bind authorized interaction")},
           std::tuple{2, console_session_id, std::string_view("bind interaction console")},
           std::tuple{3, principal, std::string_view("bind interaction principal")},
       })
    if (auto bound = bind_text(connection, query.get(), index, text, context); !bound)
      return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::optional<interaction>{};
  auto value = read_interaction_row(query.get());
  if (!value)
    return std::unexpected(std::move(value.error()));
  return std::optional<interaction>{std::move(*value)};
}

auto validate_interaction_answer(sqlite3* connection, const interaction& value, std::string_view response_json,
                                 std::string_view response_sha256) -> std::expected<void, error> {
  if (response_json.empty() || response_json.size() > 16U * 1024U || !valid_utf8(response_json) ||
      response_sha256 != crypto::sha256_hex(response_json))
    return std::unexpected(error(error_code::invalid_data, "interaction answer is invalid or exceeds its bounds"));
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT json_type(?1), json_extract(?1, '$')"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, response_json, "bind interaction answer"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW || optional_text(query.get(), 0) != "text")
    return std::unexpected(error(error_code::invalid_data, "interaction answer must be a JSON string"));
  auto decoded = required_text(query.get(), 1, "decoded interaction answer");
  if (!decoded || decoded->empty() || decoded->size() > 16U * 1024U || !valid_utf8(*decoded))
    return std::unexpected(error(error_code::invalid_data, "interaction answer text is invalid or exceeds its bounds"));
  if (value.type_ == interaction_type::approval && *decoded != "approve" && *decoded != "reject")
    return std::unexpected(error(error_code::invalid_data, "interaction approval answer is invalid"));
  if (value.type_ == interaction_type::choice) {
    statement choice;
    if (auto prepared = choice.prepare(connection, "SELECT 1 FROM json_each(?1) WHERE type = 'text' AND value = ?2 LIMIT 1");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, choice.get(), 1, *value.options_json_, "bind answer choices"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, choice.get(), 2, *decoded, "bind decoded choice"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(choice.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::invalid_data, "interaction choice answer is invalid"));
  }
  return {};
}

} // namespace

interaction_repository::interaction_repository(database& target, event_hook hook) noexcept
    : _database(std::addressof(target)), _hook(std::move(hook)) {
}

auto interaction_repository::admit(const interaction_admission& request) -> std::expected<interaction_admission_result, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot admit interaction in a closed database"));
  auto* connection = _database->_impl->connection;
  if (auto valid = validate_interaction_spec(connection, request.value_); !valid)
    return std::unexpected(std::move(valid.error()));
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin interaction admission"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement existing_query;
  if (auto prepared = existing_query.prepare(
          connection, std::format("SELECT {} FROM interactions WHERE run_id = ?1 AND command_key = ?2", interaction_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, existing_query.get(), 1, request.value_.run_id_, "bind replay interaction run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, existing_query.get(), 2, request.value_.command_key_, "bind replay interaction command");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(existing_query.get()) == SQLITE_ROW) {
    auto existing = read_interaction_row(existing_query.get());
    if (!existing)
      return std::unexpected(std::move(existing.error()));
    if (!same_interaction_command(*existing, request.value_))
      return std::unexpected(error(error_code::conflict, "interaction command replay differs from durable history"));
    if (auto committed = transaction.commit("commit interaction replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return interaction_admission_result{.value_ = std::move(*existing), .replayed_ = true};
  }
  workflow_repository workflows(*_database);
  auto                run = workflows.run(request.value_.run_id_);
  if (!run)
    return std::unexpected(std::move(run.error()));
  if (!*run)
    return std::unexpected(error(error_code::not_found, "workflow run does not exist"));
  if ((**run).status_ != run_status::running || (**run).control_intent_ ||
      (**run).last_event_sequence_ != request.expected_event_sequence_ ||
      (**run).control_generation_ != request.expected_control_generation_ ||
      request.value_.requested_event_sequence_ != request.expected_event_sequence_ + 1U)
    return std::unexpected(error(error_code::conflict, "workflow run changed before interaction admission"));
  if (auto inserted = insert_interaction(connection, request.value_); !inserted)
    return std::unexpected(std::move(inserted.error()));
  if (auto event = append_interaction_event(connection, request.value_, request.event_id_, "interaction.requested",
                                            request.correlation_id_, request.value_.requested_at_,
                                            request.value_.requested_event_sequence_);
      !event)
    return std::unexpected(std::move(event.error()));
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE workflow_runs
SET status = 'waiting_user', replay_count = replay_count + 1, updated_at = ?1
WHERE id = ?2 AND status = 'running' AND control_intent IS NULL
  AND control_generation = ?3 AND last_event_sequence = ?4
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const auto generation = sqlite_integer(request.expected_control_generation_, "interaction control generation");
  const auto sequence   = sqlite_integer(request.value_.requested_event_sequence_, "interaction event sequence");
  if (!generation || !sequence ||
      sqlite3_bind_int64(update.get(), 1, to_milliseconds(request.value_.requested_at_)) != SQLITE_OK ||
      bind_text(connection, update.get(), 2, request.value_.run_id_, "bind interaction waiting run").has_value() == false ||
      sqlite3_bind_int64(update.get(), 3, *generation) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 4, *sequence) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "workflow run changed during interaction admission"));
  if (auto committed = transaction.commit("commit interaction admission"); !committed)
    return std::unexpected(std::move(committed.error()));
  event_hook hook;
  {
    std::scoped_lock lock(_hook_mutex);
    hook = _hook;
  }
  if (hook)
    hook(request.value_.run_id_, request.value_.requested_event_sequence_);
  return interaction_admission_result{.value_ = request.value_, .replayed_ = false};
}

auto interaction_repository::get(std::string_view id) const -> std::expected<std::optional<interaction>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read interaction from a closed database"));
  return find_interaction(_database->_impl->connection, id);
}

auto interaction_repository::page(const interaction_page_request& request) const
    -> std::expected<std::vector<interaction_summary>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot page interactions from a closed database"));
  if (request.principal_.empty() || request.console_session_id_.empty() || request.limit_ == 0U || request.limit_ > 101U)
    return std::unexpected(error(error_code::invalid_data, "interaction page request is invalid or exceeds its bound"));
  auto* connection = _database->_impl->connection;
  if (request.after_) {
    if (!is_canonical_uuid_v7(request.after_->id_))
      return std::unexpected(error(error_code::invalid_data, "interaction page boundary is invalid"));
    statement boundary;
    if (auto prepared = boundary.prepare(connection, R"sql(
SELECT 1
FROM interactions
INNER JOIN console_run_links ON console_run_links.run_id = interactions.run_id
INNER JOIN console_sessions ON console_sessions.id = console_run_links.console_session_id
WHERE interactions.id = ?1 AND interactions.requested_at = ?2
  AND interactions.status = ?3 AND console_sessions.id = ?4
  AND console_sessions.owner_principal = ?5
  AND EXISTS (
    SELECT 1
    FROM interactions AS next_interaction
    INNER JOIN console_run_links AS next_link
      ON next_link.run_id = next_interaction.run_id
    INNER JOIN console_sessions AS next_session
      ON next_session.id = next_link.console_session_id
    WHERE next_interaction.status = ?3
      AND next_session.id = ?4 AND next_session.owner_principal = ?5
      AND (
        next_interaction.requested_at > interactions.requested_at
        OR (
          next_interaction.requested_at = interactions.requested_at
          AND next_interaction.id > interactions.id
        )
      )
  )
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, boundary.get(), 1, request.after_->id_, "bind interaction page boundary"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(boundary.get(), 2, to_milliseconds(request.after_->requested_at_)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind interaction page boundary time"));
    for (const auto& [index, text, context] : std::array{
             std::tuple{3, interaction_status_name(request.status_), std::string_view("bind interaction page status")},
             std::tuple{4, std::string_view(request.console_session_id_), std::string_view("bind interaction page console")},
             std::tuple{5, std::string_view(request.principal_), std::string_view("bind interaction page principal")},
         })
      if (auto bound = bind_text(connection, boundary.get(), index, text, context); !bound)
        return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(boundary.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::invalid_data, "interaction page boundary is unavailable"));
  }
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT interactions.id, interactions.run_id, interactions.interaction_version, interactions.interaction_type,
       interactions.status, interactions.prompt, interactions.options_json,
       interactions.response_json, interactions.requested_event_sequence,
       interactions.terminal_event_sequence, interactions.requested_at,
       interactions.resolved_at, interactions.expires_at
FROM interactions
INNER JOIN console_run_links ON console_run_links.run_id = interactions.run_id
INNER JOIN console_sessions ON console_sessions.id = console_run_links.console_session_id
WHERE console_sessions.id = ?1 AND console_sessions.owner_principal = ?2
  AND interactions.status = ?3
  AND (?4 IS NULL OR interactions.requested_at > ?4
       OR (interactions.requested_at = ?4 AND interactions.id > ?5))
ORDER BY interactions.requested_at, interactions.id
LIMIT ?6
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, text, context] : std::array{
           std::tuple{1, std::string_view(request.console_session_id_), std::string_view("bind interaction page console")},
           std::tuple{2, std::string_view(request.principal_), std::string_view("bind interaction page principal")},
           std::tuple{3, interaction_status_name(request.status_), std::string_view("bind interaction page status")},
       })
    if (auto bound = bind_text(connection, query.get(), index, text, context); !bound)
      return std::unexpected(std::move(bound.error()));
  if (request.after_) {
    if (sqlite3_bind_int64(query.get(), 4, to_milliseconds(request.after_->requested_at_)) != SQLITE_OK ||
        bind_text(connection, query.get(), 5, request.after_->id_, "bind interaction page after id").has_value() == false)
      return std::unexpected(sqlite_error(connection, "bind interaction page cursor"));
  } else if (sqlite3_bind_null(query.get(), 4) != SQLITE_OK || sqlite3_bind_null(query.get(), 5) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind empty interaction page cursor"));
  }
  if (sqlite3_bind_int64(query.get(), 6, static_cast<std::int64_t>(request.limit_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind interaction page limit"));
  std::vector<interaction_summary> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return result;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read interaction page"));
    auto id          = required_text(query.get(), 0, "interactions.id");
    auto run_id      = required_text(query.get(), 1, "interactions.run_id");
    auto type_text   = required_text(query.get(), 3, "interactions.interaction_type");
    auto status_text = required_text(query.get(), 4, "interactions.status");
    auto prompt      = required_text(query.get(), 5, "interactions.prompt");
    if (!id || !run_id || !type_text || !status_text || !prompt)
      return std::unexpected(error(error_code::sqlite, "interaction summary row is malformed"));
    auto type   = parse_interaction_type(*type_text);
    auto status = parse_interaction_status(*status_text);
    if (!type || !status)
      return std::unexpected(error(error_code::sqlite, "interaction summary enum is invalid"));
    result.push_back(
        {.id_                       = std::move(*id),
         .run_id_                   = std::move(*run_id),
         .interaction_version_      = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 2)),
         .type_                     = *type,
         .status_                   = *status,
         .prompt_                   = std::move(*prompt),
         .options_json_             = optional_text(query.get(), 6),
         .response_json_            = optional_text(query.get(), 7),
         .requested_event_sequence_ = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 8)),
         .terminal_event_sequence_  = sqlite3_column_type(query.get(), 9) == SQLITE_NULL
                                          ? std::optional<std::uint64_t>{}
                                          : std::optional{static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 9))},
         .requested_at_             = from_milliseconds(sqlite3_column_int64(query.get(), 10)),
         .resolved_at_              = sqlite3_column_type(query.get(), 11) == SQLITE_NULL
                                          ? std::optional<timestamp>{}
                                          : std::optional{from_milliseconds(sqlite3_column_int64(query.get(), 11))},
         .expires_at_               = sqlite3_column_type(query.get(), 12) == SQLITE_NULL
                                          ? std::optional<timestamp>{}
                                          : std::optional{from_milliseconds(sqlite3_column_int64(query.get(), 12))}});
  }
}

auto interaction_repository::answer(const interaction_answer_request& request)
    -> std::expected<interaction_answer_result, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot answer interaction in a closed database"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin interaction answer"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto ledger = admit_ledger(connection, request.rpc_request_, request.answered_at_, true, true);
  if (!ledger)
    return std::unexpected(std::move(ledger.error()));
  auto target =
      authorized_interaction(connection, request.rpc_request_.principal_, request.console_session_id_, request.interaction_id_);
  if (!target)
    return std::unexpected(std::move(target.error()));
  const auto finish_failure = [&](error_code code, std::string message) -> std::expected<interaction_answer_result, error> {
    const auto wire_code = code == error_code::not_found      ? "not_found"
                           : code == error_code::conflict     ? "conflict"
                           : code == error_code::invalid_data ? "invalid_argument"
                                                              : "failed_precondition";
    if (auto failed =
            fail_ledger(connection, ledger->row_id, {.error_code_ = wire_code, .error_message_ = message}, request.answered_at_);
        !failed)
      return std::unexpected(std::move(failed.error()));
    if (auto committed = transaction.commit("commit interaction answer failure"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::unexpected(error(code, std::move(message)));
  };
  if (!*target && ledger->replay_failure) {
    if (auto committed = transaction.commit("commit unauthorized interaction answer failure replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::unexpected(error(error_code::not_found, "interaction does not exist"));
  }
  if (!*target)
    return finish_failure(error_code::not_found, "interaction does not exist");
  if (ledger->replay_failure) {
    auto failure = std::move(*ledger->replay_failure);
    if (auto committed = transaction.commit("commit interaction answer failure replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::unexpected(std::move(failure));
  }
  if (ledger->replay_ref) {
    if (*ledger->replay_ref != (**target).id_)
      return std::unexpected(error(error_code::conflict, "interaction answer replay references another target"));
    statement kind;
    if (auto prepared = kind.prepare(connection, "SELECT response_type FROM rpc_requests WHERE id = ?1"); !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (sqlite3_bind_int64(kind.get(), 1, ledger->row_id) != SQLITE_OK || sqlite3_step(kind.get()) != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read interaction answer replay type"));
    auto response_type = required_text(kind.get(), 0, "rpc_requests.response_type");
    if (!response_type || !(**target).terminal_event_sequence_)
      return std::unexpected(error(error_code::sqlite, "interaction answer replay outcome is malformed"));
    const bool achieved = *response_type == "centurion.store.InteractionAnswerAchieved";
    if (!achieved && *response_type != "centurion.store.InteractionAnswer")
      return std::unexpected(error(error_code::sqlite, "interaction answer replay type is invalid"));
    if (auto committed = transaction.commit("commit interaction answer replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return interaction_answer_result{.value_              = std::move(**target),
                                     .run_event_sequence_ = *(**target).terminal_event_sequence_,
                                     .replayed_           = true,
                                     .achieved_state_     = achieved,
                                     .released_           = !achieved};
  }
  if ((**target).status_ == interaction_status::expired || (**target).status_ == interaction_status::cancelled)
    return finish_failure(error_code::invalid_state, "interaction is terminal and cannot be answered");
  if (auto valid = validate_interaction_answer(connection, **target, request.response_json_, request.response_sha256_); !valid)
    return finish_failure(valid.error().code(), std::string(valid.error().message()));
  if ((**target).status_ == interaction_status::answered) {
    if ((**target).response_json_ != request.response_json_ || (**target).response_sha256_ != request.response_sha256_)
      return finish_failure(error_code::conflict, "interaction already has a different answer");
    if (!(**target).terminal_event_sequence_)
      return std::unexpected(error(error_code::sqlite, "answered interaction lacks its event sequence"));
    if (auto completed = complete_ledger(connection, ledger->row_id, "centurion.store.InteractionAnswerAchieved", (**target).id_,
                                         request.answered_at_);
        !completed)
      return std::unexpected(std::move(completed.error()));
    if (auto committed = transaction.commit("commit achieved interaction answer"); !committed)
      return std::unexpected(std::move(committed.error()));
    return interaction_answer_result{.value_              = std::move(**target),
                                     .run_event_sequence_ = *(**target).terminal_event_sequence_,
                                     .replayed_           = false,
                                     .achieved_state_     = true,
                                     .released_           = false};
  }
  if ((**target).status_ != interaction_status::pending)
    return finish_failure(error_code::invalid_state, "interaction is terminal and cannot be answered");
  workflow_repository workflows(*_database);
  auto                run = workflows.run((**target).run_id_);
  if (!run || !*run)
    return std::unexpected(run ? error(error_code::sqlite, "interaction owning run is missing") : std::move(run.error()));
  if (request.expected_run_sequence_ && *request.expected_run_sequence_ != (**run).last_event_sequence_)
    return finish_failure(error_code::conflict, "workflow run event sequence changed");
  if ((**run).status_ != run_status::waiting_user || (**run).control_intent_)
    return finish_failure(error_code::invalid_state, "interaction owning run is not eligible for answer release");
  const auto terminal_sequence = (**run).last_event_sequence_ + 1U;
  statement  update_interaction;
  if (auto prepared = update_interaction.prepare(connection, R"sql(
UPDATE interactions
SET status = 'answered', response_json = ?1, response_sha256 = ?2,
    terminal_event_sequence = ?3, resolved_at = ?4
WHERE id = ?5 AND status = 'pending'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update_interaction.get(), 1, request.response_json_, "bind interaction response");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, update_interaction.get(), 2, request.response_sha256_, "bind interaction response hash");
      !bound)
    return std::unexpected(std::move(bound.error()));
  const auto sequence = sqlite_integer(terminal_sequence, "interaction answered sequence");
  if (!sequence || sqlite3_bind_int64(update_interaction.get(), 3, *sequence) != SQLITE_OK ||
      sqlite3_bind_int64(update_interaction.get(), 4, to_milliseconds(request.answered_at_)) != SQLITE_OK ||
      bind_text(connection, update_interaction.get(), 5, (**target).id_, "bind answered interaction").has_value() == false ||
      sqlite3_step(update_interaction.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "interaction changed during answer"));
  (**target).status_                  = interaction_status::answered;
  (**target).response_json_           = request.response_json_;
  (**target).response_sha256_         = request.response_sha256_;
  (**target).terminal_event_sequence_ = terminal_sequence;
  (**target).resolved_at_             = request.answered_at_;
  if (auto event = append_interaction_event(connection, **target, request.event_id_, "interaction.answered",
                                            request.correlation_id_, request.answered_at_, terminal_sequence);
      !event)
    return std::unexpected(std::move(event.error()));
  statement update_run;
  if (auto prepared = update_run.prepare(connection, R"sql(
UPDATE workflow_runs SET status = 'runnable', updated_at = ?1
WHERE id = ?2 AND status = 'waiting_user' AND control_intent IS NULL
  AND last_event_sequence = ?3
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(update_run.get(), 1, to_milliseconds(request.answered_at_)) != SQLITE_OK ||
      bind_text(connection, update_run.get(), 2, (**target).run_id_, "bind interaction released run").has_value() == false ||
      sqlite3_bind_int64(update_run.get(), 3, *sequence) != SQLITE_OK || sqlite3_step(update_run.get()) != SQLITE_DONE ||
      sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "workflow run changed during interaction answer"));
  if (auto completed =
          complete_ledger(connection, ledger->row_id, "centurion.store.InteractionAnswer", (**target).id_, request.answered_at_);
      !completed)
    return std::unexpected(std::move(completed.error()));
  if (auto committed = transaction.commit("commit interaction answer"); !committed)
    return std::unexpected(std::move(committed.error()));
  event_hook hook;
  {
    std::scoped_lock lock(_hook_mutex);
    hook = _hook;
  }
  if (hook)
    hook((**target).run_id_, terminal_sequence);
  return interaction_answer_result{.value_              = std::move(**target),
                                   .run_event_sequence_ = terminal_sequence,
                                   .replayed_           = false,
                                   .achieved_state_     = false,
                                   .released_           = true};
}

auto interaction_repository::expire_due(timestamp now, std::size_t limit, interaction_event_factory event_factory)
    -> std::expected<std::vector<interaction>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot expire interactions in a closed database"));
  if (limit == 0U || limit > 100U || !event_factory)
    return std::unexpected(error(error_code::invalid_data, "interaction expiry request is invalid or exceeds its bound"));
  auto*     connection = _database->_impl->connection;
  statement due;
  if (auto prepared = due.prepare(connection, R"sql(
SELECT id FROM interactions
WHERE status = 'pending' AND expires_at IS NOT NULL AND expires_at <= ?1
ORDER BY expires_at, id
LIMIT ?2
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(due.get(), 1, to_milliseconds(now)) != SQLITE_OK ||
      sqlite3_bind_int64(due.get(), 2, static_cast<std::int64_t>(limit)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind due interaction scan"));
  std::vector<std::string> due_ids;
  while (true) {
    const auto step = sqlite3_step(due.get());
    if (step == SQLITE_DONE)
      break;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read due interactions"));
    auto id = required_text(due.get(), 0, "interactions.id");
    if (!id)
      return std::unexpected(std::move(id.error()));
    due_ids.push_back(std::move(*id));
  }
  std::vector<interaction> expired;
  for (const auto& id : due_ids) {
    writer_transaction transaction(connection);
    if (auto begun = transaction.begin("begin interaction expiry"); !begun)
      return std::unexpected(std::move(begun.error()));
    auto value = find_interaction(connection, id);
    if (!value)
      return std::unexpected(std::move(value.error()));
    if (!*value || (**value).status_ != interaction_status::pending || !(**value).expires_at_ || *(**value).expires_at_ > now) {
      if (auto committed = transaction.commit("commit skipped interaction expiry"); !committed)
        return std::unexpected(std::move(committed.error()));
      continue;
    }
    workflow_repository workflows(*_database);
    auto                run = workflows.run((**value).run_id_);
    if (!run || !*run)
      return std::unexpected(run ? error(error_code::sqlite, "interaction owning run is missing") : std::move(run.error()));
    const auto paused_by_control = (**run).control_intent_ == run_control_intent::pause && !is_terminal((**run).status_);
    if (!((**run).status_ == run_status::waiting_user && !(**run).control_intent_) && !paused_by_control)
      return std::unexpected(error(error_code::invalid_state, "pending interaction owning run is not recoverable"));
    const auto terminal_sequence = (**run).last_event_sequence_ + 1U;
    statement  update;
    if (auto prepared = update.prepare(connection, R"sql(
UPDATE interactions
SET status = 'expired', terminal_event_sequence = ?1, resolved_at = ?2
WHERE id = ?3 AND status = 'pending' AND expires_at IS NOT NULL AND expires_at <= ?2
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    auto sequence = sqlite_integer(terminal_sequence, "expired interaction sequence");
    if (!sequence || sqlite3_bind_int64(update.get(), 1, *sequence) != SQLITE_OK ||
        sqlite3_bind_int64(update.get(), 2, to_milliseconds(now)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind expired interaction values"));
    if (auto bound = bind_text(connection, update.get(), 3, id, "bind expired interaction"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
      return std::unexpected(error(error_code::conflict, "interaction changed during expiry"));
    (**value).status_                  = interaction_status::expired;
    (**value).terminal_event_sequence_ = terminal_sequence;
    (**value).resolved_at_             = now;
    auto event_id                      = event_factory(**value, "interaction.expired");
    if (!event_id)
      return std::unexpected(std::move(event_id.error()));
    if (auto event = append_interaction_event(connection, **value, *event_id, "interaction.expired", (**value).run_id_, now,
                                              terminal_sequence);
        !event)
      return std::unexpected(std::move(event.error()));
    if (!paused_by_control) {
      statement release;
      if (auto prepared = release.prepare(connection, R"sql(
UPDATE workflow_runs SET status = 'runnable', updated_at = ?1
WHERE id = ?2 AND status = 'waiting_user' AND control_intent IS NULL
  AND last_event_sequence = ?3
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (sqlite3_bind_int64(release.get(), 1, to_milliseconds(now)) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind expired interaction release time"));
      if (auto bound = bind_text(connection, release.get(), 2, (**value).run_id_, "bind expired interaction run"); !bound)
        return std::unexpected(std::move(bound.error()));
      if (sqlite3_bind_int64(release.get(), 3, *sequence) != SQLITE_OK || sqlite3_step(release.get()) != SQLITE_DONE ||
          sqlite3_changes(connection) != 1)
        return std::unexpected(error(error_code::conflict, "workflow run changed during interaction expiry"));
    }
    if (auto committed = transaction.commit("commit interaction expiry"); !committed)
      return std::unexpected(std::move(committed.error()));
    event_hook hook;
    {
      std::scoped_lock lock(_hook_mutex);
      hook = _hook;
    }
    if (hook)
      hook((**value).run_id_, terminal_sequence);
    expired.push_back(std::move(**value));
  }
  return expired;
}

auto interaction_repository::pending_for_recovery(std::size_t limit) const -> std::expected<std::vector<interaction>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot recover interactions from a closed database"));
  if (limit == 0U || limit > 100U)
    return std::unexpected(error(error_code::invalid_data, "interaction recovery limit must be between one and 100"));
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, std::format(R"sql(
SELECT {}
FROM interactions
WHERE status = 'pending'
ORDER BY requested_at, id
LIMIT ?1
)sql",
                                                            interaction_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(query.get(), 1, static_cast<std::int64_t>(limit)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind pending interaction recovery limit"));
  std::vector<interaction> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      break;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read pending interaction recovery row"));
    auto value = read_interaction_row(query.get());
    if (!value)
      return std::unexpected(std::move(value.error()));
    result.push_back(std::move(*value));
  }
  for (const auto& value : result) {
    statement lineage;
    if (auto prepared = lineage.prepare(connection, R"sql(
SELECT count(*)
FROM workflow_events
WHERE run_id = ?1 AND sequence = ?2 AND interaction_id = ?3
  AND event_type = 'interaction.requested'
  AND command_key = ?4
  AND json_extract(payload_json, '$.interaction_id') = ?3
  AND json_extract(payload_json, '$.interaction_type') = ?5
  AND json_extract(payload_json, '$.spec_sha256') = ?6
  AND json_extract(payload_json, '$.schema_version') = 1
  AND json_type(payload_json, '$.response_sha256') = 'null'
  AND json_extract(payload_json, '$.expires_at') IS ?7
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, lineage.get(), 1, value.run_id_, "bind recovered interaction run"); !bound)
      return std::unexpected(std::move(bound.error()));
    auto sequence = sqlite_integer(value.requested_event_sequence_, "recovered interaction sequence");
    if (!sequence || sqlite3_bind_int64(lineage.get(), 2, *sequence) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind recovered interaction sequence"));
    if (auto bound = bind_text(connection, lineage.get(), 3, value.id_, "bind recovered interaction id"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, lineage.get(), 4, value.command_key_, "bind recovered interaction command"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound =
            bind_text(connection, lineage.get(), 5, interaction_type_name(value.type_), "bind recovered interaction type");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, lineage.get(), 6, value.spec_sha256_, "bind recovered interaction hash"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (value.expires_at_) {
      if (sqlite3_bind_int64(lineage.get(), 7, to_milliseconds(*value.expires_at_)) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind recovered interaction expiry"));
    } else if (sqlite3_bind_null(lineage.get(), 7) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind recovered interaction null expiry"));
    }
    if (sqlite3_step(lineage.get()) != SQLITE_ROW || sqlite3_column_int64(lineage.get(), 0) != 1)
      return std::unexpected(error(error_code::invalid_state, "pending interaction event lineage is inconsistent"));
    workflow_repository workflows(*_database);
    auto                run = workflows.run(value.run_id_);
    if (!run || !*run)
      return std::unexpected(run ? error(error_code::invalid_state, "pending interaction owning run is missing")
                                 : std::move(run.error()));
    const auto waiting = (**run).status_ == run_status::waiting_user && !(**run).control_intent_;
    const auto paused  = (**run).control_intent_ == run_control_intent::pause && !is_terminal((**run).status_);
    if (!waiting && !paused)
      return std::unexpected(error(error_code::invalid_state, "pending interaction owning run projection is inconsistent"));
  }
  return result;
}

auto interaction_repository::clear_event_hook() noexcept -> void {
  std::scoped_lock lock(_hook_mutex);
  _hook = {};
}

console_repository::console_repository(database& target) noexcept : _database(&target) {
}

auto console_repository::session(std::string_view principal, std::string_view id) const
    -> std::expected<std::optional<console_session>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a console session from a closed database"));
  }
  return find_console_session(_database->_impl->connection, principal, id);
}

auto console_repository::turn_for_entry(std::string_view entry_id) const -> std::expected<std::optional<console_turn>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot hydrate a console entry from a closed database"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(
          connection,
          std::format(
              "SELECT {} FROM console_turns WHERE input_entry_id = ?1 OR response_entry_id = ?1 OR terminal_notice_entry_id = ?1",
              console_turn_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, entry_id, "bind hydrated console entry id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<console_turn>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "hydrate console entry turn"));
  }
  auto result = read_console_turn_row(query.get());
  if (!result) {
    return std::unexpected(std::move(result.error()));
  }
  return std::optional<console_turn>{std::move(*result)};
}

auto console_repository::run_links_for_entry(std::string_view entry_id) const
    -> std::expected<std::vector<console_run_link>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot hydrate console run links from a closed database"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT links.console_session_id, links.run_id, links.source_entry_id, links.relationship, links.created_at
FROM console_run_links AS links
LEFT JOIN console_turns AS turns ON turns.run_id = links.run_id
WHERE links.source_entry_id = ?1 OR turns.response_entry_id = ?1 OR turns.terminal_notice_entry_id = ?1
ORDER BY links.created_at, links.run_id
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, entry_id, "bind hydrated console link source"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<console_run_link> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return result;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "hydrate console entry run links"));
    }
    auto session  = required_text(query.get(), 0, "console_run_links.console_session_id");
    auto run      = required_text(query.get(), 1, "console_run_links.run_id");
    auto source   = required_text(query.get(), 2, "console_run_links.source_entry_id");
    auto relation = required_text(query.get(), 3, "console_run_links.relationship");
    if (!session || !run || !source || !relation) {
      return std::unexpected(error(error_code::sqlite, "console run link row is malformed"));
    }
    const auto relationship = *relation == "chat_turn"          ? console_run_relationship::chat_turn
                              : *relation == "workflow_command" ? console_run_relationship::workflow_command
                                                                : console_run_relationship::chat_turn;
    if (*relation != "chat_turn" && *relation != "workflow_command") {
      return std::unexpected(error(error_code::sqlite, "console run link relationship is invalid"));
    }
    result.push_back({.console_session_id_ = std::move(*session),
                      .run_id_             = std::move(*run),
                      .source_entry_id_    = std::move(*source),
                      .relationship_       = relationship,
                      .created_at_         = from_milliseconds(sqlite3_column_int64(query.get(), 4))});
  }
}

auto console_repository::linked_run(std::string_view principal, std::string_view session_id, std::string_view run_id) const
    -> std::expected<std::optional<console_linked_run>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot query a linked run from a closed database"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT runs.id, runs.definition_id, runs.parent_run_id, runs.root_run_id, runs.status,
       runs.auto_resume, runs.last_event_sequence, runs.started_at, runs.completed_at,
       runs.created_at, runs.updated_at
FROM console_sessions AS sessions
JOIN console_run_links AS links ON links.console_session_id = sessions.id
JOIN workflow_runs AS runs ON runs.id = links.run_id
WHERE sessions.owner_principal = ?1 AND sessions.id = ?2 AND links.run_id = ?3
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, principal, "bind linked run principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, session_id, "bind linked run console"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 3, run_id, "bind linked run id"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<console_linked_run>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "query linked run"));
  auto result = read_console_linked_run_row(query.get());
  if (!result)
    return std::unexpected(std::move(result.error()));
  return std::optional<console_linked_run>{std::move(*result)};
}

auto console_repository::authorizes_workspace(std::string_view principal, std::string_view session_id, std::string_view run_id,
                                              std::string_view workspace_id) const -> std::expected<bool, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot authorize a workspace in a closed database"));
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT EXISTS (
  SELECT 1
  FROM console_sessions AS sessions
  JOIN console_run_links AS links ON links.console_session_id = sessions.id
  WHERE sessions.owner_principal = ?1
    AND sessions.id = ?2
    AND links.run_id = ?3
    AND (
      EXISTS (
        SELECT 1
        FROM workspaces
        WHERE workspaces.id = ?4 AND workspaces.run_id = links.run_id
      )
      OR EXISTS (
        SELECT 1
        FROM console_session_workspaces AS selection
        WHERE selection.console_session_id = sessions.id
          AND selection.workspace_id = ?4
          AND selection.released_at IS NULL
      )
    )
)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array bindings{
      std::tuple{1, principal, std::string_view("bind workspace authority principal")},
      std::tuple{2, session_id, std::string_view("bind workspace authority console")},
      std::tuple{3, run_id, std::string_view("bind workspace authority run")},
      std::tuple{4, workspace_id, std::string_view("bind workspace authority workspace")},
  };
  for (const auto& [index, value, context] : bindings)
    if (auto bound = bind_text(connection, query.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "query workspace authority"));
  return sqlite3_column_int64(query.get(), 0) != 0;
}

auto console_repository::run_lineage(std::string_view principal, std::string_view run_id) const
    -> std::expected<console_run_lineage, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot query run console lineage from a closed database"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  // One pass over the run's links: `linked` counts every claiming console and
  // `owned` counts only the caller's, so an unlinked run and a foreign run are
  // distinguishable to the caller of this repository (never to the RPC peer).
  if (auto prepared = query.prepare(connection, R"sql(
SELECT COUNT(*), COALESCE(SUM(sessions.owner_principal = ?1), 0)
FROM console_run_links AS links
JOIN console_sessions AS sessions ON sessions.id = links.console_session_id
WHERE links.run_id = ?2
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, principal, "bind run lineage principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, run_id, "bind run lineage run id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "query run console lineage"));
  return console_run_lineage{.linked_ = sqlite3_column_int64(query.get(), 0) > 0,
                             .owned_  = sqlite3_column_int64(query.get(), 1) > 0};
}

auto console_repository::linked_runs_page(std::string_view principal, std::string_view session_id,
                                          std::optional<std::string_view> after_run_id, std::size_t limit) const
    -> std::expected<std::vector<console_linked_run>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot query linked runs from a closed database"));
  }
  if (limit == 0U || limit > 101U) {
    return std::unexpected(error(error_code::invalid_data, "linked run page limit must be between one and 101"));
  }
  auto*                       connection = _database->_impl->connection;
  std::optional<std::int64_t> boundary_created_at;
  if (after_run_id) {
    statement boundary;
    if (auto prepared = boundary.prepare(connection, R"sql(
SELECT links.created_at
FROM console_sessions AS sessions
JOIN console_run_links AS links ON links.console_session_id = sessions.id
WHERE sessions.owner_principal = ?1 AND sessions.id = ?2 AND links.run_id = ?3
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, boundary.get(), 1, principal, "bind linked run cursor principal"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, boundary.get(), 2, session_id, "bind linked run cursor console"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, boundary.get(), 3, *after_run_id, "bind linked run cursor"); !bound)
      return std::unexpected(std::move(bound.error()));
    const auto step = sqlite3_step(boundary.get());
    if (step == SQLITE_DONE)
      return std::unexpected(error(error_code::invalid_data, "linked run page cursor is invalid"));
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "resolve linked run page cursor"));
    boundary_created_at = sqlite3_column_int64(boundary.get(), 0);
  }

  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT runs.id, runs.definition_id, runs.parent_run_id, runs.root_run_id, runs.status,
       runs.auto_resume, runs.last_event_sequence, runs.started_at, runs.completed_at,
       runs.created_at, runs.updated_at
FROM console_sessions AS sessions
JOIN console_run_links AS links ON links.console_session_id = sessions.id
JOIN workflow_runs AS runs ON runs.id = links.run_id
WHERE sessions.owner_principal = ?1 AND sessions.id = ?2
  AND (?3 IS NULL OR links.created_at > ?3 OR (links.created_at = ?3 AND links.run_id > ?4))
ORDER BY links.created_at, links.run_id
LIMIT ?5
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, principal, "bind linked run page principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, session_id, "bind linked run page console"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (boundary_created_at) {
    sqlite3_bind_int64(query.get(), 3, *boundary_created_at);
    if (auto bound = bind_text(connection, query.get(), 4, *after_run_id, "bind linked run page boundary"); !bound)
      return std::unexpected(std::move(bound.error()));
  } else {
    sqlite3_bind_null(query.get(), 3);
    sqlite3_bind_null(query.get(), 4);
  }
  sqlite3_bind_int64(query.get(), 5, static_cast<sqlite3_int64>(limit));
  std::vector<console_linked_run> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      return result;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "query linked run page"));
    auto row = read_console_linked_run_row(query.get());
    if (!row)
      return std::unexpected(std::move(row.error()));
    result.push_back(std::move(*row));
  }
}

auto console_repository::create_session(const new_console_session& request, std::optional<rpc_request_identity> rpc_request)
    -> std::expected<console_session, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot create a console session in a closed database"));
  }
  if (request.owner_principal_.empty() || (rpc_request && rpc_request->principal_ != request.owner_principal_)) {
    return std::unexpected(error(error_code::invalid_data, "console session owner must match the authenticated principal"));
  }
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin console session creation"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  std::optional<ledger_admission> ledger;
  if (rpc_request) {
    auto admitted = admit_ledger(connection, *rpc_request, request.created_at_);
    if (!admitted) {
      return std::unexpected(std::move(admitted.error()));
    }
    ledger = std::move(*admitted);
    if (ledger->replay_ref) {
      auto replayed = find_console_session(connection, request.owner_principal_, *ledger->replay_ref);
      if (!replayed || !*replayed) {
        return std::unexpected(replayed ? error(error_code::sqlite, "ledger references a missing console session")
                                        : std::move(replayed.error()));
      }
      if (auto committed = transaction.commit("commit console session replay"); !committed) {
        return std::unexpected(std::move(committed.error()));
      }
      return std::move(**replayed);
    }
  }

  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO console_sessions
  (id, owner_principal, title, status, last_entry_sequence, created_at, updated_at)
VALUES (?1, ?2, ?3, 'open', 0, ?4, ?4)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, insert.get(), 1, request.id_, "bind console session id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, insert.get(), 2, request.owner_principal_, "bind console session owner"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, insert.get(), 3, request.title_, "bind console session title"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert.get(), 4, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert console session"));
  }
  statement default_selection;
  if (auto prepared = default_selection.prepare(connection, R"sql(
INSERT INTO console_model_selections (
  id, console_session_id, revision, mode, provider, model,
  selected_registry_entry_id, principal, rpc_request_id, created_at
) VALUES (?1, ?1, 1, 'auto', NULL, NULL, NULL, ?2, NULL, ?3)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, default_selection.get(), 1, request.id_, "bind default selection id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, default_selection.get(), 2, request.owner_principal_, "bind default selection owner");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(default_selection.get(), 3, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(default_selection.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert default console model selection"));
  if (ledger) {
    if (auto completed =
            complete_ledger(connection, ledger->row_id, "centurion.store.ConsoleSession", request.id_, request.created_at_);
        !completed) {
      return std::unexpected(std::move(completed.error()));
    }
  }
  auto created = find_console_session(connection, request.owner_principal_, request.id_);
  if (!created || !*created) {
    return std::unexpected(created ? error(error_code::sqlite, "created console session cannot be read")
                                   : std::move(created.error()));
  }
  auto result = std::move(**created);
  if (auto committed = transaction.commit("commit console session creation"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return result;
}

auto console_repository::sessions(std::string_view principal, bool include_closed) const
    -> std::expected<std::vector<console_session>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot list console sessions from a closed database"));
  }
  auto*      connection = _database->_impl->connection;
  statement  query;
  const auto sql = std::format("SELECT {} FROM console_sessions WHERE owner_principal = ?1 {} "
                               "ORDER BY updated_at DESC, id ASC",
                               console_session_columns, include_closed ? "" : "AND status = 'open'");
  if (auto prepared = query.prepare(connection, sql); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, principal, "bind console list principal"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  std::vector<console_session> result;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return result;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "list console sessions"));
    }
    auto record = read_console_session_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    result.push_back(std::move(*record));
  }
}

auto console_repository::sessions_page(std::string_view principal, bool include_open, bool include_closed, std::size_t offset,
                                       std::size_t limit) const -> std::expected<std::vector<console_session>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot list console sessions from a closed database"));
  }
  if ((!include_open && !include_closed) || limit == 0U || limit > 101U ||
      offset > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())) {
    return std::unexpected(error(error_code::invalid_data, "console session page parameters are invalid"));
  }
  const auto status_clause = include_open && include_closed ? std::string_view{}
                             : include_open                 ? std::string_view{"AND status = 'open'"}
                                                            : std::string_view{"AND status = 'closed'"};
  auto*      connection    = _database->_impl->connection;
  statement  query;
  const auto sql = std::format("SELECT {} FROM console_sessions WHERE owner_principal = ?1 {} "
                               "ORDER BY updated_at DESC, id ASC LIMIT ?2 OFFSET ?3",
                               console_session_columns, status_clause);
  if (auto prepared = query.prepare(connection, sql); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, principal, "bind console list principal"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(query.get(), 2, static_cast<std::int64_t>(limit)) != SQLITE_OK ||
      sqlite3_bind_int64(query.get(), 3, static_cast<std::int64_t>(offset)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind console page bounds"));
  }
  std::vector<console_session> result;
  result.reserve(limit);
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      return result;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "list console session page"));
    }
    auto record = read_console_session_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    result.push_back(std::move(*record));
  }
}

auto console_repository::close_session(std::string_view principal, std::string_view id, timestamp closed_at,
                                       std::optional<rpc_request_identity> rpc_request)
    -> std::expected<std::optional<console_session>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot close a console session in a closed database"));
  }
  if (rpc_request && rpc_request->principal_ != principal) {
    return std::unexpected(error(error_code::invalid_data, "console close principal does not match ledger principal"));
  }
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin console session close"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  std::optional<ledger_admission> ledger;
  if (rpc_request) {
    auto admitted = admit_ledger(connection, *rpc_request, closed_at);
    if (!admitted) {
      return std::unexpected(std::move(admitted.error()));
    }
    ledger = std::move(*admitted);
    if (ledger->replay_ref && *ledger->replay_ref != id) {
      return std::unexpected(error(error_code::conflict, "close replay references a different console session"));
    }
  }
  auto current = find_console_session(connection, principal, id);
  if (!current) {
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    return std::optional<console_session>{};
  }
  if ((**current).status_ == console_session_status::open) {
    statement update;
    if (auto prepared = update.prepare(connection, R"sql(
UPDATE console_sessions SET status = 'closed', closed_at = ?1, updated_at = ?1
WHERE id = ?2 AND owner_principal = ?3 AND status = 'open'
)sql");
        !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (sqlite3_bind_int64(update.get(), 1, to_milliseconds(closed_at)) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind console close time"));
    }
    if (auto bound = bind_text(connection, update.get(), 2, id, "bind console close id"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (auto bound = bind_text(connection, update.get(), 3, principal, "bind console close principal"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      return std::unexpected(constraint_error(connection, "close console session"));
    }
  }
  {
    statement release;
    if (auto prepared = release.prepare(connection, R"sql(
UPDATE console_session_workspaces
SET released_at = ?1, updated_at = ?1
WHERE console_session_id = ?2 AND released_at IS NULL
  AND NOT EXISTS (
    SELECT 1 FROM console_turns
    WHERE console_turns.console_session_id = console_session_workspaces.console_session_id
      AND console_turns.status IN ('accepted', 'running', 'waiting')
  )
)sql");
        !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (sqlite3_bind_int64(release.get(), 1, to_milliseconds(closed_at)) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind console workspace release time"));
    }
    if (auto bound = bind_text(connection, release.get(), 2, id, "bind console workspace release id"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(release.get()) != SQLITE_DONE) {
      return std::unexpected(constraint_error(connection, "release closed console workspace"));
    }
  }
  if (ledger && !ledger->replay_ref) {
    if (auto completed = complete_ledger(connection, ledger->row_id, "centurion.store.ConsoleSession", id, closed_at);
        !completed) {
      return std::unexpected(std::move(completed.error()));
    }
  }
  auto closed = find_console_session(connection, principal, id);
  if (!closed || !*closed) {
    return std::unexpected(closed ? error(error_code::sqlite, "closed console session cannot be read")
                                  : std::move(closed.error()));
  }
  auto result = std::move(**closed);
  if (auto committed = transaction.commit("commit console session close"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return std::optional<console_session>{std::move(result)};
}

auto console_repository::append_entry(std::string_view principal, const new_console_entry& request)
    -> std::expected<console_entry, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot append a console entry in a closed database"));
  }
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin console entry append"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto target = find_console_session(connection, principal, request.console_session_id_);
  if (!target) {
    return std::unexpected(std::move(target.error()));
  }
  if (!*target) {
    return std::unexpected(error(error_code::not_found, "console session does not exist"));
  }
  if ((request.kind_ == console_entry_kind::user_input || request.kind_ == console_entry_kind::command_request) &&
      (**target).status_ == console_session_status::closed) {
    return std::unexpected(error(error_code::invalid_state, "console session is closed"));
  }
  auto appended = insert_console_entry(connection, request, std::nullopt);
  if (!appended) {
    return std::unexpected(std::move(appended.error()));
  }
  auto result = std::move(*appended);
  if (auto committed = transaction.commit("commit console entry append"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return result;
}

auto console_repository::entry(std::string_view principal, std::string_view session_id, std::string_view entry_id) const
    -> std::expected<std::optional<console_entry>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot read a console entry from a closed database"));
  }
  auto target = find_console_session(_database->_impl->connection, principal, session_id);
  if (!target)
    return std::unexpected(std::move(target.error()));
  if (!*target)
    return std::optional<console_entry>{};
  auto found = find_console_entry(_database->_impl->connection, entry_id);
  if (!found)
    return std::unexpected(std::move(found.error()));
  if (!*found || (**found).console_session_id_ != session_id)
    return std::optional<console_entry>{};
  return found;
}

auto console_repository::link_run(std::string_view principal, const console_run_link& request)
    -> std::expected<console_run_link, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot link a console run in a closed database"));
  }
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin console run link"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto target = find_console_session(connection, principal, request.console_session_id_);
  if (!target) {
    return std::unexpected(std::move(target.error()));
  }
  if (!*target) {
    return std::unexpected(error(error_code::not_found, "console session does not exist"));
  }
  if ((**target).status_ == console_session_status::closed) {
    return std::unexpected(error(error_code::invalid_state, "console session is closed"));
  }
  {
    statement existing;
    if (auto prepared = existing.prepare(connection, R"sql(
SELECT console_session_id, source_entry_id, relationship, created_at
FROM console_run_links WHERE run_id = ?1
)sql");
        !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, existing.get(), 1, request.run_id_, "bind existing run-link run"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    const auto step = sqlite3_step(existing.get());
    if (step == SQLITE_ROW) {
      auto existing_session      = required_text(existing.get(), 0, "console_run_links.console_session_id");
      auto existing_source       = required_text(existing.get(), 1, "console_run_links.source_entry_id");
      auto existing_relationship = required_text(existing.get(), 2, "console_run_links.relationship");
      if (!existing_session || !existing_source || !existing_relationship) {
        return std::unexpected(error(error_code::sqlite, "console run link row is malformed"));
      }
      if (*existing_session != request.console_session_id_ || *existing_source != request.source_entry_id_ ||
          *existing_relationship != console_relationship_name(request.relationship_)) {
        return std::unexpected(error(error_code::conflict, "workflow run is already linked with different semantics"));
      }
      auto replayed        = request;
      replayed.created_at_ = from_milliseconds(sqlite3_column_int64(existing.get(), 3));
      if (auto committed = transaction.commit("commit console run-link replay"); !committed) {
        return std::unexpected(std::move(committed.error()));
      }
      return replayed;
    }
    if (step != SQLITE_DONE) {
      return std::unexpected(sqlite_error(connection, "read existing console run link"));
    }
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
VALUES (?1, ?2, ?3, ?4, ?5)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  const std::array values{
      std::tuple{1, std::string_view(request.console_session_id_), std::string_view("bind run-link session")},
      std::tuple{2, std::string_view(request.run_id_), std::string_view("bind run-link run")},
      std::tuple{3, std::string_view(request.source_entry_id_), std::string_view("bind run-link source")},
      std::tuple{4, console_relationship_name(request.relationship_), std::string_view("bind run-link relationship")},
  };
  for (const auto& [index, value, context] : values) {
    if (auto bound = bind_text(connection, insert.get(), index, value, context); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(insert.get(), 5, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert console run link"));
  }
  if (auto committed = transaction.commit("commit console run link"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return request;
}

auto console_repository::admit_turn(const console_turn_admission& request, const rpc_request_identity& rpc_request,
                                    const console_turn_routing_snapshot* routing_snapshot) -> std::expected<console_turn, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot admit a console turn in a closed database"));
  }
  if (request.principal_ != rpc_request.principal_ || request.input_entry_.kind_ != console_entry_kind::user_input ||
      request.input_entry_.console_session_id_.empty() || request.response_commit_key_.empty() ||
      request.terminal_notice_commit_key_.empty() || request.response_commit_key_ == request.terminal_notice_commit_key_ ||
      (routing_snapshot &&
       (routing_snapshot->turn_id_ != request.turn_id_ || !is_canonical_uuid_v7(routing_snapshot->id_) ||
        routing_snapshot->candidates_.empty() ||
        (routing_snapshot->selection_mode_ == console_model_selection_mode::pinned &&
         routing_snapshot->candidates_.size() != 1U) ||
        routing_snapshot->candidate_set_digest_ != console_turn_route_candidate_set_digest(routing_snapshot->candidates_)))) {
    return std::unexpected(error(error_code::invalid_data, "console turn admission identity is invalid"));
  }
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin console turn admission"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto ledger = admit_ledger(connection, rpc_request, request.input_entry_.created_at_);
  if (!ledger) {
    return std::unexpected(std::move(ledger.error()));
  }
  if (ledger->replay_ref) {
    auto replayed = find_console_turn(connection, *ledger->replay_ref);
    if (!replayed || !*replayed) {
      return std::unexpected(replayed ? error(error_code::sqlite, "ledger references a missing console turn")
                                      : std::move(replayed.error()));
    }
    if ((**replayed).console_session_id_ != request.input_entry_.console_session_id_) {
      return std::unexpected(error(error_code::conflict, "turn replay belongs to a different console session"));
    }
    if (auto committed = transaction.commit("commit console turn replay"); !committed) {
      return std::unexpected(std::move(committed.error()));
    }
    return std::move(**replayed);
  }
  auto target = find_console_session(connection, request.principal_, request.input_entry_.console_session_id_);
  if (!target) {
    return std::unexpected(std::move(target.error()));
  }
  if (!*target) {
    return std::unexpected(error(error_code::not_found, "console session does not exist"));
  }
  if ((**target).status_ == console_session_status::closed) {
    return std::unexpected(error(error_code::invalid_state, "console session is closed"));
  }
  auto input = insert_console_entry(connection, request.input_entry_, ledger->row_id);
  if (!input) {
    return std::unexpected(std::move(input.error()));
  }
  if (auto run = insert_root_run(connection, request.run_); !run) {
    return std::unexpected(std::move(run.error()));
  }
  statement link;
  if (auto prepared = link.prepare(connection, R"sql(
INSERT INTO console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
VALUES (?1, ?2, ?3, 'chat_turn', ?4)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, link.get(), 1, request.input_entry_.console_session_id_, "bind turn-link session");
      !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, link.get(), 2, request.run_.id_, "bind turn-link run"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, link.get(), 3, request.input_entry_.id_, "bind turn-link source"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(link.get(), 4, to_milliseconds(request.input_entry_.created_at_)) != SQLITE_OK ||
      sqlite3_step(link.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert chat-turn run link"));
  }

  statement turn;
  if (auto prepared = turn.prepare(connection, R"sql(
INSERT INTO console_turns
  (id, console_session_id, input_entry_id, run_id, response_commit_key,
   terminal_notice_commit_key, status, created_at, updated_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, 'accepted', ?7, ?7)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  const std::array values{
      std::tuple{1, std::string_view(request.turn_id_), std::string_view("bind console turn id")},
      std::tuple{2, std::string_view(request.input_entry_.console_session_id_), std::string_view("bind console turn session")},
      std::tuple{3, std::string_view(request.input_entry_.id_), std::string_view("bind console turn input")},
      std::tuple{4, std::string_view(request.run_.id_), std::string_view("bind console turn run")},
      std::tuple{5, std::string_view(request.response_commit_key_), std::string_view("bind console response key")},
      std::tuple{6, std::string_view(request.terminal_notice_commit_key_), std::string_view("bind console notice key")},
  };
  for (const auto& [index, value, context] : values) {
    if (auto bound = bind_text(connection, turn.get(), index, value, context); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_bind_int64(turn.get(), 7, to_milliseconds(request.input_entry_.created_at_)) != SQLITE_OK ||
      sqlite3_step(turn.get()) != SQLITE_DONE) {
    if (sqlite3_extended_errcode(connection) == SQLITE_CONSTRAINT_UNIQUE) {
      return std::unexpected(error(error_code::conflict, "console session already has an active turn"));
    }
    return std::unexpected(constraint_error(connection, "insert console turn"));
  }
  if (routing_snapshot) {
    for (std::size_t index = 0; index < routing_snapshot->candidates_.size(); ++index) {
      if (routing_snapshot->candidates_[index].ordinal_ != index + 1U)
        return std::unexpected(error(error_code::invalid_data, "turn routing candidate ordinals must be gap-free"));
    }
    statement authority;
    if (auto prepared = authority.prepare(connection, R"sql(
SELECT 1
FROM console_model_selections AS selections
INNER JOIN model_route_generations AS generations ON generations.id = ?5 AND generations.active = 1
WHERE selections.id = ?1 AND selections.console_session_id = ?2
  AND selections.revision = ?3 AND selections.mode = ?4
  AND selections.revision = (
    SELECT max(latest.revision) FROM console_model_selections AS latest
    WHERE latest.console_session_id = ?2
  )
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    for (const auto& [index, value] :
         std::array{std::pair{1, std::string_view(routing_snapshot->selection_id_)},
                    std::pair{2, std::string_view(request.input_entry_.console_session_id_)},
                    std::pair{4, routing_snapshot->selection_mode_ == console_model_selection_mode::automatic
                                     ? std::string_view("auto")
                                     : std::string_view("pinned")},
                    std::pair{5, std::string_view(routing_snapshot->route_generation_id_)}}) {
      if (auto bound = bind_text(connection, authority.get(), index, value, "bind routing admission authority"); !bound)
        return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(authority.get(), 3, static_cast<sqlite3_int64>(routing_snapshot->selection_revision_)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind routing selection revision"));
    if (sqlite3_step(authority.get()) != SQLITE_ROW)
      return std::unexpected(
          error(error_code::conflict, "console selection or active route generation changed during admission"));

    statement snapshot_insert;
    if (auto prepared = snapshot_insert.prepare(connection, R"sql(
INSERT INTO console_turn_routing_snapshots (
 id, turn_id, selection_id, selection_revision, selection_mode, route_generation_id,
 routing_policy_version, candidate_set_digest, candidate_count, created_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    for (const auto& [index, value] :
         std::array{std::pair{1, std::string_view(routing_snapshot->id_)}, std::pair{2, std::string_view(request.turn_id_)},
                    std::pair{3, std::string_view(routing_snapshot->selection_id_)},
                    std::pair{5, routing_snapshot->selection_mode_ == console_model_selection_mode::automatic
                                     ? std::string_view("auto")
                                     : std::string_view("pinned")},
                    std::pair{6, std::string_view(routing_snapshot->route_generation_id_)},
                    std::pair{7, std::string_view(routing_snapshot->routing_policy_version_)},
                    std::pair{8, std::string_view(routing_snapshot->candidate_set_digest_)}}) {
      if (auto bound = bind_text(connection, snapshot_insert.get(), index, value, "bind admitted routing snapshot"); !bound)
        return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(snapshot_insert.get(), 4, static_cast<sqlite3_int64>(routing_snapshot->selection_revision_)) !=
            SQLITE_OK ||
        sqlite3_bind_int64(snapshot_insert.get(), 9, static_cast<sqlite3_int64>(routing_snapshot->candidates_.size())) !=
            SQLITE_OK ||
        sqlite3_bind_int64(snapshot_insert.get(), 10, to_milliseconds(routing_snapshot->created_at_)) != SQLITE_OK ||
        sqlite3_step(snapshot_insert.get()) != SQLITE_DONE)
      return std::unexpected(constraint_error(connection, "insert admitted routing snapshot"));

    statement candidate_insert;
    if (auto prepared = candidate_insert.prepare(connection, R"sql(
INSERT INTO console_turn_route_candidates (
 routing_snapshot_id, ordinal, qualified_route_generation_id, qualified_route_ordinal,
 registry_entry_id, provider, model, endpoint_adapter, registry_entry_version,
 registry_generation, discovery_snapshot_id, qualification_hash
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    for (const auto& candidate : routing_snapshot->candidates_) {
      sqlite3_reset(candidate_insert.get());
      sqlite3_clear_bindings(candidate_insert.get());
      for (const auto& [index, value] : std::array{
               std::pair{1, std::string_view(routing_snapshot->id_)},
               std::pair{3, std::string_view(candidate.qualified_generation_id_)},
               std::pair{5, std::string_view(candidate.registry_entry_id_)}, std::pair{6, std::string_view(candidate.provider_)},
               std::pair{7, std::string_view(candidate.model_)}, std::pair{8, std::string_view(candidate.endpoint_adapter_)},
               std::pair{9, std::string_view(candidate.registry_entry_version_)},
               std::pair{10, std::string_view(candidate.registry_generation_)},
               std::pair{11, std::string_view(candidate.discovery_snapshot_id_)},
               std::pair{12, std::string_view(candidate.qualification_hash_)}}) {
        if (auto bound = bind_text(connection, candidate_insert.get(), index, value, "bind admitted route candidate"); !bound)
          return std::unexpected(std::move(bound.error()));
      }
      if (sqlite3_bind_int64(candidate_insert.get(), 2, static_cast<sqlite3_int64>(candidate.ordinal_)) != SQLITE_OK ||
          sqlite3_bind_int64(candidate_insert.get(), 4, static_cast<sqlite3_int64>(candidate.qualified_route_ordinal_)) !=
              SQLITE_OK ||
          sqlite3_step(candidate_insert.get()) != SQLITE_DONE)
        return std::unexpected(constraint_error(connection, "insert admitted route candidate"));
    }
  }
  if (auto completed = complete_ledger(connection, ledger->row_id, "centurion.store.ConsoleTurn", request.turn_id_,
                                       request.input_entry_.created_at_);
      !completed) {
    return std::unexpected(std::move(completed.error()));
  }
  auto created = find_console_turn(connection, request.turn_id_);
  if (!created || !*created) {
    return std::unexpected(created ? error(error_code::sqlite, "created console turn cannot be read")
                                   : std::move(created.error()));
  }
  auto result = std::move(**created);
  if (auto committed = transaction.commit("commit console turn admission"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return result;
}

auto console_repository::replay_turn(const rpc_request_identity& rpc_request, std::string_view console_session_id) const
    -> std::expected<std::optional<console_turn>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot replay a console turn in a closed database"));
  }
  if (rpc_request.principal_.empty() || rpc_request.api_version_.empty() || rpc_request.service_.empty() ||
      rpc_request.method_.empty() || !is_canonical_uuid_v7(rpc_request.request_id_) ||
      rpc_request.request_sha256_.size() != 64U || !std::ranges::all_of(rpc_request.request_sha256_, is_lower_hex) ||
      console_session_id.empty()) {
    return std::unexpected(error(error_code::invalid_data, "authenticated RPC operation identity is invalid"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT api_version, service, method, request_sha256, status, response_ref, error_code, error_message
FROM rpc_requests WHERE principal = ?1 AND request_id = ?2
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, rpc_request.principal_, "bind ledger principal"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 2, rpc_request.request_id_, "bind ledger request id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::optional<console_turn>{};
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read durable RPC request"));
  }
  auto api     = required_text(query.get(), 0, "rpc_requests.api_version");
  auto service = required_text(query.get(), 1, "rpc_requests.service");
  auto method  = required_text(query.get(), 2, "rpc_requests.method");
  auto hash    = required_text(query.get(), 3, "rpc_requests.request_sha256");
  auto status  = required_text(query.get(), 4, "rpc_requests.status");
  if (!api || !service || !method || !hash || !status) {
    return std::unexpected(error(error_code::sqlite, "durable RPC request row is malformed"));
  }
  if (*api != rpc_request.api_version_ || *service != rpc_request.service_ || *method != rpc_request.method_ ||
      *hash != rpc_request.request_sha256_) {
    return std::unexpected(error(error_code::conflict, "request_id was already used for a different operation"));
  }
  if (*status == "failed") {
    auto code    = required_text(query.get(), 6, "rpc_requests.error_code");
    auto message = required_text(query.get(), 7, "rpc_requests.error_message");
    if (!code || !message) {
      return std::unexpected(error(error_code::sqlite, "durable RPC failure outcome is malformed"));
    }
    return std::unexpected(error(error_code::invalid_state, std::format("{}\n{}", *code, *message)));
  }
  if (*status != "completed") {
    return std::unexpected(error(error_code::invalid_state, "durable RPC request outcome is not replayable"));
  }
  auto response = required_text(query.get(), 5, "rpc_requests.response_ref");
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  auto replayed = find_console_turn(connection, *response);
  if (!replayed || !*replayed) {
    return std::unexpected(replayed ? error(error_code::sqlite, "ledger references a missing console turn")
                                    : std::move(replayed.error()));
  }
  if ((**replayed).console_session_id_ != console_session_id) {
    return std::unexpected(error(error_code::conflict, "turn replay belongs to a different console session"));
  }
  return std::optional<console_turn>{std::move(**replayed)};
}

auto console_repository::admit_noop(std::string_view principal, std::string_view session_id, timestamp admitted_at,
                                    const rpc_request_identity& rpc_request) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot admit console input in a closed database"));
  }
  if (principal != rpc_request.principal_) {
    return std::unexpected(error(error_code::invalid_data, "console submission principal is invalid"));
  }
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin blank console submission"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto ledger = admit_ledger(connection, rpc_request, admitted_at);
  if (!ledger) {
    return std::unexpected(std::move(ledger.error()));
  }
  if (ledger->replay_ref) {
    if (*ledger->replay_ref != session_id) {
      return std::unexpected(error(error_code::conflict, "blank submission replay belongs to a different console session"));
    }
  } else {
    auto target = find_console_session(connection, principal, session_id);
    if (!target || !*target) {
      return std::unexpected(target ? error(error_code::not_found, "console session does not exist") : std::move(target.error()));
    }
    if ((**target).status_ == console_session_status::closed) {
      return std::unexpected(error(error_code::invalid_state, "console session is closed"));
    }
    if (auto completed = complete_ledger(connection, ledger->row_id, "centurion.store.ConsoleNoOp", session_id, admitted_at);
        !completed) {
      return std::unexpected(std::move(completed.error()));
    }
  }
  return transaction.commit("commit blank console submission");
}

auto console_repository::fail_request(const rpc_request_identity& rpc_request, const rpc_failure_outcome& failure,
                                      timestamp completed_at) -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot record a console failure in a closed database"));
  }
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin durable console failure"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto ledger = admit_ledger(connection, rpc_request, completed_at);
  if (!ledger) {
    return std::unexpected(std::move(ledger.error()));
  }
  if (ledger->replay_ref) {
    return std::unexpected(error(error_code::conflict, "request_id already has a successful durable outcome"));
  }
  if (auto failed = fail_ledger(connection, ledger->row_id, failure, completed_at); !failed) {
    return std::unexpected(std::move(failed.error()));
  }
  if (auto committed = transaction.commit("commit durable console failure"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return std::unexpected(error(error_code::invalid_state, std::format("{}\n{}", failure.error_code_, failure.error_message_)));
}

auto console_repository::admit_workflow(const console_workflow_admission& request, const rpc_request_identity& rpc_request)
    -> std::expected<console_workflow_admission_result, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot admit a console workflow in a closed database"));
  }
  if (request.principal_ != rpc_request.principal_ || request.request_entry_.kind_ != console_entry_kind::command_request ||
      request.result_entry_.kind_ != console_entry_kind::command_result ||
      request.request_entry_.console_session_id_ != request.result_entry_.console_session_id_) {
    return std::unexpected(error(error_code::invalid_data, "console workflow admission identity is invalid"));
  }
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin console workflow admission"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto ledger = admit_ledger(connection, rpc_request, request.request_entry_.created_at_);
  if (!ledger) {
    return std::unexpected(std::move(ledger.error()));
  }
  if (ledger->replay_ref) {
    auto replayed = workflow_admission_result(connection, *ledger->replay_ref);
    if (!replayed) {
      return std::unexpected(std::move(replayed.error()));
    }
    if (replayed->request_entry_.console_session_id_ != request.request_entry_.console_session_id_) {
      return std::unexpected(error(error_code::conflict, "workflow replay belongs to a different console session"));
    }
    if (auto committed = transaction.commit("commit console workflow replay"); !committed) {
      return std::unexpected(std::move(committed.error()));
    }
    return replayed;
  }
  auto target = find_console_session(connection, request.principal_, request.request_entry_.console_session_id_);
  if (!target || !*target) {
    return std::unexpected(target ? error(error_code::not_found, "console session does not exist") : std::move(target.error()));
  }
  if ((**target).status_ == console_session_status::closed) {
    return std::unexpected(error(error_code::invalid_state, "console session is closed"));
  }
  auto request_entry = insert_console_entry(connection, request.request_entry_, ledger->row_id);
  if (!request_entry) {
    return std::unexpected(std::move(request_entry.error()));
  }
  if (auto run = insert_root_run(connection, request.run_); !run) {
    return std::unexpected(std::move(run.error()));
  }
  statement link;
  if (auto prepared = link.prepare(connection, R"sql(
INSERT INTO console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
VALUES (?1, ?2, ?3, 'workflow_command', ?4)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, link.get(), 1, request.request_entry_.console_session_id_, "bind workflow-link session");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, link.get(), 2, request.run_.id_, "bind workflow-link run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, link.get(), 3, request.request_entry_.id_, "bind workflow-link source"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(link.get(), 4, to_milliseconds(request.request_entry_.created_at_)) != SQLITE_OK ||
      sqlite3_step(link.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert command workflow link"));
  }
  auto result_entry = insert_console_entry(connection, request.result_entry_, ledger->row_id);
  if (!result_entry) {
    return std::unexpected(std::move(result_entry.error()));
  }
  if (auto completed = complete_ledger(connection, ledger->row_id, "centurion.store.ConsoleWorkflowCommand", result_entry->id_,
                                       request.result_entry_.created_at_);
      !completed) {
    return std::unexpected(std::move(completed.error()));
  }
  auto result = workflow_admission_result(connection, result_entry->id_);
  if (!result) {
    return std::unexpected(std::move(result.error()));
  }
  if (auto committed = transaction.commit("commit console workflow admission"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return result;
}

auto console_repository::admit_command(const console_command_admission& request, const rpc_request_identity& rpc_request)
    -> std::expected<console_command_admission_result, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot admit a console command in a closed database"));
  }
  if (request.principal_ != rpc_request.principal_ || request.request_entry_.kind_ != console_entry_kind::command_request ||
      request.result_entry_.kind_ != console_entry_kind::command_result ||
      request.request_entry_.console_session_id_ != request.result_entry_.console_session_id_) {
    return std::unexpected(error(error_code::invalid_data, "console command admission identity is invalid"));
  }
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin console command admission"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto ledger = admit_ledger(connection, rpc_request, request.request_entry_.created_at_);
  if (!ledger) {
    return std::unexpected(std::move(ledger.error()));
  }
  if (ledger->replay_ref) {
    auto result_entry = find_console_entry(connection, *ledger->replay_ref);
    if (!result_entry || !*result_entry || !(**result_entry).rpc_request_id_) {
      return std::unexpected(result_entry ? error(error_code::sqlite, "ledger references a missing console command result")
                                          : std::move(result_entry.error()));
    }
    statement query;
    if (auto prepared = query.prepare(connection, std::format("SELECT {} FROM console_entries "
                                                              "WHERE rpc_request_id = ?1 AND kind = 'command_request'",
                                                              console_entry_columns));
        !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (sqlite3_bind_int64(query.get(), 1, *(**result_entry).rpc_request_id_) != SQLITE_OK ||
        sqlite3_step(query.get()) != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read replayed console command request"));
    }
    auto request_entry = read_console_entry_row(query.get());
    if (!request_entry) {
      return std::unexpected(std::move(request_entry.error()));
    }
    if (request_entry->console_session_id_ != request.request_entry_.console_session_id_ ||
        (**result_entry).console_session_id_ != request.request_entry_.console_session_id_) {
      return std::unexpected(error(error_code::conflict, "command replay belongs to a different console session"));
    }
    auto result =
        console_command_admission_result{.request_entry_ = std::move(*request_entry), .result_entry_ = std::move(**result_entry)};
    if (auto committed = transaction.commit("commit console command replay"); !committed) {
      return std::unexpected(std::move(committed.error()));
    }
    return result;
  }
  auto target = find_console_session(connection, request.principal_, request.request_entry_.console_session_id_);
  if (!target || !*target) {
    return std::unexpected(target ? error(error_code::not_found, "console session does not exist") : std::move(target.error()));
  }
  if ((**target).status_ == console_session_status::closed) {
    return std::unexpected(error(error_code::invalid_state, "console session is closed"));
  }
  auto request_entry = insert_console_entry(connection, request.request_entry_, ledger->row_id);
  if (!request_entry) {
    return std::unexpected(std::move(request_entry.error()));
  }
  auto result_entry = insert_console_entry(connection, request.result_entry_, ledger->row_id);
  if (!result_entry) {
    return std::unexpected(std::move(result_entry.error()));
  }
  if (auto completed = complete_ledger(connection, ledger->row_id, "centurion.store.ConsoleCommand", result_entry->id_,
                                       request.result_entry_.created_at_);
      !completed) {
    return std::unexpected(std::move(completed.error()));
  }
  auto result =
      console_command_admission_result{.request_entry_ = std::move(*request_entry), .result_entry_ = std::move(*result_entry)};
  if (auto committed = transaction.commit("commit console command admission"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return result;
}

auto console_repository::replay_command(const rpc_request_identity& rpc_request, std::string_view console_session_id) const
    -> std::expected<std::optional<console_command_admission_result>, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot replay a console command in a closed database"));
  }
  if (rpc_request.principal_.empty() || rpc_request.api_version_.empty() || rpc_request.service_.empty() ||
      rpc_request.method_.empty() || !is_canonical_uuid_v7(rpc_request.request_id_) ||
      rpc_request.request_sha256_.size() != 64U || !std::ranges::all_of(rpc_request.request_sha256_, is_lower_hex) ||
      console_session_id.empty()) {
    return std::unexpected(error(error_code::invalid_data, "authenticated RPC operation identity is invalid"));
  }
  auto*     connection = _database->_impl->connection;
  statement ledger;
  if (auto prepared = ledger.prepare(connection, R"sql(
SELECT id, api_version, service, method, request_sha256, status, response_ref, error_code, error_message
FROM rpc_requests WHERE principal = ?1 AND request_id = ?2
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, ledger.get(), 1, rpc_request.principal_, "bind ledger principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, ledger.get(), 2, rpc_request.request_id_, "bind ledger request id"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(ledger.get());
  if (step == SQLITE_DONE)
    return std::optional<console_command_admission_result>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read durable RPC request"));
  auto api     = required_text(ledger.get(), 1, "rpc_requests.api_version");
  auto service = required_text(ledger.get(), 2, "rpc_requests.service");
  auto method  = required_text(ledger.get(), 3, "rpc_requests.method");
  auto hash    = required_text(ledger.get(), 4, "rpc_requests.request_sha256");
  auto status  = required_text(ledger.get(), 5, "rpc_requests.status");
  if (!api || !service || !method || !hash || !status)
    return std::unexpected(error(error_code::sqlite, "durable RPC request row is malformed"));
  if (*api != rpc_request.api_version_ || *service != rpc_request.service_ || *method != rpc_request.method_ ||
      *hash != rpc_request.request_sha256_) {
    return std::unexpected(error(error_code::conflict, "request_id was already used for a different operation"));
  }
  if (*status == "failed") {
    auto code    = required_text(ledger.get(), 7, "rpc_requests.error_code");
    auto message = required_text(ledger.get(), 8, "rpc_requests.error_message");
    if (!code || !message)
      return std::unexpected(error(error_code::sqlite, "durable RPC failure outcome is malformed"));
    return std::unexpected(error(error_code::invalid_state, std::format("{}\n{}", *code, *message)));
  }
  if (*status != "completed")
    return std::unexpected(error(error_code::invalid_state, "durable RPC request outcome is not replayable"));
  auto response = required_text(ledger.get(), 6, "rpc_requests.response_ref");
  if (!response)
    return std::unexpected(std::move(response.error()));
  auto result_entry = find_console_entry(connection, *response);
  if (!result_entry || !*result_entry || !(**result_entry).rpc_request_id_)
    return std::unexpected(result_entry ? error(error_code::sqlite, "ledger references a missing console command result")
                                        : std::move(result_entry.error()));
  statement request;
  if (auto prepared = request.prepare(connection, std::format("SELECT {} FROM console_entries "
                                                              "WHERE rpc_request_id = ?1 AND kind = 'command_request'",
                                                              console_entry_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_bind_int64(request.get(), 1, *(**result_entry).rpc_request_id_) != SQLITE_OK ||
      sqlite3_step(request.get()) != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read replayed console command request"));
  }
  auto request_entry = read_console_entry_row(request.get());
  if (!request_entry)
    return std::unexpected(std::move(request_entry.error()));
  if (request_entry->console_session_id_ != console_session_id || (**result_entry).console_session_id_ != console_session_id)
    return std::unexpected(error(error_code::conflict, "command replay belongs to a different console session"));
  return std::optional<console_command_admission_result>{
      console_command_admission_result{.request_entry_ = std::move(*request_entry), .result_entry_ = std::move(**result_entry)}};
}

auto console_repository::commit_response(const console_response_commit& request) -> std::expected<console_turn, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot commit a console response in a closed database"));
  }
  if (request.response_.kind_ != console_entry_kind::assistant_output) {
    return std::unexpected(error(error_code::invalid_data, "console response must be an assistant_output entry"));
  }
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin console response commitment"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto current = find_console_turn(connection, request.turn_id_);
  if (!current) {
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    return std::unexpected(error(error_code::not_found, "console turn does not exist"));
  }
  auto& turn = **current;
  if (turn.run_id_ != request.run_id_ || turn.console_session_id_ != request.response_.console_session_id_ ||
      !request.response_.commit_key_ || *request.response_.commit_key_ != turn.response_commit_key_) {
    return std::unexpected(error(error_code::conflict, "console response does not match turn lineage or commit key"));
  }
  if (turn.status_ == console_turn_status::completed) {
    if (!turn.response_entry_id_) {
      return std::unexpected(error(error_code::sqlite, "completed console turn has no response entry"));
    }
    statement entry;
    if (auto prepared = entry.prepare(connection, "SELECT content_json FROM console_entries WHERE id = ?1"); !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, entry.get(), 1, *turn.response_entry_id_, "bind replayed response id"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(entry.get()) != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read replayed console response"));
    }
    auto content = required_text(entry.get(), 0, "console_entries.content_json");
    if (!content || *content != request.response_.content_json_) {
      return std::unexpected(error(error_code::conflict, "response commit key was already used for different content"));
    }
    if (auto committed = transaction.commit("commit console response replay"); !committed) {
      return std::unexpected(std::move(committed.error()));
    }
    return turn;
  }
  if (turn.status_ == console_turn_status::failed || turn.status_ == console_turn_status::cancelled) {
    return std::unexpected(error(error_code::conflict, "terminal console turn cannot accept a response"));
  }
  statement authoritative;
  if (auto prepared = authoritative.prepare(connection, "SELECT status FROM workflow_runs WHERE id = ?1"); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, authoritative.get(), 1, request.run_id_, "bind authoritative response run"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(authoritative.get()) != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read authoritative response run"));
  }
  const auto run_status_text = required_text(authoritative.get(), 0, "workflow_runs.status");
  if (!run_status_text) {
    return std::unexpected(std::move(run_status_text.error()));
  }
  auto run_state = parse_status(*run_status_text);
  if (!run_state) {
    return std::unexpected(std::move(run_state.error()));
  }
  if (is_terminal(*run_state)) {
    return std::unexpected(error(error_code::conflict, "terminal workflow run cannot commit an assistant response"));
  }
  auto response = insert_console_entry(connection, request.response_, std::nullopt);
  if (!response) {
    return std::unexpected(std::move(response.error()));
  }
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE console_turns
SET response_entry_id = ?1, status = 'completed', updated_at = ?2, completed_at = ?2
WHERE id = ?3 AND run_id = ?4 AND status IN ('accepted', 'running', 'waiting')
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, update.get(), 1, response->id_, "bind console response entry"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(request.completed_at_)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind console response completion time"));
  }
  if (auto bound = bind_text(connection, update.get(), 3, request.turn_id_, "bind console response turn"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, update.get(), 4, request.run_id_, "bind console response run"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    return std::unexpected(error(error_code::conflict, "console turn changed during response commitment"));
  }
  auto completed = find_console_turn(connection, request.turn_id_);
  if (!completed || !*completed) {
    return std::unexpected(completed ? error(error_code::sqlite, "completed console turn cannot be read")
                                     : std::move(completed.error()));
  }
  auto result = std::move(**completed);
  if (auto committed = transaction.commit("commit console response"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return result;
}

auto console_repository::commit_activity_response(const console_response_activity_commit& request)
    -> std::expected<console_response_activity_result, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot commit a console response in a closed database"));
  }
  if (request.response_.response_.kind_ != console_entry_kind::assistant_output || request.response_activity_id_.empty() ||
      request.agent_activity_id_.empty() || request.model_effect_id_.empty() || request.agent_result_json_.empty()) {
    return std::unexpected(error(error_code::invalid_data, "console response activity proof is invalid"));
  }
  const auto         accepted_content_sha256 = crypto::sha256_hex(request.response_.response_.content_json_);
  auto*              connection              = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin console response activity commitment"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  statement lineage;
  if (auto prepared = lineage.prepare(connection, R"sql(
SELECT response.run_id, response.command_key, response.activity_type, response.status,
       response.input_json, agent.run_id, agent.command_key, agent.activity_type,
       agent.status, agent.result_json, sessions.status, attempts.status, effects.kind, effects.content_sha256,
       json_extract(response.input_json, '$.agent_activity_id'),
       json_extract(response.input_json, '$.model_effect.record_id'),
       sessions.id, attempts.id,
       json_extract(response.input_json, '$.agent_session_id'),
       json_extract(response.input_json, '$.model_effect.attempt_id'),
       json_extract(response.input_json, '$.model_effect.content_sha256')
FROM activities response
JOIN activities agent ON agent.id = ?2
JOIN agent_sessions sessions ON sessions.activity_id = agent.id AND sessions.run_id = agent.run_id
JOIN model_attempts attempts ON attempts.session_id = sessions.id
JOIN model_effects effects ON effects.id = ?3 AND effects.attempt_id = attempts.id
WHERE response.id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, lineage.get(), 1, request.response_activity_id_, "bind response activity proof");
      !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, lineage.get(), 2, request.agent_activity_id_, "bind agent activity proof"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, lineage.get(), 3, request.model_effect_id_, "bind completed model effect proof");
      !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto lineage_step = sqlite3_step(lineage.get());
  if (lineage_step == SQLITE_DONE) {
    return std::unexpected(error(error_code::not_found, "console response activity lineage does not exist"));
  }
  if (lineage_step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read console response activity lineage"));
  }
  const auto response_run     = required_text(lineage.get(), 0, "response.run_id");
  const auto response_command = required_text(lineage.get(), 1, "response.command_key");
  const auto response_type    = required_text(lineage.get(), 2, "response.activity_type");
  const auto response_status  = required_text(lineage.get(), 3, "response.status");
  const auto response_input   = required_text(lineage.get(), 4, "response.input_json");
  const auto agent_run        = required_text(lineage.get(), 5, "agent.run_id");
  const auto agent_command    = required_text(lineage.get(), 6, "agent.command_key");
  const auto agent_type       = required_text(lineage.get(), 7, "agent.activity_type");
  const auto agent_status     = required_text(lineage.get(), 8, "agent.status");
  const auto agent_result     = optional_text(lineage.get(), 9);
  const auto session_status   = required_text(lineage.get(), 10, "agent_sessions.status");
  const auto attempt_status   = required_text(lineage.get(), 11, "model_attempts.status");
  const auto effect_kind      = required_text(lineage.get(), 12, "model_effects.kind");
  const auto effect_digest    = optional_text(lineage.get(), 13);
  const auto cited_agent      = required_text(lineage.get(), 14, "response.input_json.agent_activity_id");
  const auto cited_effect     = required_text(lineage.get(), 15, "response.input_json.model_effect.record_id");
  const auto session_id       = required_text(lineage.get(), 16, "agent_sessions.id");
  const auto attempt_id       = required_text(lineage.get(), 17, "model_attempts.id");
  const auto cited_session    = required_text(lineage.get(), 18, "response.input_json.agent_session_id");
  const auto cited_attempt    = required_text(lineage.get(), 19, "response.input_json.model_effect.attempt_id");
  const auto cited_digest     = required_text(lineage.get(), 20, "response.input_json.model_effect.content_sha256");
  if (!response_run || !response_command || !response_type || !response_status || !response_input || !agent_run ||
      !agent_command || !agent_type || !agent_status || !session_status || !attempt_status || !effect_kind || !cited_agent ||
      !cited_effect || !session_id || !attempt_id || !cited_session || !cited_attempt || !cited_digest) {
    return std::unexpected(error(error_code::sqlite, "console response activity lineage is malformed"));
  }
  if (*response_run != request.response_.run_id_ || *agent_run != request.response_.run_id_ ||
      *response_command != interactive_chat_response_command_key || *response_type != interactive_chat_response_activity_type ||
      *response_status != "running" || *response_input != request.agent_result_json_ ||
      *agent_command != interactive_chat_agent_command_key || *agent_type != interactive_chat_agent_activity_type ||
      *agent_status != "completed" || !agent_result || *agent_result != request.agent_result_json_ ||
      *session_status != "completed" || *attempt_status != "completed" || *effect_kind != "response_complete" ||
      *cited_agent != request.agent_activity_id_ || *cited_effect != request.model_effect_id_ || !effect_digest ||
      *effect_digest != accepted_content_sha256 || *cited_session != *session_id || *cited_attempt != *attempt_id ||
      *cited_digest != *effect_digest) {
    return std::unexpected(error(error_code::conflict, "console response activity lineage or completed agent result conflicts"));
  }

  auto current = find_console_turn(connection, request.response_.turn_id_);
  if (!current) {
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    return std::unexpected(error(error_code::not_found, "console turn does not exist"));
  }
  auto& turn = **current;
  if (turn.run_id_ != request.response_.run_id_ || turn.console_session_id_ != request.response_.response_.console_session_id_ ||
      !request.response_.response_.commit_key_ || *request.response_.response_.commit_key_ != turn.response_commit_key_) {
    return std::unexpected(error(error_code::conflict, "console response does not match turn lineage or commit key"));
  }
  std::optional<console_entry> response;
  if (turn.status_ == console_turn_status::completed) {
    if (!turn.response_entry_id_) {
      return std::unexpected(error(error_code::sqlite, "completed console turn has no response entry"));
    }
    auto replayed = find_console_entry(connection, *turn.response_entry_id_);
    if (!replayed || !*replayed) {
      return std::unexpected(replayed ? error(error_code::sqlite, "completed console response entry is missing")
                                      : std::move(replayed.error()));
    }
    if ((**replayed).content_json_ != request.response_.response_.content_json_) {
      return std::unexpected(error(error_code::conflict, "response commit key was already used for different content"));
    }
    response = std::move(**replayed);
  } else {
    if (turn.status_ == console_turn_status::failed || turn.status_ == console_turn_status::cancelled) {
      return std::unexpected(error(error_code::conflict, "terminal console turn cannot accept a response"));
    }
    statement authoritative;
    if (auto prepared = authoritative.prepare(connection, "SELECT status FROM workflow_runs WHERE id = ?1"); !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound =
            bind_text(connection, authoritative.get(), 1, request.response_.run_id_, "bind authoritative activity response run");
        !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(authoritative.get()) != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read authoritative activity response run"));
    }
    const auto run_status_text = required_text(authoritative.get(), 0, "workflow_runs.status");
    if (!run_status_text) {
      return std::unexpected(std::move(run_status_text.error()));
    }
    auto run_state = parse_status(*run_status_text);
    if (!run_state) {
      return std::unexpected(std::move(run_state.error()));
    }
    if (is_terminal(*run_state)) {
      return std::unexpected(error(error_code::conflict, "terminal workflow run cannot commit an assistant response"));
    }
    auto inserted = insert_console_entry(connection, request.response_.response_, std::nullopt);
    if (!inserted) {
      return std::unexpected(std::move(inserted.error()));
    }
    response = std::move(*inserted);
    statement update;
    if (auto prepared = update.prepare(connection, R"sql(
UPDATE console_turns
SET response_entry_id = ?1, status = 'completed', updated_at = ?2, completed_at = ?2
WHERE id = ?3 AND run_id = ?4 AND status IN ('accepted', 'running', 'waiting')
)sql");
        !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, update.get(), 1, response->id_, "bind activity response entry"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(request.response_.completed_at_)) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind activity response completion time"));
    }
    if (auto bound = bind_text(connection, update.get(), 3, request.response_.turn_id_, "bind activity response turn"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (auto bound = bind_text(connection, update.get(), 4, request.response_.run_id_, "bind activity response run"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      return std::unexpected(error(error_code::conflict, "console turn changed during response activity commitment"));
    }
    current = find_console_turn(connection, request.response_.turn_id_);
    if (!current || !*current) {
      return std::unexpected(current ? error(error_code::sqlite, "completed console turn cannot be read")
                                     : std::move(current.error()));
    }
  }
  auto result = console_response_activity_result{.turn_ = std::move(**current), .entry_ = std::move(*response)};
  if (auto committed = transaction.commit("commit console response activity"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return result;
}

auto console_repository::commit_terminal(const console_terminal_commit& request) -> std::expected<console_turn, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot commit a terminal console turn in a closed database"));
  }
  if (request.status_ != console_turn_status::failed && request.status_ != console_turn_status::cancelled) {
    return std::unexpected(error(error_code::invalid_data, "terminal console outcome must be failed or cancelled"));
  }
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin terminal console commitment"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  auto current = find_console_turn(connection, request.turn_id_);
  if (!current) {
    return std::unexpected(std::move(current.error()));
  }
  if (!*current) {
    return std::unexpected(error(error_code::not_found, "console turn does not exist"));
  }
  auto& turn = **current;
  if (turn.run_id_ != request.run_id_) {
    return std::unexpected(error(error_code::conflict, "terminal outcome does not match the turn run"));
  }
  statement authoritative;
  if (auto prepared = authoritative.prepare(connection, "SELECT status FROM workflow_runs WHERE id = ?1"); !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, authoritative.get(), 1, request.run_id_, "bind terminal authoritative run"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(authoritative.get()) != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read terminal authoritative run"));
  }
  const auto run_status_text = required_text(authoritative.get(), 0, "workflow_runs.status");
  if (!run_status_text) {
    return std::unexpected(std::move(run_status_text.error()));
  }
  auto run_state = parse_status(*run_status_text);
  if (!run_state) {
    return std::unexpected(std::move(run_state.error()));
  }
  const auto authoritative_status =
      *run_state == run_status::cancelled ? std::optional{console_turn_status::cancelled}
      : *run_state == run_status::completed || *run_state == run_status::failed || *run_state == run_status::nondeterministic
          ? std::optional{console_turn_status::failed}
          : std::nullopt;
  if (!authoritative_status || *authoritative_status != request.status_) {
    return std::unexpected(error(error_code::conflict, "terminal console outcome conflicts with authoritative run state"));
  }
  if (turn.status_ == console_turn_status::completed ||
      ((turn.status_ == console_turn_status::failed || turn.status_ == console_turn_status::cancelled) &&
       turn.status_ != request.status_)) {
    return std::unexpected(error(error_code::conflict, "console turn already has a different terminal outcome"));
  }
  if (turn.status_ == request.status_) {
    if (auto committed = transaction.commit("commit terminal console replay"); !committed) {
      return std::unexpected(std::move(committed.error()));
    }
    return turn;
  }
  std::optional<std::string> notice_id;
  if (request.notice_) {
    if (request.notice_->kind_ != console_entry_kind::daemon_notice ||
        request.notice_->console_session_id_ != turn.console_session_id_ || !request.notice_->commit_key_ ||
        *request.notice_->commit_key_ != turn.terminal_notice_commit_key_) {
      return std::unexpected(error(error_code::conflict, "terminal notice does not match turn lineage or commit key"));
    }
    auto notice = insert_console_entry(connection, *request.notice_, std::nullopt);
    if (!notice) {
      return std::unexpected(std::move(notice.error()));
    }
    notice_id = std::move(notice->id_);
  }
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE console_turns
SET terminal_notice_entry_id = ?1, status = ?2, updated_at = ?3, completed_at = ?3
WHERE id = ?4 AND run_id = ?5 AND status IN ('accepted', 'running', 'waiting')
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_optional_text(connection, update.get(), 1, notice_id, "bind terminal notice entry"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, update.get(), 2, console_turn_status_name(request.status_), "bind terminal status");
      !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(update.get(), 3, to_milliseconds(request.completed_at_)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind terminal console time"));
  }
  if (auto bound = bind_text(connection, update.get(), 4, request.turn_id_, "bind terminal console turn"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_text(connection, update.get(), 5, request.run_id_, "bind terminal console run"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
    return std::unexpected(error(error_code::conflict, "console turn changed during terminal commitment"));
  }
  auto completed = find_console_turn(connection, request.turn_id_);
  if (!completed || !*completed) {
    return std::unexpected(completed ? error(error_code::sqlite, "terminal console turn cannot be read")
                                     : std::move(completed.error()));
  }
  auto result = std::move(**completed);
  if (auto committed = transaction.commit("commit terminal console outcome"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return result;
}

auto console_repository::watch_page(std::string_view principal, std::string_view session_id, std::uint64_t after_sequence,
                                    std::size_t limit) const -> std::expected<console_watch_page, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot watch a console in a closed database"));
  }
  if (limit == 0 || limit > 1000) {
    return std::unexpected(error(error_code::invalid_data, "console watch page limit must be from one through 1000"));
  }
  auto* connection = _database->_impl->connection;
  auto  target     = find_console_session(connection, principal, session_id);
  if (!target) {
    return std::unexpected(std::move(target.error()));
  }
  if (!*target) {
    return std::unexpected(error(error_code::not_found, "console session does not exist"));
  }
  if (after_sequence > (**target).last_entry_sequence_) {
    return std::unexpected(error(error_code::invalid_data, "console cursor exceeds the committed session sequence"));
  }
  auto sql_limit = sqlite_integer(limit + 1U, "console watch page limit");
  if (!sql_limit) {
    return std::unexpected(std::move(sql_limit.error()));
  }
  auto sql_cursor = sqlite_integer(after_sequence, "console watch cursor");
  if (!sql_cursor) {
    return std::unexpected(std::move(sql_cursor.error()));
  }
  statement query;
  if (auto prepared = query.prepare(connection, std::format("SELECT {} FROM console_entries WHERE console_session_id = ?1 "
                                                            "AND sequence > ?2 ORDER BY sequence ASC LIMIT ?3",
                                                            console_entry_columns));
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, session_id, "bind console watch session"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(query.get(), 2, *sql_cursor) != SQLITE_OK ||
      sqlite3_bind_int64(query.get(), 3, *sql_limit) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind console watch cursor and limit"));
  }
  std::vector<console_entry> entries;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      break;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read console watch page"));
    }
    auto record = read_console_entry_row(query.get());
    if (!record) {
      return std::unexpected(std::move(record.error()));
    }
    entries.push_back(std::move(*record));
  }
  const bool has_more = entries.size() > limit;
  if (has_more) {
    entries.pop_back();
  }
  return console_watch_page{.session_ = std::move(**target), .entries_ = std::move(entries), .has_more_ = has_more};
}

auto console_repository::reconcile(timestamp now, console_notice_factory notice_factory)
    -> std::expected<console_reconciliation, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot reconcile consoles in a closed database"));
  }
  if (!notice_factory) {
    return std::unexpected(error(error_code::invalid_configuration, "console reconciliation requires a notice factory"));
  }
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT console_turns.id, console_turns.console_session_id, console_turns.input_entry_id,
       console_turns.run_id, console_turns.response_entry_id, console_turns.terminal_notice_entry_id,
       console_turns.response_commit_key, console_turns.terminal_notice_commit_key,
       console_turns.status, console_turns.created_at, console_turns.updated_at,
       console_turns.completed_at, workflow_runs.status
FROM console_turns
JOIN workflow_runs ON workflow_runs.id = console_turns.run_id
WHERE console_turns.status IN ('accepted', 'running', 'waiting')
ORDER BY console_turns.created_at, console_turns.id
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  std::vector<std::pair<console_turn, run_status>> pending;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE) {
      break;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "scan console turns for reconciliation"));
    }
    auto turn = read_console_turn_row(query.get());
    auto text = required_text(query.get(), 12, "workflow_runs.status");
    if (!turn || !text) {
      return std::unexpected(turn ? std::move(text.error()) : std::move(turn.error()));
    }
    auto status = parse_status(*text);
    if (!status) {
      return std::unexpected(std::move(status.error()));
    }
    pending.emplace_back(std::move(*turn), *status);
  }

  console_reconciliation result{.inspected_ = pending.size(), .updated_ = 0, .noticed_ = 0, .notice_entries_ = {}};
  for (const auto& [turn, run_state] : pending) {
    std::optional<std::string> committed_response;
    {
      statement response;
      if (auto prepared = response.prepare(connection, R"sql(
SELECT id, kind FROM console_entries WHERE console_session_id = ?1 AND commit_key = ?2
)sql");
          !prepared) {
        return std::unexpected(std::move(prepared.error()));
      }
      if (auto bound = bind_text(connection, response.get(), 1, turn.console_session_id_, "bind reconcile session"); !bound) {
        return std::unexpected(std::move(bound.error()));
      }
      if (auto bound = bind_text(connection, response.get(), 2, turn.response_commit_key_, "bind reconcile response key");
          !bound) {
        return std::unexpected(std::move(bound.error()));
      }
      const auto step = sqlite3_step(response.get());
      if (step == SQLITE_ROW) {
        auto id   = required_text(response.get(), 0, "console_entries.id");
        auto kind = required_text(response.get(), 1, "console_entries.kind");
        if (!id || !kind || *kind != "assistant_output") {
          return std::unexpected(error(error_code::invalid_state, "response commit key has conflicting durable content"));
        }
        committed_response = std::move(*id);
      } else if (step != SQLITE_DONE) {
        return std::unexpected(sqlite_error(connection, "read committed response during reconciliation"));
      }
    }
    if (committed_response) {
      writer_transaction transaction(connection);
      if (auto begun = transaction.begin("begin committed response reconciliation"); !begun) {
        return std::unexpected(std::move(begun.error()));
      }
      statement update;
      if (auto prepared = update.prepare(connection, R"sql(
UPDATE console_turns
SET response_entry_id = ?1, status = 'completed', updated_at = ?2, completed_at = ?2
WHERE id = ?3 AND status IN ('accepted', 'running', 'waiting')
)sql");
          !prepared) {
        return std::unexpected(std::move(prepared.error()));
      }
      if (auto bound = bind_text(connection, update.get(), 1, *committed_response, "bind reconciled response"); !bound) {
        return std::unexpected(std::move(bound.error()));
      }
      if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(now)) != SQLITE_OK) {
        return std::unexpected(sqlite_error(connection, "bind response reconciliation time"));
      }
      if (auto bound = bind_text(connection, update.get(), 3, turn.id_, "bind reconciled response turn"); !bound) {
        return std::unexpected(std::move(bound.error()));
      }
      if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
        return std::unexpected(error(error_code::conflict, "console turn changed during response reconciliation"));
      }
      if (auto committed = transaction.commit("commit response reconciliation"); !committed) {
        return std::unexpected(std::move(committed.error()));
      }
      ++result.updated_;
      continue;
    }

    const bool terminal = run_state == run_status::completed || run_state == run_status::failed ||
                          run_state == run_status::cancelled || run_state == run_status::nondeterministic;
    if (terminal) {
      const auto terminal_status =
          run_state == run_status::cancelled ? console_turn_status::cancelled : console_turn_status::failed;
      auto notice  = notice_factory(turn, terminal_status, now);
      auto outcome = commit_terminal(console_terminal_commit{
          .turn_id_      = turn.id_,
          .run_id_       = turn.run_id_,
          .status_       = terminal_status,
          .notice_       = std::move(notice),
          .completed_at_ = now,
      });
      if (!outcome) {
        return std::unexpected(std::move(outcome.error()));
      }
      ++result.updated_;
      if (outcome->terminal_notice_entry_id_) {
        ++result.noticed_;
        auto committed_notice = find_console_entry(connection, *outcome->terminal_notice_entry_id_);
        if (!committed_notice || !*committed_notice) {
          return std::unexpected(committed_notice ? error(error_code::sqlite, "reconciled notice entry is missing")
                                                  : std::move(committed_notice.error()));
        }
        result.notice_entries_.push_back(std::move(**committed_notice));
      }
      continue;
    }

    const auto derived = run_state == run_status::pending || run_state == run_status::runnable ? console_turn_status::accepted
                         : run_state == run_status::running                                    ? console_turn_status::running
                                                                                               : console_turn_status::waiting;
    if (derived == turn.status_) {
      continue;
    }
    writer_transaction transaction(connection);
    if (auto begun = transaction.begin("begin active console projection reconciliation"); !begun) {
      return std::unexpected(std::move(begun.error()));
    }
    statement update;
    if (auto prepared = update.prepare(connection, R"sql(
UPDATE console_turns SET status = ?1, updated_at = ?2
WHERE id = ?3 AND status IN ('accepted', 'running', 'waiting')
)sql");
        !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    if (auto bound = bind_text(connection, update.get(), 1, console_turn_status_name(derived), "bind reconciled turn status");
        !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(now)) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind active reconciliation time"));
    }
    if (auto bound = bind_text(connection, update.get(), 3, turn.id_, "bind active reconciled turn"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1) {
      return std::unexpected(error(error_code::conflict, "console turn changed during active reconciliation"));
    }
    if (auto committed = transaction.commit("commit active console projection reconciliation"); !committed) {
      return std::unexpected(std::move(committed.error()));
    }
    ++result.updated_;
  }
  return result;
}

namespace {

auto context_component(std::string_view value) -> std::string {
  return std::format("{}:{}", value.size(), value);
}

auto rendered_context_entry(const console_entry& entry) -> std::string {
  const auto role = entry.kind_ == console_entry_kind::user_input ? "user" : "assistant";
  return std::format("{{\"content\":{},\"entry_id\":\"{}\",\"role\":\"{}\",\"sequence\":{}}}", entry.content_json_, entry.id_,
                     role, entry.sequence_);
}

auto render_context(const std::vector<console_entry>& entries) -> std::string {
  std::string rendered{"["};
  for (std::size_t index = 0; index < entries.size(); ++index) {
    if (index != 0U) {
      rendered.push_back(',');
    }
    rendered += rendered_context_entry(entries[index]);
  }
  rendered.push_back(']');
  return rendered;
}

auto estimated_context_tokens(std::size_t bytes) noexcept -> std::size_t {
  return (bytes + 3U) / 4U;
}

auto agent_context_kind_name(agent_context_kind kind) noexcept -> std::string_view {
  return kind == agent_context_kind::interactive_turn ? "interactive_turn" : "workflow_run";
}

auto parse_agent_context_kind(std::string_view value) -> std::expected<agent_context_kind, error> {
  if (value == "interactive_turn")
    return agent_context_kind::interactive_turn;
  if (value == "workflow_run")
    return agent_context_kind::workflow_run;
  return std::unexpected(error(error_code::sqlite, "agent context kind is invalid"));
}

auto context_snapshot_manifest(const agent_context_snapshot& snapshot) -> std::string {
  std::string      manifest{"centurion.agent-context-snapshot.v2"};
  const auto       turn_id        = snapshot.turn_id_.value_or("");
  const auto       workflow_input = snapshot.workflow_input_sha256_.value_or("");
  const std::array components{
      agent_context_kind_name(snapshot.context_kind_),
      std::string_view(snapshot.console_session_id_),
      std::string_view(turn_id),
      std::string_view(snapshot.run_id_),
      std::string_view(snapshot.activity_id_),
      std::string_view(workflow_input),
      std::string_view(snapshot.model_profile_),
      std::string_view(snapshot.compiler_name_),
      std::string_view(snapshot.compiler_version_),
      std::string_view(snapshot.tokenizer_version_),
  };
  for (const auto component : components) {
    manifest += context_component(component);
  }
  for (const auto value : {snapshot.limits_.maximum_entries_, snapshot.limits_.maximum_bytes_, snapshot.limits_.maximum_tokens_,
                           snapshot.selected_bytes_, snapshot.selected_tokens_, snapshot.entries_.size(),
                           static_cast<std::size_t>(snapshot.truncated_)}) {
    manifest += context_component(std::to_string(value));
  }
  for (const auto& entry : snapshot.entries_) {
    manifest += context_component(entry.entry_id_);
    manifest += context_component(std::to_string(entry.sequence_));
    manifest += context_component(console_entry_kind_name(entry.kind_));
    manifest += context_component(entry.content_sha256_);
  }
  return manifest;
}

auto load_agent_context_snapshot(sqlite3* connection, std::string_view activity_id)
    -> std::expected<std::optional<agent_context_snapshot>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, console_session_id, turn_id, run_id, activity_id, model_profile,
       context_kind, workflow_input_sha256,
       compiler_name, compiler_version, tokenizer_version, maximum_entries,
       maximum_bytes, maximum_tokens, selected_entry_count, selected_bytes,
       selected_tokens, truncated, snapshot_sha256, created_at
FROM agent_context_snapshots
WHERE activity_id = ?1
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, query.get(), 1, activity_id, "bind context snapshot activity"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE) {
    return std::nullopt;
  }
  if (step != SQLITE_ROW) {
    return std::unexpected(sqlite_error(connection, "read agent context snapshot"));
  }
  std::array<std::expected<std::string, error>, 10> text{
      required_text(query.get(), 0, "agent_context_snapshots.id"),
      required_text(query.get(), 1, "agent_context_snapshots.console_session_id"),
      required_text(query.get(), 3, "agent_context_snapshots.run_id"),
      required_text(query.get(), 4, "agent_context_snapshots.activity_id"),
      required_text(query.get(), 5, "agent_context_snapshots.model_profile"),
      required_text(query.get(), 6, "agent_context_snapshots.context_kind"),
      required_text(query.get(), 8, "agent_context_snapshots.compiler_name"),
      required_text(query.get(), 9, "agent_context_snapshots.compiler_version"),
      required_text(query.get(), 10, "agent_context_snapshots.tokenizer_version"),
      required_text(query.get(), 18, "agent_context_snapshots.snapshot_sha256"),
  };
  if (std::ranges::any_of(text, [](const auto& value) { return !value; })) {
    return std::unexpected(error(error_code::sqlite, "agent context snapshot row is malformed"));
  }
  auto kind = parse_agent_context_kind(*text[5]);
  if (!kind)
    return std::unexpected(std::move(kind.error()));
  agent_context_snapshot snapshot{
      .id_                    = std::move(*text[0]),
      .context_kind_          = *kind,
      .console_session_id_    = std::move(*text[1]),
      .turn_id_               = optional_text(query.get(), 2),
      .run_id_                = std::move(*text[2]),
      .activity_id_           = std::move(*text[3]),
      .workflow_input_sha256_ = optional_text(query.get(), 7),
      .model_profile_         = std::move(*text[4]),
      .compiler_name_         = std::move(*text[6]),
      .compiler_version_      = std::move(*text[7]),
      .tokenizer_version_     = std::move(*text[8]),
      .limits_                = {.maximum_entries_ = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 11)),
                                 .maximum_bytes_   = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 12)),
                                 .maximum_tokens_  = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 13))},
      .selected_bytes_        = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 15)),
      .selected_tokens_       = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 16)),
      .truncated_             = sqlite3_column_int(query.get(), 17) != 0,
      .snapshot_sha256_       = std::move(*text[9]),
      .created_at_            = from_milliseconds(sqlite3_column_int64(query.get(), 19)),
      .entries_               = {},
  };
  const auto expected_count = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 14));

  statement entries;
  if (auto prepared = entries.prepare(connection, R"sql(
SELECT entry_id, sequence, kind, content_sha256
FROM agent_context_snapshot_entries
WHERE snapshot_id = ?1
ORDER BY ordinal
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, entries.get(), 1, snapshot.id_, "bind context snapshot id"); !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  while (true) {
    const auto entry_step = sqlite3_step(entries.get());
    if (entry_step == SQLITE_DONE) {
      break;
    }
    if (entry_step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read agent context snapshot entries"));
    }
    auto id         = required_text(entries.get(), 0, "agent_context_snapshot_entries.entry_id");
    auto entry_kind = required_text(entries.get(), 2, "agent_context_snapshot_entries.kind");
    auto digest     = required_text(entries.get(), 3, "agent_context_snapshot_entries.content_sha256");
    auto parsed =
        entry_kind
            ? parse_console_entry_kind(*entry_kind)
            : std::expected<console_entry_kind, error>(std::unexpected(error(error_code::sqlite, "snapshot entry kind is null")));
    if (!id || !parsed || !digest) {
      return std::unexpected(error(error_code::sqlite, "agent context snapshot entry row is malformed"));
    }
    snapshot.entries_.push_back(agent_context_entry_ref{
        .entry_id_       = std::move(*id),
        .sequence_       = static_cast<std::uint64_t>(sqlite3_column_int64(entries.get(), 1)),
        .kind_           = *parsed,
        .content_sha256_ = std::move(*digest),
    });
  }
  if (snapshot.entries_.size() != expected_count) {
    return std::unexpected(error(error_code::conflict, "agent context snapshot lineage count changed"));
  }
  return snapshot;
}

auto rehydrate_agent_context(sqlite3* connection, const agent_context_snapshot& snapshot)
    -> std::expected<prepared_agent_context, error> {
  if (snapshot.context_kind_ == agent_context_kind::workflow_run) {
    statement source;
    if (auto prepared = source.prepare(connection, R"sql(
SELECT activities.input_sha256, json_extract(activities.input_json, '$.context')
FROM activities
INNER JOIN workflow_runs ON workflow_runs.id = activities.run_id
INNER JOIN workflow_definitions ON workflow_definitions.id = workflow_runs.definition_id
WHERE activities.id = ?1
  AND activities.run_id = ?2
  AND activities.activity_type = 'agent.run'
  AND activities.command_key = 'workflow.agent.run'
  AND (
    (workflow_definitions.id = ?5 AND workflow_definitions.version = ?6 AND workflow_definitions.default_policy_json = ?7)
    OR
    (workflow_definitions.id = ?8 AND workflow_definitions.version = ?9 AND workflow_definitions.default_policy_json = ?10)
  )
  AND workflow_definitions.source_sha256 = '1b89b8e961738419c3e26b2ec74683d95ed22d67a18f59425f655bc17242b447'
  AND workflow_definitions.source = ?3
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, source.get(), 1, snapshot.activity_id_, "bind workflow context activity"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, source.get(), 2, snapshot.run_id_, "bind workflow context run"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, source.get(), 3, workflow_agent_run_source, "bind workflow definition source"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound =
            bind_text(connection, source.get(), 5, workflow_agent_run_v1_definition_id, "bind legacy workflow definition id");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(source.get(), 6, static_cast<sqlite3_int64>(workflow_agent_run_v1_version)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind legacy workflow definition version"));
    if (auto bound = bind_text(connection, source.get(), 7, workflow_agent_run_v1_default_policy,
                               "bind legacy workflow definition policy");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound =
            bind_text(connection, source.get(), 8, workflow_agent_run_definition_id, "bind generalized workflow definition id");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(source.get(), 9, static_cast<sqlite3_int64>(workflow_agent_run_version)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind generalized workflow definition version"));
    if (auto bound = bind_text(connection, source.get(), 10, workflow_agent_run_default_policy,
                               "bind generalized workflow definition policy");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(source.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::conflict, "workflow agent input source is missing"));
    auto digest   = required_text(source.get(), 0, "activities.input_sha256");
    auto rendered = required_text(source.get(), 1, "activities.input_json.context");
    if (!digest || !rendered || snapshot.workflow_input_sha256_ != std::optional<std::string>(*digest) ||
        rendered->size() != snapshot.selected_bytes_ || estimated_context_tokens(rendered->size()) != snapshot.selected_tokens_ ||
        crypto::sha256_hex(context_snapshot_manifest(snapshot)) != snapshot.snapshot_sha256_)
      return std::unexpected(error(error_code::conflict, "workflow agent context snapshot verification failed"));
    return prepared_agent_context{.snapshot_ = snapshot, .entries_ = {}, .rendered_context_json_ = std::move(*rendered)};
  }
  std::vector<console_entry> entries;
  entries.reserve(snapshot.entries_.size());
  for (const auto& reference : snapshot.entries_) {
    auto entry = find_console_entry(connection, reference.entry_id_);
    if (!entry) {
      if (entry.error().code() == error_code::not_found) {
        return std::unexpected(error(error_code::conflict, "authoritative console context entry is missing or changed"));
      }
      return std::unexpected(std::move(entry.error()));
    }
    if (!*entry || (**entry).console_session_id_ != snapshot.console_session_id_ || (**entry).sequence_ != reference.sequence_ ||
        (**entry).kind_ != reference.kind_ || crypto::sha256_hex((**entry).content_json_) != reference.content_sha256_) {
      return std::unexpected(error(error_code::conflict, "authoritative console context entry is missing or changed"));
    }
    entries.push_back(std::move(**entry));
  }
  const auto rendered = render_context(entries);
  if (rendered.size() != snapshot.selected_bytes_ || estimated_context_tokens(rendered.size()) != snapshot.selected_tokens_ ||
      crypto::sha256_hex(context_snapshot_manifest(snapshot)) != snapshot.snapshot_sha256_) {
    return std::unexpected(error(error_code::conflict, "agent context snapshot verification failed"));
  }
  return prepared_agent_context{.snapshot_ = snapshot, .entries_ = std::move(entries), .rendered_context_json_ = rendered};
}

} // namespace

auto console_repository::prepare_agent_context(const prepare_agent_context_request& request)
    -> std::expected<prepared_agent_context, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot prepare agent context from a closed database"));
  }
  const auto interactive = request.context_kind_ == agent_context_kind::interactive_turn;
  if (!is_canonical_uuid_v7(request.snapshot_id_) || request.principal_.empty() ||
      !is_canonical_uuid_v7(request.console_session_id_) ||
      (interactive && (!request.turn_id_ || !is_canonical_uuid_v7(*request.turn_id_))) || (!interactive && request.turn_id_) ||
      !is_canonical_uuid_v7(request.activity_id_) || request.model_profile_.empty() || request.compiler_name_.empty() ||
      request.compiler_version_.empty() || request.tokenizer_version_.empty() || request.limits_.maximum_entries_ == 0U ||
      request.limits_.maximum_entries_ > 1024U || request.limits_.maximum_bytes_ < 2U ||
      request.limits_.maximum_bytes_ > 1024U * 1024U || request.limits_.maximum_tokens_ == 0U ||
      request.limits_.maximum_tokens_ > 262144U) {
    return std::unexpected(error(error_code::invalid_data, "agent context request is invalid"));
  }
  auto* connection = _database->_impl->connection;
  if (!interactive) {
    statement authority;
    if (auto prepared = authority.prepare(connection, R"sql(
SELECT activities.run_id, activities.input_sha256, json_extract(activities.input_json, '$.context')
FROM activities
INNER JOIN workflow_runs ON workflow_runs.id = activities.run_id
INNER JOIN workflow_definitions ON workflow_definitions.id = workflow_runs.definition_id
INNER JOIN console_run_links ON console_run_links.run_id = activities.run_id
INNER JOIN console_sessions ON console_sessions.id = console_run_links.console_session_id
INNER JOIN console_entries ON console_entries.id = console_run_links.source_entry_id
WHERE activities.id = ?1
  AND activities.activity_type = 'agent.run'
  AND activities.command_key = 'workflow.agent.run'
  AND (
    (workflow_definitions.id = ?5 AND workflow_definitions.version = ?6 AND workflow_definitions.default_policy_json = ?7)
    OR
    (workflow_definitions.id = ?8 AND workflow_definitions.version = ?9 AND workflow_definitions.default_policy_json = ?10)
  )
  AND workflow_definitions.source_sha256 = '1b89b8e961738419c3e26b2ec74683d95ed22d67a18f59425f655bc17242b447'
  AND workflow_definitions.source = ?4
  AND console_run_links.console_session_id = ?2
  AND console_run_links.relationship = 'workflow_command'
  AND console_sessions.owner_principal = ?3
  AND console_entries.console_session_id = console_sessions.id
  AND console_entries.kind = 'command_request'
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, authority.get(), 1, request.activity_id_, "bind workflow context activity"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, authority.get(), 2, request.console_session_id_, "bind workflow context console");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, authority.get(), 3, request.principal_, "bind workflow context principal"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, authority.get(), 4, workflow_agent_run_source, "bind workflow definition source");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound =
            bind_text(connection, authority.get(), 5, workflow_agent_run_v1_definition_id, "bind legacy workflow definition id");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(authority.get(), 6, static_cast<sqlite3_int64>(workflow_agent_run_v1_version)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind legacy workflow definition version"));
    if (auto bound = bind_text(connection, authority.get(), 7, workflow_agent_run_v1_default_policy,
                               "bind legacy workflow definition policy");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, authority.get(), 8, workflow_agent_run_definition_id,
                               "bind generalized workflow definition id");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(authority.get(), 9, static_cast<sqlite3_int64>(workflow_agent_run_version)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind generalized workflow definition version"));
    if (auto bound = bind_text(connection, authority.get(), 10, workflow_agent_run_default_policy,
                               "bind generalized workflow definition policy");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(authority.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::not_found, "authorized workflow agent context lineage does not exist"));
    auto run_id   = required_text(authority.get(), 0, "activities.run_id");
    auto digest   = required_text(authority.get(), 1, "activities.input_sha256");
    auto rendered = required_text(authority.get(), 2, "activities.input_json.context");
    if (!run_id || !digest || !rendered || rendered->size() < 2U || rendered->size() > request.limits_.maximum_bytes_ ||
        estimated_context_tokens(rendered->size()) > request.limits_.maximum_tokens_)
      return std::unexpected(error(error_code::invalid_data, "workflow agent context source violates frozen limits"));

    auto existing = load_agent_context_snapshot(connection, request.activity_id_);
    if (!existing)
      return std::unexpected(std::move(existing.error()));
    if (*existing) {
      const auto& snapshot = **existing;
      if (snapshot.context_kind_ != request.context_kind_ || snapshot.console_session_id_ != request.console_session_id_ ||
          snapshot.turn_id_ || snapshot.run_id_ != *run_id || snapshot.activity_id_ != request.activity_id_ ||
          snapshot.workflow_input_sha256_ != std::optional<std::string>(*digest) ||
          snapshot.model_profile_ != request.model_profile_ || snapshot.compiler_name_ != request.compiler_name_ ||
          snapshot.compiler_version_ != request.compiler_version_ || snapshot.tokenizer_version_ != request.tokenizer_version_ ||
          snapshot.limits_.maximum_entries_ != request.limits_.maximum_entries_ ||
          snapshot.limits_.maximum_bytes_ != request.limits_.maximum_bytes_ ||
          snapshot.limits_.maximum_tokens_ != request.limits_.maximum_tokens_)
        return std::unexpected(error(error_code::conflict, "workflow agent context replay metadata changed"));
      return rehydrate_agent_context(connection, snapshot);
    }

    agent_context_snapshot snapshot{
        .id_                    = request.snapshot_id_,
        .context_kind_          = agent_context_kind::workflow_run,
        .console_session_id_    = request.console_session_id_,
        .turn_id_               = std::nullopt,
        .run_id_                = std::move(*run_id),
        .activity_id_           = request.activity_id_,
        .workflow_input_sha256_ = std::move(*digest),
        .model_profile_         = request.model_profile_,
        .compiler_name_         = request.compiler_name_,
        .compiler_version_      = request.compiler_version_,
        .tokenizer_version_     = request.tokenizer_version_,
        .limits_                = request.limits_,
        .selected_bytes_        = rendered->size(),
        .selected_tokens_       = estimated_context_tokens(rendered->size()),
        .truncated_             = false,
        .snapshot_sha256_       = {},
        .created_at_            = request.created_at_,
        .entries_               = {},
    };
    snapshot.snapshot_sha256_ = crypto::sha256_hex(context_snapshot_manifest(snapshot));
    writer_transaction transaction(connection);
    if (auto begun = transaction.begin("begin workflow agent context snapshot"); !begun)
      return std::unexpected(std::move(begun.error()));
    statement insert;
    if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO agent_context_snapshots (
  id, context_kind, console_session_id, turn_id, run_id, activity_id, workflow_input_sha256,
  model_profile, compiler_name, compiler_version, tokenizer_version, maximum_entries,
  maximum_bytes, maximum_tokens, selected_entry_count, selected_bytes, selected_tokens,
  truncated, snapshot_sha256, created_at
) VALUES (?1, 'workflow_run', ?2, NULL, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, 0, ?13, ?14, 0, ?15, ?16)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    const std::array text_values{
        std::pair{1, std::string_view(snapshot.id_)},
        std::pair{2, std::string_view(snapshot.console_session_id_)},
        std::pair{3, std::string_view(snapshot.run_id_)},
        std::pair{4, std::string_view(snapshot.activity_id_)},
        std::pair{5, std::string_view(*snapshot.workflow_input_sha256_)},
        std::pair{6, std::string_view(snapshot.model_profile_)},
        std::pair{7, std::string_view(snapshot.compiler_name_)},
        std::pair{8, std::string_view(snapshot.compiler_version_)},
        std::pair{9, std::string_view(snapshot.tokenizer_version_)},
        std::pair{15, std::string_view(snapshot.snapshot_sha256_)},
    };
    for (const auto& [index, value] : text_values)
      if (auto bound = bind_text(connection, insert.get(), index, value, "bind workflow agent context snapshot"); !bound)
        return std::unexpected(std::move(bound.error()));
    for (const auto& [index, value] :
         std::array{std::pair{10, snapshot.limits_.maximum_entries_}, std::pair{11, snapshot.limits_.maximum_bytes_},
                    std::pair{12, snapshot.limits_.maximum_tokens_}, std::pair{13, snapshot.selected_bytes_},
                    std::pair{14, snapshot.selected_tokens_},
                    std::pair{16, static_cast<std::size_t>(to_milliseconds(snapshot.created_at_))}})
      if (sqlite3_bind_int64(insert.get(), index, static_cast<sqlite3_int64>(value)) != SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind workflow agent context snapshot integer"));
    if (sqlite3_step(insert.get()) != SQLITE_DONE)
      return std::unexpected(constraint_error(connection, "insert workflow agent context snapshot"));
    if (auto committed = transaction.commit("commit workflow agent context snapshot"); !committed)
      return std::unexpected(std::move(committed.error()));
    return prepared_agent_context{
        .snapshot_ = std::move(snapshot), .entries_ = {}, .rendered_context_json_ = std::move(*rendered)};
  }

  statement authority;
  if (auto prepared = authority.prepare(connection, R"sql(
SELECT turns.run_id, inputs.sequence
FROM console_turns turns
JOIN console_sessions sessions ON sessions.id = turns.console_session_id
LEFT JOIN console_entries inputs ON inputs.id = turns.input_entry_id
JOIN activities agent ON agent.id = ?4 AND agent.run_id = turns.run_id
WHERE sessions.owner_principal = ?1
  AND sessions.id = ?2
  AND turns.id = ?3
  AND agent.activity_type = 'agent.run'
  AND agent.command_key = 'interactive.chat.turn.agent'
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  for (const auto& [index, value, context] : std::array{
           std::tuple{1, std::string_view(request.principal_), std::string_view("bind context principal")},
           std::tuple{2, std::string_view(request.console_session_id_), std::string_view("bind context session")},
           std::tuple{3, std::string_view(*request.turn_id_), std::string_view("bind context turn")},
           std::tuple{4, std::string_view(request.activity_id_), std::string_view("bind context activity")},
       }) {
    if (auto bound = bind_text(connection, authority.get(), index, value, context); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  }
  if (sqlite3_step(authority.get()) != SQLITE_ROW) {
    return std::unexpected(error(error_code::not_found, "authorized agent context lineage does not exist"));
  }
  auto run_id = required_text(authority.get(), 0, "console_turns.run_id");
  if (!run_id) {
    return std::unexpected(std::move(run_id.error()));
  }
  const auto input_missing  = sqlite3_column_type(authority.get(), 1) == SQLITE_NULL;
  const auto input_sequence = static_cast<std::uint64_t>(sqlite3_column_int64(authority.get(), 1));

  auto existing = load_agent_context_snapshot(connection, request.activity_id_);
  if (!existing) {
    return std::unexpected(std::move(existing.error()));
  }
  if (*existing) {
    const auto& snapshot = **existing;
    if (snapshot.context_kind_ != request.context_kind_ || snapshot.console_session_id_ != request.console_session_id_ ||
        snapshot.turn_id_ != request.turn_id_ || snapshot.run_id_ != *run_id || snapshot.activity_id_ != request.activity_id_ ||
        snapshot.model_profile_ != request.model_profile_ || snapshot.compiler_name_ != request.compiler_name_ ||
        snapshot.compiler_version_ != request.compiler_version_ || snapshot.tokenizer_version_ != request.tokenizer_version_ ||
        snapshot.limits_.maximum_entries_ != request.limits_.maximum_entries_ ||
        snapshot.limits_.maximum_bytes_ != request.limits_.maximum_bytes_ ||
        snapshot.limits_.maximum_tokens_ != request.limits_.maximum_tokens_) {
      return std::unexpected(error(error_code::conflict, "agent context replay metadata changed"));
    }
    return rehydrate_agent_context(connection, snapshot);
  }
  if (input_missing) {
    return std::unexpected(error(error_code::conflict, "current turn input is missing from committed console history"));
  }

  statement candidates;
  if (auto prepared = candidates.prepare(connection, R"sql(
SELECT id, console_session_id, sequence, kind, rpc_request_id, commit_key, content_json, created_at
FROM console_entries
WHERE console_session_id = ?1
  AND sequence <= ?2
  AND kind IN ('user_input', 'assistant_output')
ORDER BY sequence DESC
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (auto bound = bind_text(connection, candidates.get(), 1, request.console_session_id_, "bind context candidates session");
      !bound) {
    return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(candidates.get(), 2, static_cast<sqlite3_int64>(input_sequence)) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind context input sequence"));
  }
  std::vector<console_entry> selected_descending;
  bool                       truncated = false;
  while (true) {
    const auto step = sqlite3_step(candidates.get());
    if (step == SQLITE_DONE) {
      break;
    }
    if (step != SQLITE_ROW) {
      return std::unexpected(sqlite_error(connection, "read context candidates"));
    }
    auto candidate = read_console_entry_row(candidates.get());
    if (!candidate) {
      return std::unexpected(std::move(candidate.error()));
    }
    auto proposed = selected_descending;
    proposed.push_back(*candidate);
    std::ranges::reverse(proposed);
    const auto rendered = render_context(proposed);
    const auto tokens   = estimated_context_tokens(rendered.size());
    if (proposed.size() > request.limits_.maximum_entries_ || rendered.size() > request.limits_.maximum_bytes_ ||
        tokens > request.limits_.maximum_tokens_) {
      if (selected_descending.empty()) {
        return std::unexpected(error(error_code::invalid_data, "current console input exceeds agent context limits"));
      }
      truncated = true;
      break;
    }
    selected_descending.push_back(std::move(*candidate));
  }
  if (selected_descending.empty() || selected_descending.front().sequence_ != input_sequence) {
    return std::unexpected(error(error_code::conflict, "current turn input is missing from committed console history"));
  }
  std::ranges::reverse(selected_descending);
  const auto             rendered = render_context(selected_descending);
  agent_context_snapshot snapshot{
      .id_                    = request.snapshot_id_,
      .context_kind_          = agent_context_kind::interactive_turn,
      .console_session_id_    = request.console_session_id_,
      .turn_id_               = request.turn_id_,
      .run_id_                = *run_id,
      .activity_id_           = request.activity_id_,
      .workflow_input_sha256_ = std::nullopt,
      .model_profile_         = request.model_profile_,
      .compiler_name_         = request.compiler_name_,
      .compiler_version_      = request.compiler_version_,
      .tokenizer_version_     = request.tokenizer_version_,
      .limits_                = request.limits_,
      .selected_bytes_        = rendered.size(),
      .selected_tokens_       = estimated_context_tokens(rendered.size()),
      .truncated_             = truncated,
      .snapshot_sha256_       = {},
      .created_at_            = request.created_at_,
      .entries_               = {},
  };
  for (const auto& entry : selected_descending) {
    snapshot.entries_.push_back(agent_context_entry_ref{
        .entry_id_       = entry.id_,
        .sequence_       = entry.sequence_,
        .kind_           = entry.kind_,
        .content_sha256_ = crypto::sha256_hex(entry.content_json_),
    });
  }
  snapshot.snapshot_sha256_ = crypto::sha256_hex(context_snapshot_manifest(snapshot));

  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin agent context snapshot"); !begun) {
    return std::unexpected(std::move(begun.error()));
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO agent_context_snapshots
  (id, context_kind, console_session_id, turn_id, run_id, activity_id, workflow_input_sha256, model_profile,
   compiler_name, compiler_version, tokenizer_version, maximum_entries,
   maximum_bytes, maximum_tokens, selected_entry_count, selected_bytes,
   selected_tokens, truncated, snapshot_sha256, created_at)
VALUES
  (?1, 'interactive_turn', ?2, ?3, ?4, ?5, NULL, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, ?17, ?18)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  const std::array text_values{
      std::pair{1, std::string_view(snapshot.id_)},
      std::pair{2, std::string_view(snapshot.console_session_id_)},
      std::pair{3, std::string_view(*snapshot.turn_id_)},
      std::pair{4, std::string_view(snapshot.run_id_)},
      std::pair{5, std::string_view(snapshot.activity_id_)},
      std::pair{6, std::string_view(snapshot.model_profile_)},
      std::pair{7, std::string_view(snapshot.compiler_name_)},
      std::pair{8, std::string_view(snapshot.compiler_version_)},
      std::pair{9, std::string_view(snapshot.tokenizer_version_)},
      std::pair{17, std::string_view(snapshot.snapshot_sha256_)},
  };
  for (const auto& [index, value] : text_values) {
    if (auto bound = bind_text(connection, insert.get(), index, value, "bind agent context snapshot"); !bound) {
      return std::unexpected(std::move(bound.error()));
    }
  }
  const std::array integer_values{
      std::pair{10, snapshot.limits_.maximum_entries_},
      std::pair{11, snapshot.limits_.maximum_bytes_},
      std::pair{12, snapshot.limits_.maximum_tokens_},
      std::pair{13, snapshot.entries_.size()},
      std::pair{14, snapshot.selected_bytes_},
      std::pair{15, snapshot.selected_tokens_},
      std::pair{16, static_cast<std::size_t>(snapshot.truncated_)},
      std::pair{18, static_cast<std::size_t>(to_milliseconds(snapshot.created_at_))},
  };
  for (const auto& [index, value] : integer_values) {
    if (sqlite3_bind_int64(insert.get(), index, static_cast<sqlite3_int64>(value)) != SQLITE_OK) {
      return std::unexpected(sqlite_error(connection, "bind agent context snapshot integer"));
    }
  }
  if (sqlite3_step(insert.get()) != SQLITE_DONE) {
    return std::unexpected(constraint_error(connection, "insert agent context snapshot"));
  }
  for (std::size_t index = 0; index < snapshot.entries_.size(); ++index) {
    const auto& reference = snapshot.entries_[index];
    statement   link;
    if (auto prepared = link.prepare(connection, R"sql(
INSERT INTO agent_context_snapshot_entries
  (snapshot_id, ordinal, entry_id, sequence, kind, content_sha256)
VALUES (?1, ?2, ?3, ?4, ?5, ?6)
)sql");
        !prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    for (const auto& [parameter, value, context] : std::array{
             std::tuple{1, std::string_view(snapshot.id_), std::string_view("bind context link snapshot")},
             std::tuple{3, std::string_view(reference.entry_id_), std::string_view("bind context link entry")},
             std::tuple{5, console_entry_kind_name(reference.kind_), std::string_view("bind context link kind")},
             std::tuple{6, std::string_view(reference.content_sha256_), std::string_view("bind context link hash")},
         }) {
      if (auto bound = bind_text(connection, link.get(), parameter, value, context); !bound) {
        return std::unexpected(std::move(bound.error()));
      }
    }
    if (sqlite3_bind_int64(link.get(), 2, static_cast<sqlite3_int64>(index + 1U)) != SQLITE_OK ||
        sqlite3_bind_int64(link.get(), 4, static_cast<sqlite3_int64>(reference.sequence_)) != SQLITE_OK ||
        sqlite3_step(link.get()) != SQLITE_DONE) {
      return std::unexpected(constraint_error(connection, "insert agent context snapshot entry"));
    }
  }
  if (auto committed = transaction.commit("commit agent context snapshot"); !committed) {
    return std::unexpected(std::move(committed.error()));
  }
  return prepared_agent_context{
      .snapshot_ = std::move(snapshot), .entries_ = std::move(selected_descending), .rendered_context_json_ = rendered};
}

auto console_repository::agent_context_ready() const -> std::expected<void, error> {
  if (!_database->is_open()) {
    return std::unexpected(error(error_code::closed, "cannot inspect agent context schema on a closed database"));
  }
  statement query;
  if (auto prepared = query.prepare(_database->_impl->connection, R"sql(
SELECT
  (SELECT count(*) FROM agent_context_snapshots),
  (SELECT count(*) FROM agent_context_snapshot_entries)
)sql");
      !prepared) {
    return std::unexpected(std::move(prepared.error()));
  }
  if (sqlite3_step(query.get()) != SQLITE_ROW) {
    return std::unexpected(sqlite_error(_database->_impl->connection, "inspect agent context schema"));
  }
  return {};
}

namespace {

auto agent_session_status_name(agent_session_status value) noexcept -> std::string_view {
  switch (value) {
  case agent_session_status::running:
    return "running";
  case agent_session_status::completed:
    return "completed";
  case agent_session_status::failed:
    return "failed";
  case agent_session_status::cancelled:
    return "cancelled";
  }
  std::unreachable();
}

auto parse_agent_session_status(std::string_view value) -> std::expected<agent_session_status, error> {
  if (value == "running")
    return agent_session_status::running;
  if (value == "completed")
    return agent_session_status::completed;
  if (value == "failed")
    return agent_session_status::failed;
  if (value == "cancelled")
    return agent_session_status::cancelled;
  return std::unexpected(error(error_code::sqlite, "unknown agent session status"));
}

auto model_attempt_status_name(model_attempt_status value) noexcept -> std::string_view {
  switch (value) {
  case model_attempt_status::running:
    return "running";
  case model_attempt_status::completed:
    return "completed";
  case model_attempt_status::failed:
    return "failed";
  case model_attempt_status::cancelled:
    return "cancelled";
  case model_attempt_status::ambiguous:
    return "ambiguous";
  }
  std::unreachable();
}

auto parse_model_attempt_status(std::string_view value) -> std::expected<model_attempt_status, error> {
  if (value == "running")
    return model_attempt_status::running;
  if (value == "completed")
    return model_attempt_status::completed;
  if (value == "failed")
    return model_attempt_status::failed;
  if (value == "cancelled")
    return model_attempt_status::cancelled;
  if (value == "ambiguous")
    return model_attempt_status::ambiguous;
  return std::unexpected(error(error_code::sqlite, "unknown model attempt status"));
}

auto model_routing_reason_name(model_routing_reason value) noexcept -> std::string_view {
  switch (value) {
  case model_routing_reason::initial:
    return "initial";
  case model_routing_reason::retry:
    return "retry";
  case model_routing_reason::failover:
    return "failover";
  case model_routing_reason::repair:
    return "repair";
  }
  std::unreachable();
}

auto parse_model_routing_reason(std::string_view value) -> std::expected<model_routing_reason, error> {
  if (value == "initial")
    return model_routing_reason::initial;
  if (value == "retry")
    return model_routing_reason::retry;
  if (value == "failover")
    return model_routing_reason::failover;
  if (value == "repair")
    return model_routing_reason::repair;
  return std::unexpected(error(error_code::sqlite, "unknown model routing reason"));
}

auto model_effect_kind_name(model_effect_kind value) noexcept -> std::string_view {
  switch (value) {
  case model_effect_kind::request_dispatched:
    return "request_dispatched";
  case model_effect_kind::request_failed:
    return "request_failed";
  case model_effect_kind::response_complete:
    return "response_complete";
  case model_effect_kind::response_ambiguous:
    return "response_ambiguous";
  }
  std::unreachable();
}

auto parse_model_effect_kind(std::string_view value) -> std::expected<model_effect_kind, error> {
  if (value == "request_dispatched")
    return model_effect_kind::request_dispatched;
  if (value == "request_failed")
    return model_effect_kind::request_failed;
  if (value == "response_complete")
    return model_effect_kind::response_complete;
  if (value == "response_ambiguous")
    return model_effect_kind::response_ambiguous;
  return std::unexpected(error(error_code::sqlite, "unknown model effect kind"));
}

auto read_agent_session_row(sqlite3_stmt* row) -> std::expected<agent_session, error> {
  auto id       = required_text(row, 0, "agent_sessions.id");
  auto run_id   = required_text(row, 1, "agent_sessions.run_id");
  auto activity = required_text(row, 2, "agent_sessions.activity_id");
  auto snapshot = required_text(row, 3, "agent_sessions.context_snapshot_id");
  auto profile  = required_text(row, 4, "agent_sessions.model_profile");
  auto status   = required_text(row, 5, "agent_sessions.status");
  auto parsed   = status ? parse_agent_session_status(*status)
                         : std::expected<agent_session_status, error>(
                               std::unexpected(error(error_code::sqlite, "agent session status is null")));
  if (!id || !run_id || !activity || !snapshot || !profile || !parsed)
    return std::unexpected(error(error_code::sqlite, "agent session row is malformed"));
  return agent_session{
      .id_                     = std::move(*id),
      .run_id_                 = std::move(*run_id),
      .activity_id_            = std::move(*activity),
      .context_snapshot_id_    = std::move(*snapshot),
      .model_profile_          = std::move(*profile),
      .status_                 = *parsed,
      .maximum_model_attempts_ = static_cast<std::size_t>(sqlite3_column_int64(row, 6)),
      .maximum_model_tokens_   = static_cast<std::size_t>(sqlite3_column_int64(row, 7)),
      .terminal_code_          = optional_text(row, 8),
      .started_at_             = from_milliseconds(sqlite3_column_int64(row, 9)),
      .completed_at_           = column_timestamp(row, 10),
  };
}

auto read_model_attempt_row(sqlite3_stmt* row) -> std::expected<model_attempt, error> {
  auto id       = required_text(row, 0, "model_attempts.id");
  auto session  = required_text(row, 1, "model_attempts.session_id");
  auto provider = required_text(row, 3, "model_attempts.provider");
  auto model    = required_text(row, 4, "model_attempts.model");
  auto adapter  = required_text(row, 5, "model_attempts.endpoint_adapter");
  auto reason   = required_text(row, 6, "model_attempts.routing_reason");
  auto status   = required_text(row, 7, "model_attempts.status");
  if (!id || !session || !provider || !model || !adapter || !reason || !status)
    return std::unexpected(error(error_code::sqlite, "model attempt row is malformed"));
  auto parsed_reason = parse_model_routing_reason(*reason);
  auto parsed_status = parse_model_attempt_status(*status);
  if (!parsed_reason || !parsed_status)
    return std::unexpected(error(error_code::sqlite, "model attempt enum is malformed"));
  const auto registry_entry_version = optional_text(row, 12);
  const auto registry_generation    = optional_text(row, 13);
  const auto discovery_snapshot_id  = optional_text(row, 14);
  const auto qualification_hash     = optional_text(row, 15);
  const auto routing_snapshot_id    = optional_text(row, 16);
  const auto candidate_ordinal      = sqlite3_column_type(row, 17) == SQLITE_NULL
                                          ? std::nullopt
                                          : std::optional{static_cast<std::size_t>(sqlite3_column_int64(row, 17))};
  std::optional<model_route_provenance> provenance;
  if (registry_entry_version && registry_generation && discovery_snapshot_id && qualification_hash) {
    provenance = model_route_provenance{
        .registry_entry_version_ = *registry_entry_version,
        .registry_generation_    = *registry_generation,
        .discovery_snapshot_id_  = *discovery_snapshot_id,
        .qualification_hash_     = *qualification_hash,
    };
  }
  return model_attempt{
      .id_                           = std::move(*id),
      .session_id_                   = std::move(*session),
      .ordinal_                      = static_cast<std::size_t>(sqlite3_column_int64(row, 2)),
      .provider_                     = std::move(*provider),
      .model_                        = std::move(*model),
      .endpoint_adapter_             = std::move(*adapter),
      .routing_reason_               = *parsed_reason,
      .status_                       = *parsed_status,
      .failure_class_                = optional_text(row, 8),
      .provider_request_id_          = optional_text(row, 9),
      .started_at_                   = from_milliseconds(sqlite3_column_int64(row, 10)),
      .completed_at_                 = column_timestamp(row, 11),
      .provenance_                   = std::move(provenance),
      .turn_routing_snapshot_id_     = routing_snapshot_id,
      .turn_route_candidate_ordinal_ = candidate_ordinal,
  };
}

auto read_model_effect_row(sqlite3_stmt* row) -> std::expected<model_effect, error> {
  auto id      = required_text(row, 0, "model_effects.id");
  auto attempt = required_text(row, 1, "model_effects.attempt_id");
  auto kind    = required_text(row, 3, "model_effects.kind");
  auto parsed =
      kind ? parse_model_effect_kind(*kind)
           : std::expected<model_effect_kind, error>(std::unexpected(error(error_code::sqlite, "model effect kind is null")));
  if (!id || !attempt || !parsed)
    return std::unexpected(error(error_code::sqlite, "model effect row is malformed"));
  return model_effect{
      .id_                  = std::move(*id),
      .attempt_id_          = std::move(*attempt),
      .ordinal_             = static_cast<std::size_t>(sqlite3_column_int64(row, 2)),
      .kind_                = *parsed,
      .provider_request_id_ = optional_text(row, 4),
      .content_sha256_      = optional_text(row, 5),
      .finish_reason_       = optional_text(row, 6),
      .failure_class_       = optional_text(row, 7),
      .created_at_          = from_milliseconds(sqlite3_column_int64(row, 8)),
  };
}

auto select_agent_session(sqlite3* connection, std::string_view column, std::string_view value)
    -> std::expected<std::optional<agent_session>, error> {
  const auto sql =
      std::format("SELECT id, run_id, activity_id, context_snapshot_id, model_profile, status, maximum_model_attempts, "
                  "maximum_model_tokens, terminal_code, started_at, completed_at FROM agent_sessions WHERE {} = ?1",
                  column);
  statement query;
  if (auto prepared = query.prepare(connection, sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, value, "bind agent session lookup"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read agent session"));
  auto record = read_agent_session_row(query.get());
  if (!record)
    return std::unexpected(std::move(record.error()));
  return std::move(*record);
}

auto select_model_attempt(sqlite3* connection, std::string_view id) -> std::expected<std::optional<model_attempt>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, session_id, ordinal, provider, model, endpoint_adapter, routing_reason,
       status, failure_class, provider_request_id, started_at, completed_at,
       registry_entry_version, registry_generation, discovery_snapshot_id, qualification_hash,
       turn_routing_snapshot_id, turn_route_candidate_ordinal
FROM model_attempts WHERE id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind model attempt lookup"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read model attempt"));
  auto record = read_model_attempt_row(query.get());
  if (!record)
    return std::unexpected(std::move(record.error()));
  return std::move(*record);
}

} // namespace

namespace {

auto registry_status_name(model_registry_status value) -> std::string_view {
  return value == model_registry_status::active ? "active" : "retired";
}

auto chat_support_name(model_chat_support value) -> std::string_view {
  return value == model_chat_support::supported ? "supported" : "unsupported";
}

auto interaction_mode_name(model_interaction_mode value) -> std::string_view {
  return value == model_interaction_mode::text_chat ? "text_chat" : "image";
}

auto capability_review_name(model_capability_review value) -> std::string_view {
  switch (value) {
  case model_capability_review::not_reviewed:
    return "not_reviewed";
  case model_capability_review::supported:
    return "supported";
  case model_capability_review::unsupported:
    return "unsupported";
  }
  std::unreachable();
}

auto parse_capability_review(std::string_view value) -> model_capability_review {
  if (value == "supported")
    return model_capability_review::supported;
  if (value == "unsupported")
    return model_capability_review::unsupported;
  return model_capability_review::not_reviewed;
}

auto discovery_source_name(model_discovery_source value) -> std::string_view {
  return value == model_discovery_source::startup ? "startup" : "manual";
}

auto discovery_status_name(model_discovery_status value) -> std::string_view {
  switch (value) {
  case model_discovery_status::running:
    return "running";
  case model_discovery_status::succeeded:
    return "succeeded";
  case model_discovery_status::failed:
    return "failed";
  }
  std::unreachable();
}

auto qualification_status_name(model_qualification_status value) -> std::string_view {
  return value == model_qualification_status::qualified ? "qualified" : "unqualified";
}

auto latest_registry_generation(sqlite3* connection) -> std::expected<std::string, error> {
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT registry_generation FROM model_registry_entries "
                                                "ORDER BY created_at DESC, registry_generation DESC LIMIT 1");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::not_found, "model registry has no reviewed generation"));
  return required_text(query.get(), 0, "model_registry_entries.registry_generation");
}

auto catalog_state_name(std::optional<model_catalog_state> state) -> std::string_view {
  if (!state)
    return {};
  switch (*state) {
  case model_catalog_state::qualified:
    return "qualified";
  case model_catalog_state::unavailable:
    return "unavailable";
  case model_catalog_state::inventory_only:
    return "inventory_only";
  case model_catalog_state::unsupported:
    return "unsupported";
  case model_catalog_state::retired:
    return "retired";
  }
  std::unreachable();
}

auto catalog_revision_source_name(model_catalog_revision_source source) -> std::string_view {
  return source == model_catalog_revision_source::manifest_reconciled ? "manifest_reconciled"
         : source == model_catalog_revision_source::refresh_succeeded ? "refresh_succeeded"
                                                                      : "refresh_failed";
}

auto catalog_page_token(const model_catalog_snapshot& snapshot, std::optional<std::string_view> provider_filter,
                        std::optional<model_catalog_state> state_filter, std::string_view boundary_provider,
                        std::string_view boundary_model) -> std::string {
  std::string result;
  const auto  append = [&](std::string_view value) { result += std::format("{}:{}", value.size(), value); };
  append(snapshot.registry_generation_);
  append(std::to_string(snapshot.catalog_revision_));
  append(catalog_revision_source_name(snapshot.catalog_source_));
  append(snapshot.catalog_discovery_snapshot_id_.value_or(std::string{}));
  append(std::to_string(snapshot.refresh_revision_));
  append(catalog_revision_source_name(snapshot.refresh_outcome_));
  append(snapshot.refresh_discovery_snapshot_id_.value_or(std::string{}));
  append(snapshot.last_successful_discovery_snapshot_id_.value_or(std::string{}));
  append(snapshot.readiness_state_);
  append(snapshot.readiness_reason_);
  append(provider_filter.value_or(std::string_view{}));
  append(catalog_state_name(state_filter));
  append("provider-model-v2");
  append(boundary_provider);
  append(boundary_model);
  return result;
}

auto parse_catalog_page_token(std::string_view token) -> std::optional<std::array<std::string, 15>> {
  std::array<std::string, 15> result;
  std::size_t                 cursor{};
  for (auto& component : result) {
    const auto separator = token.find(':', cursor);
    if (separator == std::string_view::npos || separator == cursor)
      return std::nullopt;
    std::size_t size{};
    const auto [end, status] = std::from_chars(token.data() + cursor, token.data() + separator, size);
    if (status != std::errc{} || end != token.data() + separator || size > token.size() - separator - 1U)
      return std::nullopt;
    const auto value_begin = separator + 1U;
    component.assign(token.substr(value_begin, size));
    cursor = value_begin + size;
  }
  if (cursor != token.size())
    return std::nullopt;
  return result;
}

auto append_catalog_revision(sqlite3* connection, model_catalog_revision_source source, std::string_view registry_generation,
                             std::optional<std::string_view> snapshot, std::optional<std::string_view> route_generation,
                             std::string_view readiness, std::string_view reason, timestamp created_at)
    -> std::expected<std::uint64_t, error> {
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO model_catalog_revisions (
  source_kind, registry_generation, discovery_snapshot_id, route_generation_id,
  readiness_state, reason, created_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const auto source_name = source == model_catalog_revision_source::manifest_reconciled ? "manifest_reconciled"
                           : source == model_catalog_revision_source::refresh_succeeded ? "refresh_succeeded"
                                                                                        : "refresh_failed";
  for (const auto& [index, value] : std::array{std::pair{1, std::string_view(source_name)}, std::pair{2, registry_generation},
                                               std::pair{5, readiness}, std::pair{6, reason}}) {
    if (auto bound = bind_text(connection, insert.get(), index, value, "bind model catalog revision"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (snapshot) {
    if (auto bound = bind_text(connection, insert.get(), 3, *snapshot, "bind revision snapshot"); !bound)
      return std::unexpected(std::move(bound.error()));
  } else if (sqlite3_bind_null(insert.get(), 3) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind null revision snapshot"));
  }
  if (route_generation) {
    if (auto bound = bind_text(connection, insert.get(), 4, *route_generation, "bind revision route generation"); !bound)
      return std::unexpected(std::move(bound.error()));
  } else if (sqlite3_bind_null(insert.get(), 4) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind null revision route generation"));
  }
  if (sqlite3_bind_int64(insert.get(), 7, to_milliseconds(created_at)) != SQLITE_OK || sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "append model catalog revision"));
  return static_cast<std::uint64_t>(sqlite3_last_insert_rowid(connection));
}

auto insert_registry_entry(sqlite3* connection, const model_registry_entry& entry) -> std::expected<void, error> {
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT OR IGNORE INTO model_registry_entries (
    id, provider, model, registry_generation, entry_version, endpoint_adapter,
    streaming_chat, tool_calls, structured_output,
    streaming_review, tool_calls_review, structured_output_review,
    context_limit, output_limit,
    priority, status, chat_support_status, interaction_mode, model_family,
    support_reason, seed_digest, created_at, retired_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, ?17, ?18, ?19, ?20, ?21, ?22, ?23)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array text_values{
      std::pair{1, std::string_view(entry.id_)},
      std::pair{2, std::string_view(entry.provider_)},
      std::pair{3, std::string_view(entry.model_)},
      std::pair{4, std::string_view(entry.registry_generation_)},
      std::pair{5, std::string_view(entry.entry_version_)},
      std::pair{6, std::string_view(entry.endpoint_adapter_)},
      std::pair{10, capability_review_name(entry.streaming_review_)},
      std::pair{11, capability_review_name(entry.tool_calls_review_)},
      std::pair{12, capability_review_name(entry.structured_output_review_)},
      std::pair{16, registry_status_name(entry.status_)},
      std::pair{17, chat_support_name(entry.chat_support_status_)},
      std::pair{18, interaction_mode_name(entry.interaction_mode_)},
      std::pair{19, std::string_view(entry.model_family_)},
      std::pair{20, std::string_view(entry.support_reason_)},
      std::pair{21, std::string_view(entry.seed_digest_)},
  };
  for (const auto& [index, value] : text_values) {
    if (auto bound = bind_text(connection, insert.get(), index, value, "bind model registry entry"); !bound)
      return bound;
  }
  if (sqlite3_bind_int(insert.get(), 7, entry.streaming_chat_ ? 1 : 0) != SQLITE_OK ||
      sqlite3_bind_int(insert.get(), 8, entry.tool_calls_ ? 1 : 0) != SQLITE_OK ||
      sqlite3_bind_int(insert.get(), 9, entry.structured_output_ ? 1 : 0) != SQLITE_OK ||
      (entry.context_limit_ ? sqlite3_bind_int64(insert.get(), 13, static_cast<sqlite3_int64>(*entry.context_limit_))
                            : sqlite3_bind_null(insert.get(), 13)) != SQLITE_OK ||
      (entry.output_limit_ ? sqlite3_bind_int64(insert.get(), 14, static_cast<sqlite3_int64>(*entry.output_limit_))
                           : sqlite3_bind_null(insert.get(), 14)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 15, static_cast<sqlite3_int64>(entry.priority_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 22, to_milliseconds(entry.created_at_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind model registry entry values"));
  if (auto bound = bind_optional_timestamp(connection, insert.get(), 23, entry.retired_at_, "bind registry retirement"); !bound)
    return bound;
  if (sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert model registry entry"));

  statement verify;
  if (auto prepared = verify.prepare(connection, R"sql(
SELECT provider, model, registry_generation, entry_version, endpoint_adapter,
       streaming_chat, tool_calls, structured_output,
       streaming_review, tool_calls_review, structured_output_review,
       context_limit, output_limit,
       priority, status, chat_support_status, interaction_mode, model_family,
       support_reason, seed_digest, created_at, retired_at
FROM model_registry_entries WHERE id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, verify.get(), 1, entry.id_, "bind registry replay id"); !bound)
    return bound;
  if (sqlite3_step(verify.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::conflict, "registry identity conflicts with an existing seed"));
  const auto optional_size = [&](int column) -> std::optional<std::size_t> {
    return sqlite3_column_type(verify.get(), column) == SQLITE_NULL
               ? std::nullopt
               : std::optional{static_cast<std::size_t>(sqlite3_column_int64(verify.get(), column))};
  };
  const auto status = required_text(verify.get(), 14, "model_registry_entries.status");
  if (optional_text(verify.get(), 0) != std::optional{entry.provider_} ||
      optional_text(verify.get(), 1) != std::optional{entry.model_} ||
      optional_text(verify.get(), 2) != std::optional{entry.registry_generation_} ||
      optional_text(verify.get(), 3) != std::optional{entry.entry_version_} ||
      optional_text(verify.get(), 4) != std::optional{entry.endpoint_adapter_} ||
      (sqlite3_column_int(verify.get(), 5) != 0) != entry.streaming_chat_ ||
      (sqlite3_column_int(verify.get(), 6) != 0) != entry.tool_calls_ ||
      (sqlite3_column_int(verify.get(), 7) != 0) != entry.structured_output_ ||
      optional_text(verify.get(), 8) != std::optional{std::string(capability_review_name(entry.streaming_review_))} ||
      optional_text(verify.get(), 9) != std::optional{std::string(capability_review_name(entry.tool_calls_review_))} ||
      optional_text(verify.get(), 10) != std::optional{std::string(capability_review_name(entry.structured_output_review_))} ||
      optional_size(11) != entry.context_limit_ || optional_size(12) != entry.output_limit_ ||
      static_cast<std::size_t>(sqlite3_column_int64(verify.get(), 13)) != entry.priority_ || !status ||
      *status != registry_status_name(entry.status_) ||
      optional_text(verify.get(), 15) != std::optional{std::string(chat_support_name(entry.chat_support_status_))} ||
      optional_text(verify.get(), 16) != std::optional{std::string(interaction_mode_name(entry.interaction_mode_))} ||
      optional_text(verify.get(), 17) != std::optional{entry.model_family_} ||
      optional_text(verify.get(), 18) != std::optional{entry.support_reason_} ||
      optional_text(verify.get(), 19) != std::optional{entry.seed_digest_} ||
      from_milliseconds(sqlite3_column_int64(verify.get(), 20)) != entry.created_at_ ||
      column_timestamp(verify.get(), 21) != entry.retired_at_)
    return std::unexpected(error(error_code::conflict, "registry seed replay disagrees with durable provenance"));
  return {};
}

auto insert_discovery_snapshot(sqlite3* connection, const model_discovery_snapshot& snapshot) -> std::expected<void, error> {
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO model_discovery_snapshots (
    id, source, principal, request_id, status, failure_class, catalog_digest,
    discovered_count, qualified_count, unqualified_count, started_at, completed_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, insert.get(), 1, snapshot.id_, "bind discovery snapshot id"); !bound)
    return bound;
  if (auto bound = bind_text(connection, insert.get(), 2, discovery_source_name(snapshot.source_), "bind discovery source");
      !bound)
    return bound;
  for (const auto& [index, value] : std::array{std::pair{3, &snapshot.principal_}, std::pair{4, &snapshot.request_id_},
                                               std::pair{6, &snapshot.failure_class_}, std::pair{7, &snapshot.catalog_digest_}}) {
    if (auto bound = bind_optional_text(connection, insert.get(), index, *value, "bind discovery optional value"); !bound)
      return bound;
  }
  if (auto bound = bind_text(connection, insert.get(), 5, discovery_status_name(snapshot.status_), "bind discovery status");
      !bound)
    return bound;
  if (sqlite3_bind_int64(insert.get(), 8, static_cast<sqlite3_int64>(snapshot.discovered_count_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 9, static_cast<sqlite3_int64>(snapshot.qualified_count_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 10, static_cast<sqlite3_int64>(snapshot.unqualified_count_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 11, to_milliseconds(snapshot.started_at_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind discovery snapshot counts"));
  if (auto bound = bind_optional_timestamp(connection, insert.get(), 12, snapshot.completed_at_, "bind discovery completion");
      !bound)
    return bound;
  if (sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert model discovery snapshot"));
  return {};
}

auto find_discovery_snapshot(sqlite3* connection, std::string_view id)
    -> std::expected<std::optional<model_discovery_snapshot>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, source, principal, request_id, status, failure_class, catalog_digest,
       discovered_count, qualified_count, unqualified_count, started_at, completed_at
FROM model_discovery_snapshots WHERE id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind discovery snapshot replay id"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read discovery snapshot replay"));
  const auto source = required_text(query.get(), 1, "model_discovery_snapshots.source");
  const auto status = required_text(query.get(), 4, "model_discovery_snapshots.status");
  if (!source || !status)
    return std::unexpected(!source ? std::move(source.error()) : std::move(status.error()));
  const auto parsed_status = *status == "running"     ? model_discovery_status::running
                             : *status == "succeeded" ? model_discovery_status::succeeded
                                                      : model_discovery_status::failed;
  return model_discovery_snapshot{
      .id_                = *required_text(query.get(), 0, "model_discovery_snapshots.id"),
      .source_            = *source == "startup" ? model_discovery_source::startup : model_discovery_source::manual,
      .principal_         = optional_text(query.get(), 2),
      .request_id_        = optional_text(query.get(), 3),
      .status_            = parsed_status,
      .failure_class_     = optional_text(query.get(), 5),
      .catalog_digest_    = optional_text(query.get(), 6),
      .discovered_count_  = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 7)),
      .qualified_count_   = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 8)),
      .unqualified_count_ = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 9)),
      .started_at_        = from_milliseconds(sqlite3_column_int64(query.get(), 10)),
      .completed_at_      = column_timestamp(query.get(), 11),
  };
}

auto read_generation(sqlite3_stmt* row) -> std::expected<model_route_generation, error> {
  auto id         = required_text(row, 0, "model_route_generations.id");
  auto snapshot   = required_text(row, 1, "model_route_generations.snapshot_id");
  auto registry   = required_text(row, 2, "model_route_generations.registry_generation");
  auto version    = required_text(row, 3, "model_route_generations.qualification_version");
  auto set_digest = required_text(row, 4, "model_route_generations.qualification_set_digest");
  if (!id || !snapshot || !registry || !version || !set_digest)
    return std::unexpected(error(error_code::sqlite, "model route generation row is malformed"));
  return model_route_generation{
      .id_                       = std::move(*id),
      .snapshot_id_              = std::move(*snapshot),
      .registry_generation_      = std::move(*registry),
      .qualification_version_    = std::move(*version),
      .qualification_set_digest_ = std::move(*set_digest),
      .active_                   = sqlite3_column_int(row, 5) != 0,
      .created_at_               = from_milliseconds(sqlite3_column_int64(row, 6)),
      .activated_at_             = column_timestamp(row, 7),
  };
}

} // namespace

model_registry_repository::model_registry_repository(database& target, catalog_revision_hook hook) noexcept
    : _database(&target), _hook(std::move(hook)) {
}

auto model_registry_repository::notify_catalog_revision(std::uint64_t sequence) const -> void {
  catalog_revision_hook hook;
  {
    std::scoped_lock lock(_hook_mutex);
    hook = _hook;
  }
  if (hook)
    hook(sequence);
}

auto model_registry_repository::reconcile(std::span<const model_registry_entry> entries) -> std::expected<void, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot reconcile registry on a closed database"));
  if (entries.empty())
    return std::unexpected(error(error_code::invalid_data, "reviewed registry generation is empty"));
  const auto&                                   generation = entries.front().registry_generation_;
  std::set<std::string>                         ids;
  std::set<std::pair<std::string, std::string>> identities;
  for (const auto& entry : entries) {
    if (!is_canonical_uuid_v7(entry.id_) || entry.registry_generation_ != generation || generation.empty() ||
        entry.provider_.empty() || entry.model_.empty() || entry.entry_version_.empty() || entry.seed_digest_.size() != 64U ||
        !std::ranges::all_of(entry.seed_digest_, is_lower_hex) || !ids.insert(entry.id_).second ||
        !identities.emplace(entry.provider_, entry.model_).second ||
        entry.streaming_chat_ != (entry.streaming_review_ == model_capability_review::supported) ||
        entry.tool_calls_ != (entry.tool_calls_review_ == model_capability_review::supported) ||
        entry.structured_output_ != (entry.structured_output_review_ == model_capability_review::supported))
      return std::unexpected(error(error_code::invalid_data, "reviewed registry generation is incomplete or conflicting"));
  }
  writer_transaction transaction(_database->_impl->connection);
  if (auto begun = transaction.begin("begin model registry reconciliation"); !begun)
    return begun;
  bool      changed = false;
  statement active;
  if (auto prepared =
          active.prepare(_database->_impl->connection, "SELECT id FROM model_registry_entries WHERE status = 'active'");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  std::vector<std::string> superseded_ids;
  while (sqlite3_step(active.get()) == SQLITE_ROW) {
    auto id = required_text(active.get(), 0, "model_registry_entries.id");
    if (!id)
      return std::unexpected(std::move(id.error()));
    if (!ids.contains(*id))
      superseded_ids.push_back(std::move(*id));
  }
  for (const auto& id : superseded_ids) {
    statement retire;
    if (auto prepared =
            retire.prepare(_database->_impl->connection, "UPDATE model_registry_entries SET status = 'retired', retired_at = ?1 "
                                                         "WHERE id = ?2 AND status = 'active'");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (sqlite3_bind_int64(retire.get(), 1, to_milliseconds(entries.front().created_at_)) != SQLITE_OK)
      return std::unexpected(sqlite_error(_database->_impl->connection, "bind removed registry retirement"));
    if (auto bound = bind_text(_database->_impl->connection, retire.get(), 2, id, "bind removed registry entry"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(retire.get()) != SQLITE_DONE)
      return std::unexpected(constraint_error(_database->_impl->connection, "retire removed registry entry"));
    changed = changed || sqlite3_changes(_database->_impl->connection) != 0;
  }
  for (const auto& entry : entries) {
    if (entry.status_ == model_registry_status::active) {
      statement supersede;
      if (auto prepared = supersede.prepare(_database->_impl->connection, R"sql(
UPDATE model_registry_entries SET status = 'retired', retired_at = ?1
WHERE provider = ?2 AND model = ?3 AND status = 'active' AND id <> ?4
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (sqlite3_bind_int64(supersede.get(), 1, to_milliseconds(entry.created_at_)) != SQLITE_OK)
        return std::unexpected(sqlite_error(_database->_impl->connection, "bind superseded registry retirement"));
      for (const auto& [index, value] :
           std::array{std::pair{2, std::string_view(entry.provider_)}, std::pair{3, std::string_view(entry.model_)},
                      std::pair{4, std::string_view(entry.id_)}}) {
        if (auto bound =
                bind_text(_database->_impl->connection, supersede.get(), index, value, "bind superseded registry identity");
            !bound)
          return bound;
      }
      if (sqlite3_step(supersede.get()) != SQLITE_DONE)
        return std::unexpected(constraint_error(_database->_impl->connection, "retire superseded registry entry"));
      changed = changed || sqlite3_changes(_database->_impl->connection) != 0;
    }
    if (entry.status_ == model_registry_status::retired) {
      statement retire;
      if (auto prepared = retire.prepare(_database->_impl->connection, R"sql(
UPDATE model_registry_entries
SET status = 'retired', retired_at = ?1
WHERE id = ?2 AND status = 'active'
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_optional_timestamp(_database->_impl->connection, retire.get(), 1, entry.retired_at_,
                                               "bind registry retirement reconciliation");
          !bound)
        return bound;
      if (auto bound = bind_text(_database->_impl->connection, retire.get(), 2, entry.id_, "bind retired registry entry id");
          !bound)
        return bound;
      if (sqlite3_step(retire.get()) != SQLITE_DONE)
        return std::unexpected(constraint_error(_database->_impl->connection, "retire model registry entry"));
      changed = changed || sqlite3_changes(_database->_impl->connection) != 0;
    }
    const auto before = sqlite3_total_changes(_database->_impl->connection);
    if (auto inserted = insert_registry_entry(_database->_impl->connection, entry); !inserted)
      return inserted;
    changed = changed || sqlite3_total_changes(_database->_impl->connection) != before;
  }
  std::optional<std::uint64_t> revision_sequence;
  if (changed) {
    const auto& newest = entries.back();
    auto appended      = append_catalog_revision(_database->_impl->connection, model_catalog_revision_source::manifest_reconciled,
                                                 newest.registry_generation_, std::nullopt, std::nullopt, "manifest_changed",
                                                 "reviewed_manifest_reconciled", newest.created_at_);
    if (!appended)
      return std::unexpected(std::move(appended.error()));
    revision_sequence = *appended;
  }
  if (auto committed = transaction.commit("commit model registry reconciliation"); !committed)
    return committed;
  if (revision_sequence)
    notify_catalog_revision(*revision_sequence);
  return {};
}

auto model_registry_repository::registry_entries(std::string_view generation) const
    -> std::expected<std::vector<model_registry_entry>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read registry from a closed database"));
  statement query;
  if (auto prepared = query.prepare(_database->_impl->connection, R"sql(
SELECT id, provider, model, registry_generation, entry_version, endpoint_adapter,
       streaming_chat, tool_calls, structured_output,
       streaming_review, tool_calls_review, structured_output_review,
       context_limit, output_limit,
       priority, status, chat_support_status, interaction_mode, model_family,
       support_reason, seed_digest, created_at, retired_at
FROM model_registry_entries
WHERE registry_generation = ?1
ORDER BY priority, provider, model
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(_database->_impl->connection, query.get(), 1, generation, "bind registry generation"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<model_registry_entry> result;
  while (sqlite3_step(query.get()) == SQLITE_ROW) {
    const auto status = required_text(query.get(), 15, "model_registry_entries.status");
    if (!status)
      return std::unexpected(std::move(status.error()));
    const auto optional_size = [&](int column) -> std::optional<std::size_t> {
      return sqlite3_column_type(query.get(), column) == SQLITE_NULL
                 ? std::nullopt
                 : std::optional{static_cast<std::size_t>(sqlite3_column_int64(query.get(), column))};
    };
    result.push_back(model_registry_entry{
        .id_                  = *required_text(query.get(), 0, "model_registry_entries.id"),
        .provider_            = *required_text(query.get(), 1, "model_registry_entries.provider"),
        .model_               = *required_text(query.get(), 2, "model_registry_entries.model"),
        .registry_generation_ = *required_text(query.get(), 3, "model_registry_entries.registry_generation"),
        .entry_version_       = *required_text(query.get(), 4, "model_registry_entries.entry_version"),
        .endpoint_adapter_    = *required_text(query.get(), 5, "model_registry_entries.endpoint_adapter"),
        .streaming_chat_      = sqlite3_column_int(query.get(), 6) != 0,
        .tool_calls_          = sqlite3_column_int(query.get(), 7) != 0,
        .structured_output_   = sqlite3_column_int(query.get(), 8) != 0,
        .streaming_review_ = parse_capability_review(*required_text(query.get(), 9, "model_registry_entries.streaming_review")),
        .tool_calls_review_ =
            parse_capability_review(*required_text(query.get(), 10, "model_registry_entries.tool_calls_review")),
        .structured_output_review_ =
            parse_capability_review(*required_text(query.get(), 11, "model_registry_entries.structured_output_review")),
        .context_limit_       = optional_size(12),
        .output_limit_        = optional_size(13),
        .priority_            = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 14)),
        .status_              = *status == "active" ? model_registry_status::active : model_registry_status::retired,
        .chat_support_status_ = *required_text(query.get(), 16, "model_registry_entries.chat_support_status") == "supported"
                                    ? model_chat_support::supported
                                    : model_chat_support::unsupported,
        .interaction_mode_    = *required_text(query.get(), 17, "model_registry_entries.interaction_mode") == "text_chat"
                                    ? model_interaction_mode::text_chat
                                    : model_interaction_mode::image,
        .model_family_        = *required_text(query.get(), 18, "model_registry_entries.model_family"),
        .support_reason_      = *required_text(query.get(), 19, "model_registry_entries.support_reason"),
        .seed_digest_         = *required_text(query.get(), 20, "model_registry_entries.seed_digest"),
        .created_at_          = from_milliseconds(sqlite3_column_int64(query.get(), 21)),
        .retired_at_          = column_timestamp(query.get(), 22),
    });
  }
  if (sqlite3_errcode(_database->_impl->connection) != SQLITE_OK && sqlite3_errcode(_database->_impl->connection) != SQLITE_DONE)
    return std::unexpected(sqlite_error(_database->_impl->connection, "read model registry entries"));
  return result;
}

auto model_registry_repository::replay_refresh(const rpc_request_identity& request) const
    -> std::expected<std::optional<model_discovery_snapshot>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot replay refresh on a closed database"));
  if (request.principal_.empty() || request.api_version_.empty() || request.service_.empty() || request.method_.empty() ||
      !is_canonical_uuid_v7(request.request_id_) || request.request_sha256_.size() != 64U ||
      !std::ranges::all_of(request.request_sha256_, is_lower_hex))
    return std::unexpected(error(error_code::invalid_data, "authenticated RPC operation identity is invalid"));
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT api_version, service, method, request_sha256, status, response_ref
FROM rpc_requests WHERE principal = ?1 AND request_id = ?2
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, request.principal_, "bind refresh replay principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, request.request_id_, "bind refresh replay request id"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read refresh replay ledger"));
  const auto api     = required_text(query.get(), 0, "rpc_requests.api_version");
  const auto service = required_text(query.get(), 1, "rpc_requests.service");
  const auto method  = required_text(query.get(), 2, "rpc_requests.method");
  const auto hash    = required_text(query.get(), 3, "rpc_requests.request_sha256");
  const auto status  = required_text(query.get(), 4, "rpc_requests.status");
  if (!api || !service || !method || !hash || !status)
    return std::unexpected(error(error_code::sqlite, "durable refresh request row is malformed"));
  if (*api != request.api_version_ || *service != request.service_ || *method != request.method_ ||
      *hash != request.request_sha256_)
    return std::unexpected(error(error_code::conflict, "request_id was already used for a different operation"));
  if (*status != "completed")
    return std::unexpected(error(error_code::invalid_state, "durable refresh request outcome is not replayable"));
  const auto response = required_text(query.get(), 5, "rpc_requests.response_ref");
  if (!response)
    return std::unexpected(std::move(response.error()));
  auto snapshot = find_discovery_snapshot(connection, *response);
  if (!snapshot)
    return std::unexpected(std::move(snapshot.error()));
  if (!*snapshot)
    return std::unexpected(error(error_code::sqlite, "refresh ledger references a missing discovery snapshot"));
  return std::move(**snapshot);
}

auto model_registry_repository::record_failed_refresh(const model_discovery_snapshot& snapshot) -> std::expected<void, error> {
  auto recorded = record_failed_refresh_impl(snapshot, nullptr);
  if (!recorded)
    return std::unexpected(std::move(recorded.error()));
  return {};
}

auto model_registry_repository::record_failed_refresh(const model_discovery_snapshot& snapshot,
                                                      const rpc_request_identity&     request)
    -> std::expected<model_discovery_snapshot, error> {
  return record_failed_refresh_impl(snapshot, &request);
}

auto model_registry_repository::record_failed_refresh_impl(const model_discovery_snapshot& snapshot,
                                                           const rpc_request_identity*     request)
    -> std::expected<model_discovery_snapshot, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot record refresh on a closed database"));
  if (snapshot.status_ != model_discovery_status::failed)
    return std::unexpected(error(error_code::invalid_data, "failed refresh requires a failed snapshot"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin failed model refresh"); !begun)
    return std::unexpected(std::move(begun.error()));
  std::optional<ledger_admission> ledger;
  if (request) {
    auto admitted = admit_ledger(connection, *request, snapshot.started_at_);
    if (!admitted)
      return std::unexpected(std::move(admitted.error()));
    ledger = std::move(*admitted);
    if (ledger->replay_ref) {
      auto replayed = find_discovery_snapshot(connection, *ledger->replay_ref);
      if (!replayed || !*replayed)
        return std::unexpected(replayed ? error(error_code::sqlite, "refresh ledger references a missing snapshot")
                                        : std::move(replayed.error()));
      return std::move(**replayed);
    }
  }
  if (auto disabled = execute_sql(connection, "UPDATE model_route_generations SET active = 0 WHERE active = 1",
                                  "disable model admission after failed refresh");
      !disabled)
    return std::unexpected(std::move(disabled.error()));
  if (auto inserted = insert_discovery_snapshot(connection, snapshot); !inserted)
    return std::unexpected(std::move(inserted.error()));
  auto registry_generation = latest_registry_generation(connection);
  if (!registry_generation)
    return std::unexpected(std::move(registry_generation.error()));
  auto revision_sequence =
      append_catalog_revision(connection, model_catalog_revision_source::refresh_failed, *registry_generation, snapshot.id_,
                              std::nullopt, "refresh_failed", *snapshot.failure_class_, *snapshot.completed_at_);
  if (!revision_sequence)
    return std::unexpected(std::move(revision_sequence.error()));
  if (ledger) {
    if (auto completed =
            complete_ledger(connection, ledger->row_id, "centurion.store.ModelRefresh", snapshot.id_, *snapshot.completed_at_);
        !completed)
      return std::unexpected(std::move(completed.error()));
  }
  if (auto committed = transaction.commit("commit failed model refresh"); !committed)
    return std::unexpected(std::move(committed.error()));
  notify_catalog_revision(*revision_sequence);
  return snapshot;
}

auto model_registry_repository::activate_refresh(const successful_model_refresh& refresh) -> std::expected<void, error> {
  auto activated = activate_refresh_impl(refresh, nullptr);
  if (!activated)
    return std::unexpected(std::move(activated.error()));
  return {};
}

auto model_registry_repository::activate_refresh(const successful_model_refresh& refresh, const rpc_request_identity& request)
    -> std::expected<model_discovery_snapshot, error> {
  return activate_refresh_impl(refresh, &request);
}

auto model_registry_repository::activate_refresh_impl(const successful_model_refresh& refresh,
                                                      const rpc_request_identity*     request)
    -> std::expected<model_discovery_snapshot, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot activate refresh on a closed database"));
  if (refresh.snapshot_.status_ != model_discovery_status::succeeded ||
      refresh.snapshot_.id_ != refresh.generation_.snapshot_id_ || !refresh.generation_.active_ ||
      refresh.snapshot_.discovered_count_ != refresh.entries_.size() ||
      refresh.snapshot_.qualified_count_ != refresh.routes_.size())
    return std::unexpected(error(error_code::invalid_data, "successful refresh aggregate is inconsistent"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin successful model refresh"); !begun)
    return std::unexpected(std::move(begun.error()));
  std::optional<ledger_admission> ledger;
  if (request) {
    auto admitted = admit_ledger(connection, *request, refresh.snapshot_.started_at_);
    if (!admitted)
      return std::unexpected(std::move(admitted.error()));
    ledger = std::move(*admitted);
    if (ledger->replay_ref) {
      auto replayed = find_discovery_snapshot(connection, *ledger->replay_ref);
      if (!replayed || !*replayed)
        return std::unexpected(replayed ? error(error_code::sqlite, "refresh ledger references a missing snapshot")
                                        : std::move(replayed.error()));
      return std::move(**replayed);
    }
  }
  if (auto disabled = execute_sql(connection, "UPDATE model_route_generations SET active = 0 WHERE active = 1",
                                  "deactivate previous model generation");
      !disabled)
    return std::unexpected(std::move(disabled.error()));
  if (auto inserted = insert_discovery_snapshot(connection, refresh.snapshot_); !inserted)
    return std::unexpected(std::move(inserted.error()));
  statement entry;
  if (auto prepared = entry.prepare(connection, R"sql(
INSERT INTO model_discovery_entries
  (snapshot_id, ordinal, provider, model, qualification_status, qualification_reason)
VALUES (?1, ?2, ?3, ?4, ?5, ?6)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& value : refresh.entries_) {
    sqlite3_reset(entry.get());
    sqlite3_clear_bindings(entry.get());
    if (value.snapshot_id_ != refresh.snapshot_.id_)
      return std::unexpected(error(error_code::invalid_data, "discovery entry belongs to another snapshot"));
    for (const auto& [index, text_value] : std::array{
             std::pair{1, std::string_view(value.snapshot_id_)}, std::pair{3, std::string_view(value.provider_)},
             std::pair{4, std::string_view(value.model_)}, std::pair{5, qualification_status_name(value.qualification_status_)},
             std::pair{6, std::string_view(value.qualification_reason_)}}) {
      if (auto bound = bind_text(connection, entry.get(), index, text_value, "bind discovery entry"); !bound)
        return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(entry.get(), 2, static_cast<sqlite3_int64>(value.ordinal_)) != SQLITE_OK ||
        sqlite3_step(entry.get()) != SQLITE_DONE)
      return std::unexpected(constraint_error(connection, "insert model discovery entry"));
  }
  statement generation;
  if (auto prepared = generation.prepare(connection, R"sql(
INSERT INTO model_route_generations
  (id, snapshot_id, registry_generation, qualification_version,
   qualification_set_digest, active, created_at, activated_at)
VALUES (?1, ?2, ?3, ?4, ?5, 1, ?6, ?7)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] : std::array{std::pair{1, std::string_view(refresh.generation_.id_)},
                                               std::pair{2, std::string_view(refresh.generation_.snapshot_id_)},
                                               std::pair{3, std::string_view(refresh.generation_.registry_generation_)},
                                               std::pair{4, std::string_view(refresh.generation_.qualification_version_)},
                                               std::pair{5, std::string_view(refresh.generation_.qualification_set_digest_)}}) {
    if (auto bound = bind_text(connection, generation.get(), index, value, "bind route generation"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(generation.get(), 6, to_milliseconds(refresh.generation_.created_at_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind route generation creation"));
  if (auto bound = bind_optional_timestamp(connection, generation.get(), 7, refresh.generation_.activated_at_,
                                           "bind route generation activation");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(generation.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert model route generation"));

  statement route;
  if (auto prepared = route.prepare(connection, R"sql(
INSERT INTO model_qualified_routes (
    generation_id, ordinal, registry_entry_id, discovery_entry_ordinal,
    provider, model, endpoint_adapter, qualification_hash
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& value : refresh.routes_) {
    sqlite3_reset(route.get());
    sqlite3_clear_bindings(route.get());
    if (value.generation_id_ != refresh.generation_.id_)
      return std::unexpected(error(error_code::invalid_data, "qualified route belongs to another generation"));
    for (const auto& [index, text_value] :
         std::array{std::pair{1, std::string_view(value.generation_id_)},
                    std::pair{3, std::string_view(value.registry_entry_id_)}, std::pair{5, std::string_view(value.provider_)},
                    std::pair{6, std::string_view(value.model_)}, std::pair{7, std::string_view(value.endpoint_adapter_)},
                    std::pair{8, std::string_view(value.qualification_hash_)}}) {
      if (auto bound = bind_text(connection, route.get(), index, text_value, "bind qualified route"); !bound)
        return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(route.get(), 2, static_cast<sqlite3_int64>(value.ordinal_)) != SQLITE_OK ||
        sqlite3_bind_int64(route.get(), 4, static_cast<sqlite3_int64>(value.discovery_entry_ordinal_)) != SQLITE_OK ||
        sqlite3_step(route.get()) != SQLITE_DONE)
      return std::unexpected(constraint_error(connection, "insert qualified model route"));
  }
  auto revision_sequence = append_catalog_revision(
      connection, model_catalog_revision_source::refresh_succeeded, refresh.generation_.registry_generation_,
      refresh.snapshot_.id_, refresh.generation_.id_, refresh.routes_.empty() ? "no_qualified_routes" : "executable_generation",
      refresh.entries_.empty() ? "empty_catalog" : "refresh_succeeded", *refresh.snapshot_.completed_at_);
  if (!revision_sequence)
    return std::unexpected(std::move(revision_sequence.error()));
  if (ledger) {
    if (auto completed = complete_ledger(connection, ledger->row_id, "centurion.store.ModelRefresh", refresh.snapshot_.id_,
                                         *refresh.snapshot_.completed_at_);
        !completed)
      return std::unexpected(std::move(completed.error()));
  }
  if (auto committed = transaction.commit("commit successful model refresh"); !committed)
    return std::unexpected(std::move(committed.error()));
  notify_catalog_revision(*revision_sequence);
  return refresh.snapshot_;
}

auto model_registry_repository::active_generation() const -> std::expected<std::optional<model_route_generation>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read model generation from a closed database"));
  statement query;
  if (auto prepared = query.prepare(_database->_impl->connection, R"sql(
SELECT id, snapshot_id, registry_generation, qualification_version,
       qualification_set_digest, active, created_at, activated_at
FROM model_route_generations WHERE active = 1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(_database->_impl->connection, "read active model generation"));
  auto value = read_generation(query.get());
  if (!value)
    return std::unexpected(std::move(value.error()));
  return std::move(*value);
}

auto model_registry_repository::generation_for_snapshot(std::string_view snapshot_id) const
    -> std::expected<std::optional<model_route_generation>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read model route generation from a closed database"));
  if (!is_canonical_uuid_v7(snapshot_id))
    return std::unexpected(error(error_code::invalid_data, "model discovery snapshot identity is invalid"));
  statement query;
  if (auto prepared = query.prepare(_database->_impl->connection, R"sql(
SELECT id, snapshot_id, registry_generation, qualification_version,
       qualification_set_digest, active, created_at, activated_at
FROM model_route_generations WHERE snapshot_id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(_database->_impl->connection, query.get(), 1, snapshot_id, "bind generation snapshot"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(_database->_impl->connection, "read model route generation by snapshot"));
  auto generation = read_generation(query.get());
  if (!generation)
    return std::unexpected(std::move(generation.error()));
  return std::optional<model_route_generation>{std::move(*generation)};
}

auto model_registry_repository::qualified_routes(std::string_view generation_id) const
    -> std::expected<std::vector<model_qualified_route>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read qualified routes from a closed database"));
  statement query;
  if (auto prepared = query.prepare(_database->_impl->connection, R"sql(
SELECT generation_id, ordinal, registry_entry_id, discovery_entry_ordinal,
       provider, model, endpoint_adapter, qualification_hash
FROM model_qualified_routes WHERE generation_id = ?1 ORDER BY ordinal
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(_database->_impl->connection, query.get(), 1, generation_id, "bind qualified generation"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<model_qualified_route> result;
  while (sqlite3_step(query.get()) == SQLITE_ROW) {
    result.push_back(model_qualified_route{
        .generation_id_           = *required_text(query.get(), 0, "model_qualified_routes.generation_id"),
        .ordinal_                 = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 1)),
        .registry_entry_id_       = *required_text(query.get(), 2, "model_qualified_routes.registry_entry_id"),
        .discovery_entry_ordinal_ = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 3)),
        .provider_                = *required_text(query.get(), 4, "model_qualified_routes.provider"),
        .model_                   = *required_text(query.get(), 5, "model_qualified_routes.model"),
        .endpoint_adapter_        = *required_text(query.get(), 6, "model_qualified_routes.endpoint_adapter"),
        .qualification_hash_      = *required_text(query.get(), 7, "model_qualified_routes.qualification_hash"),
    });
  }
  return result;
}

auto console_repository::start_agent_session(const new_agent_session& request) -> std::expected<agent_session, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot start agent session on a closed database"));
  if (request.id_.empty() || request.activity_id_.empty() || request.context_snapshot_id_.empty() ||
      request.model_profile_.empty() || request.maximum_model_attempts_ == 0U || request.maximum_model_tokens_ == 0U)
    return std::unexpected(error(error_code::invalid_data, "agent session fields and budgets must be non-empty"));
  auto* connection = _database->_impl->connection;
  if (auto existing = select_agent_session(connection, "activity_id", request.activity_id_); !existing)
    return std::unexpected(std::move(existing.error()));
  else if (*existing) {
    const auto& value = **existing;
    if (value.id_ != request.id_ || value.context_snapshot_id_ != request.context_snapshot_id_ ||
        value.model_profile_ != request.model_profile_ || value.maximum_model_attempts_ != request.maximum_model_attempts_ ||
        value.maximum_model_tokens_ != request.maximum_model_tokens_)
      return std::unexpected(error(error_code::conflict, "agent session replay disagrees with durable lineage"));
    return value;
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO agent_sessions
  (id, run_id, activity_id, context_snapshot_id, model_profile, status,
   maximum_model_attempts, maximum_model_tokens, started_at)
SELECT ?1, run_id, ?2, ?3, ?4, 'running', ?5, ?6, ?7
FROM agent_context_snapshots WHERE id = ?3 AND activity_id = ?2
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] :
       std::array{std::pair{1, std::string_view(request.id_)}, std::pair{2, std::string_view(request.activity_id_)},
                  std::pair{3, std::string_view(request.context_snapshot_id_)},
                  std::pair{4, std::string_view(request.model_profile_)}}) {
    if (auto bound = bind_text(connection, insert.get(), index, value, "bind new agent session"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert.get(), 5, static_cast<sqlite3_int64>(request.maximum_model_attempts_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 6, static_cast<sqlite3_int64>(request.maximum_model_tokens_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 7, to_milliseconds(request.started_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert agent session"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::not_found, "agent context snapshot does not match the requested activity"));
  auto created = select_agent_session(connection, "id", request.id_);
  if (!created || !*created)
    return std::unexpected(created ? error(error_code::sqlite, "inserted agent session is missing") : std::move(created.error()));
  return std::move(**created);
}

auto console_repository::admit_agent_session(const new_agent_admission& request) -> std::expected<admitted_agent_session, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot admit an agent session on a closed database"));
  if (request.principal_.empty() || !is_canonical_uuid_v7(request.tool_snapshot_id_) || !valid_tool_limits(request.tool_limits_))
    return std::unexpected(error(error_code::invalid_data, "agent tool admission principal, identity, or limits are invalid"));
  if (request.generalized_turn_) {
    const auto& turn = *request.generalized_turn_;
    if (!is_canonical_uuid_v7(turn.turn_id_) || !is_canonical_uuid_v7(turn.initial_checkpoint_id_) ||
        (turn.console_turn_id_ && !is_canonical_uuid_v7(*turn.console_turn_id_)) || !valid_sha256(turn.budget_sha256_) ||
        turn.budget_sha256_ != crypto::sha256_hex(turn.budget_json_))
      return std::unexpected(error(error_code::invalid_data, "generalized agent admission identity or budget is invalid"));
    if (auto valid = validate_canonical_json(_database->_impl->connection, turn.routing_authority_json_, 256U * 1024U, "object",
                                             "generalized routing authority");
        !valid)
      return std::unexpected(std::move(valid.error()));
    if (auto valid = validate_canonical_json(_database->_impl->connection, turn.budget_json_, 16384U, "object",
                                             "generalized global budget");
        !valid)
      return std::unexpected(std::move(valid.error()));
  }

  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin agent session and tool snapshot admission"); !begun)
    return std::unexpected(std::move(begun.error()));

  auto existing_session = select_agent_session(connection, "activity_id", request.session_.activity_id_);
  if (!existing_session)
    return std::unexpected(std::move(existing_session.error()));
  auto session = start_agent_session(request.session_);
  if (!session)
    return std::unexpected(std::move(session.error()));

  statement authority;
  if (auto prepared = authority.prepare(connection, R"sql(
SELECT contexts.console_session_id,
       selection.workspace_id, selection.workspace_revision,
       selection.workspace_grant_id, selection.grant_revision,
       workspaces.revision, workspaces.status,
       grants.workspace_id, grants.principal, grants.revision, grants.status, grants.expires_at,
       contexts.context_kind,
       runs.definition_id, definitions.name, definitions.version, definitions.default_policy_json,
       runs.control_generation, runs.cancellation_generation
FROM agent_context_snapshots contexts
INNER JOIN console_sessions consoles ON consoles.id = contexts.console_session_id
INNER JOIN workflow_runs runs ON runs.id = contexts.run_id
INNER JOIN workflow_definitions definitions ON definitions.id = runs.definition_id
LEFT JOIN console_session_workspaces selection
  ON selection.console_session_id = contexts.console_session_id AND selection.released_at IS NULL
LEFT JOIN workspaces ON workspaces.id = selection.workspace_id
LEFT JOIN workspace_grants grants ON grants.id = selection.workspace_grant_id
WHERE contexts.id = ?1 AND contexts.activity_id = ?2 AND consoles.owner_principal = ?3
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] : std::array{std::pair{1, std::string_view(request.session_.context_snapshot_id_)},
                                               std::pair{2, std::string_view(request.session_.activity_id_)},
                                               std::pair{3, std::string_view(request.principal_)}}) {
    if (auto bound = bind_text(connection, authority.get(), index, value, "bind agent tool admission authority"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_step(authority.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::not_found, "agent tool admission context owner was not found"));

  auto definition_id     = required_text(authority.get(), 13, "workflow_runs.definition_id");
  auto definition_name   = required_text(authority.get(), 14, "workflow_definitions.name");
  auto definition_policy = required_text(authority.get(), 16, "workflow_definitions.default_policy_json");
  if (!definition_id || !definition_name || !definition_policy)
    return std::unexpected(error(error_code::conflict, "agent tool admission definition ownership is incomplete"));
  const auto definition_version   = sqlite3_column_int64(authority.get(), 15);
  const auto retained_zero_tool   = *definition_id == interactive_chat_workflow_v1_definition_id &&
                                    *definition_name == interactive_chat_workflow_name &&
                                    definition_version == static_cast<sqlite3_int64>(interactive_chat_workflow_v1_version) &&
                                    *definition_policy == interactive_chat_workflow_v1_default_policy;
  const auto chat_read_policy     = *definition_name == interactive_chat_workflow_name &&
                                    ((*definition_id == interactive_chat_workflow_v2_definition_id &&
                                      definition_version == static_cast<sqlite3_int64>(interactive_chat_workflow_v2_version) &&
                                      *definition_policy == interactive_chat_workflow_v2_default_policy) ||
                                     (*definition_id == interactive_chat_workflow_definition_id &&
                                      definition_version == static_cast<sqlite3_int64>(interactive_chat_workflow_version) &&
                                      *definition_policy == interactive_chat_workflow_default_policy));
  const auto workflow_read_policy = *definition_name == workflow_agent_run_name &&
                                    ((*definition_id == workflow_agent_run_v1_definition_id &&
                                      definition_version == static_cast<sqlite3_int64>(workflow_agent_run_v1_version) &&
                                      *definition_policy == workflow_agent_run_v1_default_policy) ||
                                     (*definition_id == workflow_agent_run_definition_id &&
                                      definition_version == static_cast<sqlite3_int64>(workflow_agent_run_version) &&
                                      *definition_policy == workflow_agent_run_default_policy));
  const auto read_tool_policy     = chat_read_policy || workflow_read_policy;
  const auto generalized_definition =
      (*definition_id == interactive_chat_workflow_definition_id && *definition_name == interactive_chat_workflow_name &&
       definition_version == static_cast<sqlite3_int64>(interactive_chat_workflow_version) &&
       *definition_policy == interactive_chat_workflow_default_policy) ||
      (*definition_id == workflow_agent_run_definition_id && *definition_name == workflow_agent_run_name &&
       definition_version == static_cast<sqlite3_int64>(workflow_agent_run_version) &&
       *definition_policy == workflow_agent_run_default_policy);
  if (!retained_zero_tool && !read_tool_policy)
    return std::unexpected(error(error_code::conflict, "agent tool admission definition policy is not executable"));
  if (generalized_definition != request.generalized_turn_.has_value())
    return std::unexpected(error(error_code::conflict, "agent turn admission does not match the frozen definition version"));

  auto compiled = reconciled_workspace_read_definition(connection, request.session_.started_at_);
  if (!compiled)
    return std::unexpected(std::move(compiled.error()));

  const auto admit_generalized_turn =
      [&](const agent_tool_snapshot& tool_snapshot) -> std::expected<std::optional<agent_turn>, error> {
    if (!request.generalized_turn_)
      return std::nullopt;
    auto context = load_agent_context_snapshot(connection, request.session_.activity_id_);
    if (!context)
      return std::unexpected(std::move(context.error()));
    if (!*context || (**context).id_ != request.session_.context_snapshot_id_)
      return std::unexpected(error(error_code::conflict, "generalized admission context snapshot is unavailable"));
    const auto& turn = *request.generalized_turn_;
    if (turn.console_turn_id_ != (**context).turn_id_)
      return std::unexpected(error(error_code::conflict, "generalized turn and context lineage disagree"));
    std::vector<std::string> entry_references;
    entry_references.reserve((**context).entries_.size());
    for (const auto& entry : (**context).entries_)
      entry_references.push_back(entry.entry_id_);
    const std::vector              context_references{(**context).id_};
    const std::vector<std::string> empty_references;
    const auto references_json = std::format("{{\"artifacts\":[],\"context\":{},\"entries\":{},\"tool_calls\":[]}}",
                                             json_string_array(context_references), json_string_array(entry_references));
    const auto checkpoint_json = std::format(
        R"json({{"context":{{"kind":{},"snapshot_id":{},"snapshot_sha256":{}}},"definition":{{"id":{},"policy_sha256":{},"version":{}}},"record_version":2,"references":{},"remaining_budget":{},"routing":{},"tool":{{"snapshot_id":{},"snapshot_sha256":{}}}}})json",
        tool_json_string(agent_context_kind_name((**context).context_kind_)), tool_json_string((**context).id_),
        tool_json_string((**context).snapshot_sha256_), tool_json_string(*definition_id),
        tool_json_string(crypto::sha256_hex(*definition_policy)), definition_version, references_json, turn.budget_json_,
        turn.routing_authority_json_, tool_json_string(tool_snapshot.id_), tool_json_string(tool_snapshot.snapshot_sha256_));
    const auto checkpoint = new_agent_turn_checkpoint{
        .id_              = turn.initial_checkpoint_id_,
        .kind_            = agent_turn_checkpoint_kind::input,
        .checkpoint_json_ = checkpoint_json,
        .content_sha256_  = crypto::sha256_hex(checkpoint_json),
        .source_reference_sha256_ =
            agent_turn_checkpoint_source_digest(context_references, entry_references, empty_references, empty_references),
        .context_references_    = context_references,
        .entry_references_      = std::move(entry_references),
        .tool_call_references_  = {},
        .artifact_references_   = {},
        .remaining_budget_json_ = turn.budget_json_,
        .created_at_            = request.session_.started_at_,
    };
    agent_turn_repository turns(*_database);
    auto                  admitted = turns.admit({
        .id_                      = turn.turn_id_,
        .session_id_              = request.session_.id_,
        .console_turn_id_         = turn.console_turn_id_,
        .budget_json_             = turn.budget_json_,
        .budget_sha256_           = turn.budget_sha256_,
        .run_control_generation_  = static_cast<std::uint64_t>(sqlite3_column_int64(authority.get(), 17)),
        .cancellation_generation_ = static_cast<std::uint64_t>(sqlite3_column_int64(authority.get(), 18)),
        .deadline_at_             = turn.deadline_at_,
        .initial_checkpoint_      = checkpoint,
        .created_at_              = request.session_.started_at_,
    });
    if (!admitted)
      return std::unexpected(std::move(admitted.error()));
    return std::optional<agent_turn>{std::move(*admitted)};
  };

  if (*existing_session) {
    auto existing_snapshot = read_agent_tool_snapshot(connection, "session_id", session->id_);
    if (!existing_snapshot)
      return std::unexpected(std::move(existing_snapshot.error()));
    if (!*existing_snapshot)
      return std::unexpected(error(error_code::conflict, "existing agent session has no immutable tool snapshot"));
    if (retained_zero_tool && ((**existing_snapshot).authority_ || !(**existing_snapshot).entries_.empty()))
      return std::unexpected(error(error_code::conflict, "retained zero-tool definition has a tool-bearing snapshot"));
    const new_agent_tool_snapshot replay{
        .id_                     = request.tool_snapshot_id_,
        .session_id_             = session->id_,
        .authority_              = (**existing_snapshot).authority_,
        .limits_                 = request.tool_limits_,
        .include_workspace_read_ = !(**existing_snapshot).entries_.empty(),
        .created_at_             = request.session_.started_at_,
    };
    auto frozen = freeze_tool_snapshot_row(connection, replay, *compiled);
    if (!frozen)
      return std::unexpected(std::move(frozen.error()));
    auto generalized_turn = admit_generalized_turn(*frozen);
    if (!generalized_turn)
      return std::unexpected(std::move(generalized_turn.error()));
    if (auto committed = transaction.commit("commit exact agent admission replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return admitted_agent_session{
        .session_ = std::move(*session), .tool_snapshot_ = std::move(*frozen), .generalized_turn_ = std::move(*generalized_turn)};
  }

  std::optional<tool_snapshot_authority> frozen_authority;
  if (read_tool_policy && sqlite3_column_type(authority.get(), 1) != SQLITE_NULL) {
    auto context_kind       = required_text(authority.get(), 12, "agent_context_snapshots.context_kind");
    auto workspace_id       = required_text(authority.get(), 1, "console_session_workspaces.workspace_id");
    auto workspace_status   = required_text(authority.get(), 6, "workspaces.status");
    auto grant_id           = required_text(authority.get(), 3, "console_session_workspaces.workspace_grant_id");
    auto grant_workspace_id = required_text(authority.get(), 7, "workspace_grants.workspace_id");
    auto grant_principal    = required_text(authority.get(), 8, "workspace_grants.principal");
    auto grant_status       = required_text(authority.get(), 10, "workspace_grants.status");
    if (!context_kind || !workspace_id || !workspace_status || !grant_id || !grant_workspace_id || !grant_principal ||
        !grant_status)
      return std::unexpected(error(error_code::conflict, "selected workspace authority is incomplete"));
    const auto selected_workspace_revision = sqlite3_column_int64(authority.get(), 2);
    const auto selected_grant_revision     = sqlite3_column_int64(authority.get(), 4);
    const auto current_workspace_revision  = sqlite3_column_int64(authority.get(), 5);
    const auto current_grant_revision      = sqlite3_column_int64(authority.get(), 9);
    const auto grant_expired     = sqlite3_column_type(authority.get(), 11) != SQLITE_NULL &&
                                   sqlite3_column_int64(authority.get(), 11) <= to_milliseconds(request.session_.started_at_);
    const auto authority_current = *workspace_status == "active" && *grant_status == "active" &&
                                   *grant_principal == request.principal_ && *grant_workspace_id == *workspace_id &&
                                   selected_workspace_revision == current_workspace_revision &&
                                   selected_grant_revision == current_grant_revision && !grant_expired;
    if (!authority_current) {
      if (*context_kind != "workflow_run")
        return std::unexpected(error(error_code::conflict, "selected workspace authority is unavailable or stale"));
    } else {
      frozen_authority = tool_snapshot_authority{
          .workspace_id_       = std::move(*workspace_id),
          .workspace_revision_ = static_cast<std::uint64_t>(selected_workspace_revision),
          .workspace_grant_id_ = std::move(*grant_id),
          .grant_revision_     = static_cast<std::uint64_t>(selected_grant_revision),
      };
    }
  }

  const auto                    include_workspace_read = frozen_authority.has_value();
  const new_agent_tool_snapshot snapshot_request{
      .id_                     = request.tool_snapshot_id_,
      .session_id_             = session->id_,
      .authority_              = std::move(frozen_authority),
      .limits_                 = request.tool_limits_,
      .include_workspace_read_ = include_workspace_read,
      .created_at_             = request.session_.started_at_,
  };
  auto frozen = freeze_tool_snapshot_row(connection, snapshot_request, *compiled);
  if (!frozen)
    return std::unexpected(std::move(frozen.error()));
  auto generalized_turn = admit_generalized_turn(*frozen);
  if (!generalized_turn)
    return std::unexpected(std::move(generalized_turn.error()));
  if (auto committed = transaction.commit("commit agent session and tool snapshot admission"); !committed)
    return std::unexpected(std::move(committed.error()));
  return admitted_agent_session{
      .session_ = std::move(*session), .tool_snapshot_ = std::move(*frozen), .generalized_turn_ = std::move(*generalized_turn)};
}

auto console_repository::start_model_attempt(const start_model_attempt_request& request) -> std::expected<model_attempt, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot start model attempt on a closed database"));
  if (request.attempt_id_.empty() || request.dispatch_effect_id_.empty() || request.session_id_.empty() ||
      request.provider_.empty() || request.model_.empty() || request.endpoint_adapter_.empty() ||
      request.turn_routing_snapshot_id_.has_value() != request.turn_route_candidate_ordinal_.has_value() ||
      (request.turn_route_candidate_ordinal_ && *request.turn_route_candidate_ordinal_ == 0U))
    return std::unexpected(error(error_code::invalid_data, "model attempt route fields must be non-empty"));
  auto* connection = _database->_impl->connection;
  if (auto existing = select_model_attempt(connection, request.attempt_id_); !existing) {
    return std::unexpected(std::move(existing.error()));
  } else if (*existing) {
    const auto same_provenance = [](const std::optional<model_route_provenance>& left,
                                    const std::optional<model_route_provenance>& right) {
      return (!left && !right) || (left && right && left->registry_entry_version_ == right->registry_entry_version_ &&
                                   left->registry_generation_ == right->registry_generation_ &&
                                   left->discovery_snapshot_id_ == right->discovery_snapshot_id_ &&
                                   left->qualification_hash_ == right->qualification_hash_);
    };
    if (const auto& value = **existing;
        value.session_id_ != request.session_id_ || value.provider_ != request.provider_ || value.model_ != request.model_ ||
        value.endpoint_adapter_ != request.endpoint_adapter_ || value.routing_reason_ != request.routing_reason_ ||
        value.provider_request_id_ != request.provider_request_id_ || !same_provenance(value.provenance_, request.provenance_) ||
        value.turn_routing_snapshot_id_ != request.turn_routing_snapshot_id_ ||
        value.turn_route_candidate_ordinal_ != request.turn_route_candidate_ordinal_) {
      return std::unexpected(error(error_code::conflict, "model attempt replay disagrees with durable route"));
    } else {
      return value;
    }
  }
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin model attempt"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO model_attempts
  (id, session_id, ordinal, provider, model, endpoint_adapter, routing_reason, status,
   provider_request_id, started_at, registry_entry_version, registry_generation,
   discovery_snapshot_id, qualification_hash, turn_routing_snapshot_id, turn_route_candidate_ordinal)
SELECT ?1, id, coalesce((SELECT max(ordinal) + 1 FROM model_attempts WHERE session_id = ?2), 1),
       ?3, ?4, ?5, ?6, 'running', ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14
FROM agent_sessions
WHERE id = ?2 AND status = 'running'
  AND (SELECT count(*) FROM model_attempts WHERE session_id = ?2) < maximum_model_attempts
  AND NOT EXISTS (SELECT 1 FROM model_attempts WHERE session_id = ?2 AND status = 'running')
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] :
       std::array{std::pair{1, std::string_view(request.attempt_id_)}, std::pair{2, std::string_view(request.session_id_)},
                  std::pair{3, std::string_view(request.provider_)}, std::pair{4, std::string_view(request.model_)},
                  std::pair{5, std::string_view(request.endpoint_adapter_)},
                  std::pair{6, model_routing_reason_name(request.routing_reason_)}}) {
    if (auto bound = bind_text(connection, insert.get(), index, value, "bind model attempt"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (auto bound = bind_optional_text(connection, insert.get(), 7, request.provider_request_id_, "bind provider request id");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert.get(), 8, to_milliseconds(request.started_at_)) != SQLITE_OK ||
      bind_optional_text(connection, insert.get(), 9,
                         request.provenance_ ? std::optional{request.provenance_->registry_entry_version_} : std::nullopt,
                         "bind model attempt registry entry version")
              .has_value() == false ||
      bind_optional_text(connection, insert.get(), 10,
                         request.provenance_ ? std::optional{request.provenance_->registry_generation_} : std::nullopt,
                         "bind model attempt registry generation")
              .has_value() == false ||
      bind_optional_text(connection, insert.get(), 11,
                         request.provenance_ ? std::optional{request.provenance_->discovery_snapshot_id_} : std::nullopt,
                         "bind model attempt discovery snapshot")
              .has_value() == false ||
      bind_optional_text(connection, insert.get(), 12,
                         request.provenance_ ? std::optional{request.provenance_->qualification_hash_} : std::nullopt,
                         "bind model attempt qualification hash")
              .has_value() == false ||
      bind_optional_text(connection, insert.get(), 13, request.turn_routing_snapshot_id_,
                         "bind model attempt turn routing snapshot")
              .has_value() == false ||
      (request.turn_route_candidate_ordinal_
           ? sqlite3_bind_int64(insert.get(), 14, static_cast<sqlite3_int64>(*request.turn_route_candidate_ordinal_))
           : sqlite3_bind_null(insert.get(), 14)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert model attempt"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::invalid_state, "agent session is absent, terminal, or out of model attempts"));
  statement effect;
  if (auto prepared = effect.prepare(connection, R"sql(
INSERT INTO model_effects
  (id, attempt_id, ordinal, kind, provider_request_id, created_at)
VALUES (?1, ?2, 1, 'request_dispatched', ?3, ?4)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, effect.get(), 1, request.dispatch_effect_id_, "bind dispatch effect id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, effect.get(), 2, request.attempt_id_, "bind dispatch attempt id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, effect.get(), 3, request.provider_request_id_, "bind dispatch provider id");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(effect.get(), 4, to_milliseconds(request.started_at_)) != SQLITE_OK ||
      sqlite3_step(effect.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert dispatch model effect"));
  if (auto committed = transaction.commit("commit model attempt"); !committed)
    return std::unexpected(std::move(committed.error()));
  auto created = select_model_attempt(connection, request.attempt_id_);
  if (!created || !*created)
    return std::unexpected(created ? error(error_code::sqlite, "inserted model attempt is missing") : std::move(created.error()));
  return std::move(**created);
}

auto console_repository::finish_model_attempt(const finish_model_attempt_request& request,
                                              std::optional<std::string_view>     activity_result_json)
    -> std::expected<model_attempt, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot finish model attempt on a closed database"));
  const auto& effect               = request.effect_;
  const auto& usage                = request.usage_;
  const auto  pre_dispatch_failure = effect.ordinal_ == 1U && effect.kind_ == model_effect_kind::request_failed &&
                                     !effect.provider_request_id_ && !effect.content_sha256_ && !effect.finish_reason_ &&
                                     effect.failure_class_;
  if (effect.attempt_id_ != usage.attempt_id_ || effect.id_ != usage.effect_id_ ||
      (!pre_dispatch_failure && effect.ordinal_ != 2U) || effect.kind_ == model_effect_kind::request_dispatched ||
      usage.cached_tokens_ > usage.input_tokens_ ||
      (activity_result_json && effect.kind_ != model_effect_kind::response_complete))
    return std::unexpected(error(error_code::invalid_data, "terminal model effect and usage lineage is invalid"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin terminal model attempt"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto current = select_model_attempt(connection, effect.attempt_id_);
  if (!current)
    return std::unexpected(std::move(current.error()));
  if (!*current)
    return std::unexpected(error(error_code::not_found, "model attempt does not exist"));
  std::optional<std::string> durable_activity_result;
  if (activity_result_json) {
    statement proof;
    if (auto prepared = proof.prepare(connection, R"sql(
SELECT sessions.id, sessions.activity_id, activities.result_json,
       json_extract(?1, '$.agent_session_id'),
       json_extract(?1, '$.agent_activity_id'),
       json_extract(?1, '$.model_effect.attempt_id'),
       json_extract(?1, '$.model_effect.record_id'),
       json_extract(?1, '$.model_effect.content_sha256'),
       json_extract(?1, '$.model_effect.status'),
       json_extract(?1, '$.model_effect.final'),
       json_extract(?1, '$.model_effect.content'),
       json_type(?1, '$.model_effect.content')
FROM model_attempts attempts
JOIN agent_sessions sessions ON sessions.id = attempts.session_id
JOIN activities ON activities.id = sessions.activity_id
WHERE attempts.id = ?2 AND json_valid(?1)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, proof.get(), 1, *activity_result_json, "bind agent result proof"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, proof.get(), 2, effect.attempt_id_, "bind checkpoint attempt proof"); !bound)
      return std::unexpected(std::move(bound.error()));
    const auto proof_step = sqlite3_step(proof.get());
    if (proof_step == SQLITE_DONE)
      return std::unexpected(error(error_code::conflict, "agent result checkpoint has invalid attempt lineage or JSON"));
    if (proof_step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "validate agent result checkpoint"));
    const auto session_id        = required_text(proof.get(), 0, "agent_sessions.id");
    const auto activity_id       = required_text(proof.get(), 1, "agent_sessions.activity_id");
    durable_activity_result      = optional_text(proof.get(), 2);
    const auto cited_session     = required_text(proof.get(), 3, "agent_result.agent_session_id");
    const auto cited_activity    = required_text(proof.get(), 4, "agent_result.agent_activity_id");
    const auto cited_attempt     = required_text(proof.get(), 5, "agent_result.model_effect.attempt_id");
    const auto cited_effect      = required_text(proof.get(), 6, "agent_result.model_effect.record_id");
    const auto cited_digest      = required_text(proof.get(), 7, "agent_result.model_effect.content_sha256");
    const auto cited_status      = required_text(proof.get(), 8, "agent_result.model_effect.status");
    const auto canonical_content = required_text(proof.get(), 10, "agent_result.model_effect.content");
    const auto content_type      = required_text(proof.get(), 11, "agent_result.model_effect.content type");
    if (!session_id || !activity_id || !cited_session || !cited_activity || !cited_attempt || !cited_effect || !cited_digest ||
        !cited_status || !canonical_content || !content_type || *cited_session != *session_id ||
        *cited_activity != *activity_id || *cited_attempt != effect.attempt_id_ || *cited_effect != effect.id_ ||
        !effect.content_sha256_ || *cited_digest != *effect.content_sha256_ || *cited_status != "response_complete" ||
        sqlite3_column_int(proof.get(), 9) != 1 || *content_type != "object" ||
        crypto::sha256_hex(*canonical_content) != *effect.content_sha256_)
      return std::unexpected(
          error(error_code::conflict, "agent result checkpoint conflicts with session, attempt, effect, or content digest"));
  }
  if ((**current).status_ != model_attempt_status::running) {
    statement replay;
    if (auto prepared = replay.prepare(connection, R"sql(
SELECT count(*)
FROM model_effects e
INNER JOIN model_usage u ON u.effect_id = e.id AND u.attempt_id = e.attempt_id
WHERE e.id = ?1 AND e.attempt_id = ?2 AND e.ordinal = ?3 AND e.kind = ?4
  AND e.provider_request_id IS ?5 AND e.content_sha256 IS ?6
  AND e.finish_reason IS ?7 AND e.failure_class IS ?8
  AND u.id = ?9 AND u.input_tokens = ?10 AND u.output_tokens = ?11
  AND u.cached_tokens = ?12 AND u.latency_ms = ?13
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    for (const auto& [index, value] :
         std::array{std::pair{1, std::string_view(effect.id_)}, std::pair{2, std::string_view(effect.attempt_id_)},
                    std::pair{4, model_effect_kind_name(effect.kind_)}, std::pair{9, std::string_view(usage.id_)}}) {
      if (auto bound = bind_text(connection, replay.get(), index, value, "bind terminal attempt replay"); !bound)
        return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(replay.get(), 3, static_cast<sqlite3_int64>(effect.ordinal_)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind terminal replay ordinal"));
    const std::array replay_optionals{
        std::tuple{5, &effect.provider_request_id_, std::string_view("bind replay provider id")},
        std::tuple{6, &effect.content_sha256_, std::string_view("bind replay content digest")},
        std::tuple{7, &effect.finish_reason_, std::string_view("bind replay finish reason")},
        std::tuple{8, &effect.failure_class_, std::string_view("bind replay failure class")},
    };
    for (const auto& [index, value, context] : replay_optionals) {
      if (auto bound = bind_optional_text(connection, replay.get(), index, *value, context); !bound)
        return std::unexpected(std::move(bound.error()));
    }
    const std::array replay_counts{usage.input_tokens_, usage.output_tokens_, usage.cached_tokens_, usage.latency_ms_};
    for (std::size_t index = 0; index < replay_counts.size(); ++index) {
      if (sqlite3_bind_int64(replay.get(), static_cast<int>(index + 10U), static_cast<sqlite3_int64>(replay_counts[index])) !=
          SQLITE_OK)
        return std::unexpected(sqlite_error(connection, "bind terminal replay usage"));
    }
    if (sqlite3_step(replay.get()) != SQLITE_ROW || sqlite3_column_int64(replay.get(), 0) != 1)
      return std::unexpected(error(error_code::conflict, "model attempt terminal replay disagrees with durable effect"));
    if (activity_result_json && durable_activity_result != std::optional<std::string>(*activity_result_json))
      return std::unexpected(error(error_code::conflict, "agent result checkpoint replay disagrees with durable activity"));
    if (auto committed = transaction.commit("commit terminal model attempt replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return **current;
  }
  const auto target = effect.kind_ == model_effect_kind::response_complete    ? model_attempt_status::completed
                      : effect.kind_ == model_effect_kind::response_ambiguous ? model_attempt_status::ambiguous
                                                                              : model_attempt_status::failed;
  statement  insert_effect;
  if (auto prepared = insert_effect.prepare(connection, R"sql(
INSERT INTO model_effects
  (id, attempt_id, ordinal, kind, provider_request_id, content_sha256, finish_reason, failure_class, created_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] :
       std::array{std::pair{1, std::string_view(effect.id_)}, std::pair{2, std::string_view(effect.attempt_id_)},
                  std::pair{4, model_effect_kind_name(effect.kind_)}}) {
    if (auto bound = bind_text(connection, insert_effect.get(), index, value, "bind terminal model effect"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert_effect.get(), 3, static_cast<sqlite3_int64>(effect.ordinal_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind model effect ordinal"));
  const std::array optionals{
      std::tuple{5, &effect.provider_request_id_, std::string_view("bind effect provider id")},
      std::tuple{6, &effect.content_sha256_, std::string_view("bind effect content digest")},
      std::tuple{7, &effect.finish_reason_, std::string_view("bind effect finish reason")},
      std::tuple{8, &effect.failure_class_, std::string_view("bind effect failure class")},
  };
  for (const auto& [index, value, context] : optionals) {
    if (auto bound = bind_optional_text(connection, insert_effect.get(), index, *value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert_effect.get(), 9, to_milliseconds(effect.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert_effect.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert terminal model effect"));
  statement insert_usage;
  if (auto prepared = insert_usage.prepare(connection, R"sql(
INSERT INTO model_usage
  (id, attempt_id, effect_id, input_tokens, output_tokens, cached_tokens, latency_ms, created_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] :
       std::array{std::pair{1, std::string_view(usage.id_)}, std::pair{2, std::string_view(usage.attempt_id_)},
                  std::pair{3, std::string_view(usage.effect_id_)}}) {
    if (auto bound = bind_text(connection, insert_usage.get(), index, value, "bind model usage"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  const std::array integers{usage.input_tokens_, usage.output_tokens_, usage.cached_tokens_, usage.latency_ms_,
                            static_cast<std::size_t>(to_milliseconds(usage.created_at_))};
  for (std::size_t index = 0; index < integers.size(); ++index) {
    if (sqlite3_bind_int64(insert_usage.get(), static_cast<int>(index + 4U), static_cast<sqlite3_int64>(integers[index])) !=
        SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind model usage counter"));
  }
  if (sqlite3_step(insert_usage.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert model usage"));

  if (activity_result_json) {
    statement checkpoint;
    if (auto prepared = checkpoint.prepare(connection, R"sql(
UPDATE activities
SET result_json = ?1
WHERE id = (
  SELECT sessions.activity_id
  FROM model_attempts attempts
  INNER JOIN agent_sessions sessions ON sessions.id = attempts.session_id
  WHERE attempts.id = ?2 AND sessions.status = 'running'
)
AND status = 'running'
AND (result_json IS NULL OR result_json = ?1)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, checkpoint.get(), 1, *activity_result_json, "bind agent result checkpoint"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, checkpoint.get(), 2, effect.attempt_id_, "bind checkpoint model attempt"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(checkpoint.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
      return std::unexpected(error(error_code::conflict, "agent activity result checkpoint changed or lost lineage"));
  }
  statement close;
  if (auto prepared = close.prepare(connection, R"sql(
UPDATE model_attempts
SET status = ?1, failure_class = ?2, provider_request_id = coalesce(?3, provider_request_id), completed_at = ?4
WHERE id = ?5 AND status = 'running'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, close.get(), 1, model_attempt_status_name(target), "bind attempt terminal status");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, close.get(), 2, effect.failure_class_, "bind attempt failure class"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, close.get(), 3, effect.provider_request_id_, "bind attempt provider id");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(close.get(), 4, to_milliseconds(effect.created_at_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind attempt completion time"));
  if (auto bound = bind_text(connection, close.get(), 5, effect.attempt_id_, "bind terminal attempt id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(close.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "model attempt changed during terminal commit"));
  if (auto committed = transaction.commit("commit terminal model attempt"); !committed)
    return std::unexpected(std::move(committed.error()));
  auto finished = select_model_attempt(connection, effect.attempt_id_);
  if (!finished || !*finished)
    return std::unexpected(finished ? error(error_code::sqlite, "finished model attempt is missing")
                                    : std::move(finished.error()));
  return std::move(**finished);
}

auto console_repository::finish_agent_session(std::string_view session_id, agent_session_status status,
                                              std::optional<std::string_view> terminal_code, timestamp completed_at)
    -> std::expected<agent_session, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot finish agent session on a closed database"));
  if (status == agent_session_status::running || ((status == agent_session_status::completed) == terminal_code.has_value()))
    return std::unexpected(error(error_code::invalid_data, "agent session terminal status and code disagree"));
  auto* connection = _database->_impl->connection;
  auto  current    = select_agent_session(connection, "id", session_id);
  if (!current)
    return std::unexpected(std::move(current.error()));
  if (!*current)
    return std::unexpected(error(error_code::not_found, "agent session does not exist"));
  if ((**current).status_ != agent_session_status::running) {
    if ((**current).status_ != status ||
        (**current).terminal_code_ != (terminal_code ? std::optional<std::string>(*terminal_code) : std::nullopt))
      return std::unexpected(error(error_code::conflict, "agent session terminal replay disagrees with durable outcome"));
    return **current;
  }
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE agent_sessions SET status = ?1, terminal_code = ?2, completed_at = ?3
WHERE id = ?4 AND status = 'running'
  AND NOT EXISTS (SELECT 1 FROM model_attempts WHERE session_id = ?4 AND status = 'running')
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update.get(), 1, agent_session_status_name(status), "bind session terminal status");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_text(update.get(), 2, terminal_code ? terminal_code->data() : nullptr,
                        terminal_code ? static_cast<int>(terminal_code->size()) : 0, SQLITE_TRANSIENT) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 3, to_milliseconds(completed_at)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind session terminal values"));
  if (auto bound = bind_text(connection, update.get(), 4, session_id, "bind terminal session id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(update.get()) != SQLITE_DONE || sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "agent session changed during terminal commit"));
  auto finished = select_agent_session(connection, "id", session_id);
  if (!finished || !*finished)
    return std::unexpected(finished ? error(error_code::sqlite, "finished agent session is missing")
                                    : std::move(finished.error()));
  return std::move(**finished);
}

auto console_repository::inspect_agent_execution(std::string_view activity_id) const
    -> std::expected<std::optional<agent_execution_state>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot inspect agent execution on a closed database"));
  auto*     connection = _database->_impl->connection;
  statement activity;
  if (auto prepared = activity.prepare(connection, R"sql(
SELECT activities.result_json, definitions.id, definitions.version, definitions.default_policy_json
FROM activities
INNER JOIN workflow_runs runs ON runs.id = activities.run_id
INNER JOIN workflow_definitions definitions ON definitions.id = runs.definition_id
WHERE activities.id = ?1 AND activities.activity_type = 'agent.run'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, activity.get(), 1, activity_id, "bind agent execution activity"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto activity_step = sqlite3_step(activity.get());
  if (activity_step == SQLITE_DONE)
    return std::nullopt;
  if (activity_step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read agent execution activity"));
  auto definition_id     = required_text(activity.get(), 1, "workflow_definitions.id");
  auto definition_policy = required_text(activity.get(), 3, "workflow_definitions.default_policy_json");
  if (!definition_id || !definition_policy)
    return std::unexpected(definition_id ? std::move(definition_policy.error()) : std::move(definition_id.error()));
  const auto definition_version = sqlite3_column_int64(activity.get(), 2);
  if (definition_version < 0)
    return std::unexpected(error(error_code::invalid_data, "workflow definition version is negative"));
  agent_execution_state result{.workflow_definition_id_      = std::move(*definition_id),
                               .workflow_definition_version_ = static_cast<std::uint64_t>(definition_version),
                               .workflow_policy_json_        = std::move(*definition_policy),
                               .activity_result_json_        = optional_text(activity.get(), 0),
                               .session_                     = std::nullopt,
                               .generalized_turn_            = std::nullopt,
                               .model_attempts_              = {},
                               .consumed_model_tokens_       = 0U};
  auto                  session = select_agent_session(connection, "activity_id", activity_id);
  if (!session)
    return std::unexpected(std::move(session.error()));
  if (!*session)
    return result;
  result.session_ = **session;
  statement generalized_turn;
  if (auto prepared =
          generalized_turn.prepare(connection, "SELECT id FROM agent_turns WHERE session_id = ?1 ORDER BY ordinal DESC LIMIT 1");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, generalized_turn.get(), 1, (**session).id_, "bind execution generalized turn"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto generalized_step = sqlite3_step(generalized_turn.get());
  if (generalized_step == SQLITE_ROW) {
    auto turn_id = required_text(generalized_turn.get(), 0, "agent_turns.id");
    if (!turn_id)
      return std::unexpected(std::move(turn_id.error()));
    auto turn = select_agent_turn(connection, *turn_id);
    if (!turn || !*turn)
      return std::unexpected(turn ? error(error_code::conflict, "generalized execution turn disappeared")
                                  : std::move(turn.error()));
    result.generalized_turn_ = std::move(**turn);
  } else if (generalized_step != SQLITE_DONE) {
    return std::unexpected(sqlite_error(connection, "read execution generalized turn"));
  }
  statement attempts;
  if (auto prepared = attempts.prepare(connection, R"sql(
SELECT id, session_id, ordinal, provider, model, endpoint_adapter, routing_reason,
       status, failure_class, provider_request_id, started_at, completed_at,
       registry_entry_version, registry_generation, discovery_snapshot_id, qualification_hash,
       turn_routing_snapshot_id, turn_route_candidate_ordinal
FROM model_attempts WHERE session_id = ?1 ORDER BY ordinal
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, attempts.get(), 1, (**session).id_, "bind agent execution session"); !bound)
    return std::unexpected(std::move(bound.error()));
  while (sqlite3_step(attempts.get()) == SQLITE_ROW) {
    auto attempt = read_model_attempt_row(attempts.get());
    if (!attempt)
      return std::unexpected(std::move(attempt.error()));
    inspected_model_attempt inspected{.attempt_ = *attempt, .effects_ = {}, .usage_ = {}};
    statement               effects;
    if (auto prepared = effects.prepare(connection, R"sql(
SELECT id, attempt_id, ordinal, kind, provider_request_id, content_sha256,
       finish_reason, failure_class, created_at
FROM model_effects WHERE attempt_id = ?1 ORDER BY ordinal
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, effects.get(), 1, attempt->id_, "bind agent execution attempt"); !bound)
      return std::unexpected(std::move(bound.error()));
    while (sqlite3_step(effects.get()) == SQLITE_ROW) {
      auto effect = read_model_effect_row(effects.get());
      if (!effect)
        return std::unexpected(std::move(effect.error()));
      inspected.effects_.push_back(std::move(*effect));
    }
    statement usages;
    if (auto prepared = usages.prepare(connection, R"sql(
SELECT id, attempt_id, effect_id, input_tokens, output_tokens, cached_tokens, latency_ms, created_at
FROM model_usage WHERE attempt_id = ?1 ORDER BY created_at, id
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, usages.get(), 1, attempt->id_, "bind agent execution usage"); !bound)
      return std::unexpected(std::move(bound.error()));
    while (sqlite3_step(usages.get()) == SQLITE_ROW) {
      auto id               = required_text(usages.get(), 0, "model_usage.id");
      auto attempt_identity = required_text(usages.get(), 1, "model_usage.attempt_id");
      auto effect_id        = required_text(usages.get(), 2, "model_usage.effect_id");
      if (!id || !attempt_identity || !effect_id)
        return std::unexpected(error(error_code::sqlite, "model usage row is malformed"));
      model_usage usage{.id_            = std::move(*id),
                        .attempt_id_    = std::move(*attempt_identity),
                        .effect_id_     = std::move(*effect_id),
                        .input_tokens_  = static_cast<std::size_t>(sqlite3_column_int64(usages.get(), 3)),
                        .output_tokens_ = static_cast<std::size_t>(sqlite3_column_int64(usages.get(), 4)),
                        .cached_tokens_ = static_cast<std::size_t>(sqlite3_column_int64(usages.get(), 5)),
                        .latency_ms_    = static_cast<std::size_t>(sqlite3_column_int64(usages.get(), 6)),
                        .created_at_    = from_milliseconds(sqlite3_column_int64(usages.get(), 7))};
      if (result.consumed_model_tokens_ > std::numeric_limits<std::size_t>::max() - usage.input_tokens_ - usage.output_tokens_)
        return std::unexpected(error(error_code::conflict, "model usage aggregate overflowed"));
      result.consumed_model_tokens_ += usage.input_tokens_ + usage.output_tokens_;
      inspected.usage_.push_back(std::move(usage));
    }
    result.model_attempts_.push_back(std::move(inspected));
  }
  if (result.model_attempts_.size() > (**session).maximum_model_attempts_ ||
      result.consumed_model_tokens_ > (**session).maximum_model_tokens_)
    return std::unexpected(error(error_code::conflict, "model usage exceeds frozen agent-session budget"));
  return result;
}

auto console_repository::inspect_chat_lineage(std::string_view principal, std::string_view turn_id) const
    -> std::expected<std::optional<chat_lineage>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot inspect chat lineage on a closed database"));
  auto*     connection = _database->_impl->connection;
  statement turn_query;
  if (auto prepared = turn_query.prepare(connection, R"sql(
SELECT t.id, t.console_session_id, t.input_entry_id, t.run_id, t.response_entry_id,
       t.terminal_notice_entry_id, t.response_commit_key, t.terminal_notice_commit_key,
       t.status, t.created_at, t.updated_at, t.completed_at
FROM console_turns t
INNER JOIN console_sessions s ON s.id = t.console_session_id
WHERE t.id = ?1 AND s.owner_principal = ?2
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, turn_query.get(), 1, turn_id, "bind lineage turn"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, turn_query.get(), 2, principal, "bind lineage principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto turn_step = sqlite3_step(turn_query.get());
  if (turn_step == SQLITE_DONE)
    return std::nullopt;
  if (turn_step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read lineage turn"));
  auto turn = read_console_turn_row(turn_query.get());
  if (!turn)
    return std::unexpected(std::move(turn.error()));
  auto input = entry(principal, turn->console_session_id_, turn->input_entry_id_);
  if (!input || !*input)
    return std::unexpected(input ? error(error_code::conflict, "chat lineage input entry is missing") : std::move(input.error()));
  workflow_repository workflows(*_database);
  auto                run = workflows.run(turn->run_id_);
  if (!run || !*run)
    return std::unexpected(run ? error(error_code::conflict, "chat lineage workflow run is missing") : std::move(run.error()));
  statement activity_query;
  if (auto prepared = activity_query.prepare(connection, R"sql(
SELECT id, run_id, command_key, activity_type, effect_class, idempotency_key,
       reconciliation_policy_json, late_result_policy_json, status, input_json,
       input_sha256, result_json, error_json, retry_policy_json, timeout_at,
       next_attempt_at, lease_owner, lease_expires_at, heartbeat_at,
       lease_generation, cancellation_generation, attempt_count, created_at,
       started_at, completed_at
FROM activities
WHERE run_id = ?1 AND command_key = 'interactive.chat.turn.agent' AND activity_type = 'agent.run'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, activity_query.get(), 1, turn->run_id_, "bind lineage run"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(activity_query.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::conflict, "chat lineage agent activity is missing"));
  auto agent_activity = read_activity_row(activity_query.get());
  if (!agent_activity)
    return std::unexpected(std::move(agent_activity.error()));
  chat_lineage result{
      .turn_                  = *turn,
      .input_entry_           = **input,
      .run_                   = **run,
      .agent_activity_        = {.id_            = agent_activity->id_,
                                 .run_id_        = agent_activity->run_id_,
                                 .command_key_   = agent_activity->command_key_,
                                 .activity_type_ = agent_activity->activity_type_,
                                 .status_        = std::string(activity_status_name(agent_activity->status_)),
                                 .result_json_   = agent_activity->result_json_,
                                 .error_json_    = agent_activity->error_json_},
      .context_snapshot_      = std::nullopt,
      .agent_session_         = std::nullopt,
      .model_attempts_        = {},
      .consumed_model_tokens_ = 0U,
      .outcome_               = {.status_ = turn->status_, .response_entry_ = std::nullopt, .notice_entry_ = std::nullopt},
      .incomplete_links_      = {},
  };
  auto snapshot = load_agent_context_snapshot(connection, agent_activity->id_);
  if (!snapshot)
    return std::unexpected(std::move(snapshot.error()));
  if (*snapshot)
    result.context_snapshot_ = **snapshot;
  else
    result.incomplete_links_.push_back("context_snapshot");
  auto session = select_agent_session(connection, "activity_id", agent_activity->id_);
  if (!session)
    return std::unexpected(std::move(session.error()));
  if (!*session) {
    result.incomplete_links_.push_back("agent_session");
  } else {
    result.agent_session_ = **session;
    if (!result.context_snapshot_ || (**session).context_snapshot_id_ != result.context_snapshot_->id_)
      return std::unexpected(error(error_code::conflict, "agent session context lineage is broken"));
    statement attempts;
    if (auto prepared = attempts.prepare(connection, R"sql(
SELECT id, session_id, ordinal, provider, model, endpoint_adapter, routing_reason,
       status, failure_class, provider_request_id, started_at, completed_at,
       registry_entry_version, registry_generation, discovery_snapshot_id, qualification_hash,
       turn_routing_snapshot_id, turn_route_candidate_ordinal
FROM model_attempts WHERE session_id = ?1 ORDER BY ordinal
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, attempts.get(), 1, (**session).id_, "bind lineage agent session"); !bound)
      return std::unexpected(std::move(bound.error()));
    while (sqlite3_step(attempts.get()) == SQLITE_ROW) {
      auto attempt = read_model_attempt_row(attempts.get());
      if (!attempt)
        return std::unexpected(std::move(attempt.error()));
      inspected_model_attempt inspected{.attempt_ = *attempt, .effects_ = {}, .usage_ = {}};
      statement               effects;
      if (auto prepared = effects.prepare(connection, R"sql(
SELECT id, attempt_id, ordinal, kind, provider_request_id, content_sha256,
       finish_reason, failure_class, created_at
FROM model_effects WHERE attempt_id = ?1 ORDER BY ordinal
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, effects.get(), 1, attempt->id_, "bind lineage model attempt"); !bound)
        return std::unexpected(std::move(bound.error()));
      while (sqlite3_step(effects.get()) == SQLITE_ROW) {
        auto effect = read_model_effect_row(effects.get());
        if (!effect)
          return std::unexpected(std::move(effect.error()));
        inspected.effects_.push_back(std::move(*effect));
      }
      statement usages;
      if (auto prepared = usages.prepare(connection, R"sql(
SELECT id, attempt_id, effect_id, input_tokens, output_tokens, cached_tokens, latency_ms, created_at
FROM model_usage WHERE attempt_id = ?1 ORDER BY created_at, id LIMIT 257
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, usages.get(), 1, attempt->id_, "bind lineage usage attempt"); !bound)
        return std::unexpected(std::move(bound.error()));
      while (sqlite3_step(usages.get()) == SQLITE_ROW) {
        auto id         = required_text(usages.get(), 0, "model_usage.id");
        auto attempt_id = required_text(usages.get(), 1, "model_usage.attempt_id");
        auto effect_id  = required_text(usages.get(), 2, "model_usage.effect_id");
        if (!id || !attempt_id || !effect_id)
          return std::unexpected(error(error_code::sqlite, "model usage row is malformed"));
        model_usage usage{
            .id_            = std::move(*id),
            .attempt_id_    = std::move(*attempt_id),
            .effect_id_     = std::move(*effect_id),
            .input_tokens_  = static_cast<std::size_t>(sqlite3_column_int64(usages.get(), 3)),
            .output_tokens_ = static_cast<std::size_t>(sqlite3_column_int64(usages.get(), 4)),
            .cached_tokens_ = static_cast<std::size_t>(sqlite3_column_int64(usages.get(), 5)),
            .latency_ms_    = static_cast<std::size_t>(sqlite3_column_int64(usages.get(), 6)),
            .created_at_    = from_milliseconds(sqlite3_column_int64(usages.get(), 7)),
        };
        if (result.consumed_model_tokens_ > std::numeric_limits<std::size_t>::max() - usage.input_tokens_ - usage.output_tokens_)
          return std::unexpected(error(error_code::conflict, "model usage aggregate overflowed"));
        result.consumed_model_tokens_ += usage.input_tokens_ + usage.output_tokens_;
        inspected.usage_.push_back(std::move(usage));
      }
      result.model_attempts_.push_back(std::move(inspected));
    }
    if (result.model_attempts_.empty())
      result.incomplete_links_.push_back("model_attempts");
    if (result.model_attempts_.size() > (**session).maximum_model_attempts_ ||
        result.consumed_model_tokens_ > (**session).maximum_model_tokens_)
      return std::unexpected(error(error_code::conflict, "model usage exceeds frozen agent-session budget"));
  }
  if (turn->response_entry_id_) {
    auto response = entry(principal, turn->console_session_id_, *turn->response_entry_id_);
    if (!response || !*response)
      return std::unexpected(response ? error(error_code::conflict, "chat lineage response entry is missing")
                                      : std::move(response.error()));
    result.outcome_.response_entry_ = **response;
  }
  if (turn->terminal_notice_entry_id_) {
    auto notice = entry(principal, turn->console_session_id_, *turn->terminal_notice_entry_id_);
    if (!notice || !*notice)
      return std::unexpected(notice ? error(error_code::conflict, "chat lineage notice entry is missing")
                                    : std::move(notice.error()));
    result.outcome_.notice_entry_ = **notice;
  }
  return result;
}

auto workflow_repository::clear_event_hook() noexcept -> void {
  std::scoped_lock lock(_hook_mutex);
  _hook = {};
}

auto activity_repository::clear_event_hook() noexcept -> void {
  std::scoped_lock lock(_hook_mutex);
  _hook = {};
}

auto ensure_builtin_workflow_definition(workflow_repository& workflows, timestamp created_at) -> std::expected<void, error> {
  auto existing = workflows.definition(builtin_workflow_definition_id);
  if (!existing) {
    return std::unexpected(std::move(existing.error()));
  }
  if (*existing) {
    return {};
  }
  return workflows.insert_definition(workflow_definition{
      .id_                    = std::string(builtin_workflow_definition_id),
      .name_                  = std::string(builtin_workflow_definition_name),
      .version_               = 1,
      .source_                = std::string(builtin_workflow_definition_source),
      .source_sha256_         = std::string(builtin_workflow_definition_sha256),
      .lua_version_           = "none",
      .engine_version_        = std::string(builtin_workflow_definition_engine_version),
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = created_at,
  });
}

auto ensure_interactive_chat_workflow_definition(workflow_repository& workflows, timestamp created_at)
    -> std::expected<void, error> {
  const std::array expected_definitions{
      workflow_definition{
          .id_                    = std::string(interactive_chat_workflow_v1_definition_id),
          .name_                  = std::string(interactive_chat_workflow_name),
          .version_               = interactive_chat_workflow_v1_version,
          .source_                = std::string(interactive_chat_workflow_source),
          .source_sha256_         = std::string(interactive_chat_workflow_source_sha256),
          .lua_version_           = "5.5",
          .engine_version_        = "lua-5.5-v1",
          .capabilities_json_     = std::string(interactive_chat_workflow_capabilities),
          .default_policy_json_   = std::string(interactive_chat_workflow_v1_default_policy),
          .origin_                = workflow_origin::builtin,
          .created_by_session_id_ = std::nullopt,
          .created_at_            = created_at,
      },
      workflow_definition{
          .id_                    = std::string(interactive_chat_workflow_v2_definition_id),
          .name_                  = std::string(interactive_chat_workflow_name),
          .version_               = interactive_chat_workflow_v2_version,
          .source_                = std::string(interactive_chat_workflow_source),
          .source_sha256_         = std::string(interactive_chat_workflow_source_sha256),
          .lua_version_           = "5.5",
          .engine_version_        = "lua-5.5-v1",
          .capabilities_json_     = std::string(interactive_chat_workflow_capabilities),
          .default_policy_json_   = std::string(interactive_chat_workflow_v2_default_policy),
          .origin_                = workflow_origin::builtin,
          .created_by_session_id_ = std::nullopt,
          .created_at_            = created_at,
      },
      workflow_definition{
          .id_                    = std::string(interactive_chat_workflow_definition_id),
          .name_                  = std::string(interactive_chat_workflow_name),
          .version_               = interactive_chat_workflow_version,
          .source_                = std::string(interactive_chat_workflow_source),
          .source_sha256_         = std::string(interactive_chat_workflow_source_sha256),
          .lua_version_           = "5.5",
          .engine_version_        = "lua-5.5-v1",
          .capabilities_json_     = std::string(interactive_chat_workflow_capabilities),
          .default_policy_json_   = std::string(interactive_chat_workflow_default_policy),
          .origin_                = workflow_origin::builtin,
          .created_by_session_id_ = std::nullopt,
          .created_at_            = created_at,
      },
  };
  for (const auto& expected : expected_definitions) {
    auto existing = workflows.definition(expected.id_);
    if (!existing) {
      return std::unexpected(std::move(existing.error()));
    }
    if (!*existing) {
      if (auto inserted = workflows.insert_definition(expected); !inserted) {
        return inserted;
      }
      continue;
    }
    const auto& frozen = **existing;
    if (frozen.id_ != expected.id_ || frozen.name_ != expected.name_ || frozen.version_ != expected.version_ ||
        frozen.source_ != expected.source_ || frozen.source_sha256_ != expected.source_sha256_ ||
        frozen.lua_version_ != expected.lua_version_ || frozen.engine_version_ != expected.engine_version_ ||
        frozen.capabilities_json_ != expected.capabilities_json_ ||
        frozen.default_policy_json_ != expected.default_policy_json_ || frozen.origin_ != expected.origin_ ||
        frozen.created_by_session_id_) {
      return std::unexpected(
          error(error_code::conflict,
                std::format("builtin interactive.chat.turn version {} does not match its frozen definition contract",
                            expected.version_)));
    }
  }
  return {};
}

namespace {

auto read_console_model_selection(sqlite3_stmt* row) -> std::expected<console_model_selection, error> {
  auto id        = required_text(row, 0, "console_model_selections.id");
  auto console   = required_text(row, 1, "console_model_selections.console_session_id");
  auto mode      = required_text(row, 3, "console_model_selections.mode");
  auto principal = required_text(row, 7, "console_model_selections.principal");
  if (!id || !console || !mode || !principal)
    return std::unexpected(error(error_code::sqlite, "console model selection row is malformed"));
  return console_model_selection{.id_                         = std::move(*id),
                                 .console_session_id_         = std::move(*console),
                                 .revision_                   = static_cast<std::size_t>(sqlite3_column_int64(row, 2)),
                                 .mode_                       = *mode == "auto" ? console_model_selection_mode::automatic
                                                                                : console_model_selection_mode::pinned,
                                 .provider_                   = optional_text(row, 4),
                                 .model_                      = optional_text(row, 5),
                                 .selected_registry_entry_id_ = optional_text(row, 6),
                                 .principal_                  = std::move(*principal),
                                 .created_at_                 = from_milliseconds(sqlite3_column_int64(row, 8)),
                                 .replayed_                   = false};
}

auto find_console_model_selection(sqlite3* connection, std::string_view principal, std::string_view console,
                                  std::optional<std::string_view> selection_id = std::nullopt)
    -> std::expected<std::optional<console_model_selection>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT selections.id, selections.console_session_id, selections.revision, selections.mode,
       selections.provider, selections.model, selections.selected_registry_entry_id,
       selections.principal, selections.created_at
FROM console_model_selections AS selections
INNER JOIN console_sessions AS sessions ON sessions.id = selections.console_session_id
WHERE sessions.owner_principal = ?1 AND selections.console_session_id = ?2
  AND (?3 IS NULL OR selections.id = ?3)
ORDER BY selections.revision DESC LIMIT 1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, principal, "bind selection owner"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, console, "bind selection console"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (selection_id) {
    if (auto bound = bind_text(connection, query.get(), 3, *selection_id, "bind selection identity"); !bound)
      return std::unexpected(std::move(bound.error()));
  } else if (sqlite3_bind_null(query.get(), 3) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind current selection identity"));
  }
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read console model selection"));
  auto value = read_console_model_selection(query.get());
  if (!value)
    return std::unexpected(std::move(value.error()));
  return std::move(*value);
}

} // namespace

auto model_registry_repository::current_console_selection(std::string_view principal, std::string_view console_session_id) const
    -> std::expected<console_model_selection, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read selection on a closed database"));
  auto found = find_console_model_selection(_database->_impl->connection, principal, console_session_id);
  if (!found)
    return std::unexpected(std::move(found.error()));
  if (!*found)
    return std::unexpected(error(error_code::not_found, "console session was not found"));
  return std::move(**found);
}

auto model_registry_repository::select_console_model(const select_console_model_request& selection,
                                                     const rpc_request_identity&         request)
    -> std::expected<console_model_selection, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot select model on a closed database"));
  const auto pinned = selection.mode_ == console_model_selection_mode::pinned;
  if (!is_canonical_uuid_v7(selection.selection_id_) || selection.expected_revision_ == 0U ||
      pinned != (selection.provider_.has_value() && selection.model_.has_value()))
    return std::unexpected(error(error_code::invalid_data, "console model selection request is invalid"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin console model selection"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto ledger = admit_ledger(connection, request, selection.created_at_, true, true);
  if (!ledger)
    return std::unexpected(std::move(ledger.error()));
  if (ledger->replay_failure)
    return std::unexpected(std::move(*ledger->replay_failure));
  if (ledger->replay_ref) {
    auto replayed =
        find_console_model_selection(connection, request.principal_, selection.console_session_id_, *ledger->replay_ref);
    if (!replayed || !*replayed)
      return std::unexpected(replayed ? error(error_code::sqlite, "selection ledger references a missing selection")
                                      : std::move(replayed.error()));
    (**replayed).replayed_ = true;
    return std::move(**replayed);
  }
  const auto durable_failure = [&](error_code code, std::string stable_code,
                                   std::string message) -> std::expected<console_model_selection, error> {
    if (auto failed = fail_ledger(connection, ledger->row_id, {.error_code_ = std::move(stable_code), .error_message_ = message},
                                  selection.created_at_);
        !failed)
      return std::unexpected(std::move(failed.error()));
    if (auto committed = transaction.commit("commit console model selection failure"); !committed)
      return std::unexpected(std::move(committed.error()));
    return std::unexpected(error(code, std::move(message)));
  };
  statement session;
  if (auto prepared = session.prepare(connection, "SELECT status FROM console_sessions WHERE id = ?1 AND owner_principal = ?2");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, session.get(), 1, selection.console_session_id_, "bind selected console"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, session.get(), 2, request.principal_, "bind selected console owner"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(session.get()) != SQLITE_ROW)
    return durable_failure(error_code::not_found, "not_found", "console session was not found");
  if (*required_text(session.get(), 0, "console_sessions.status") != "open")
    return durable_failure(error_code::invalid_state, "failed_precondition", "console session is closed");
  auto current = find_console_model_selection(connection, request.principal_, selection.console_session_id_);
  if (!current || !*current)
    return std::unexpected(current ? error(error_code::sqlite, "console selection is missing") : std::move(current.error()));
  if ((**current).revision_ != selection.expected_revision_)
    return durable_failure(error_code::conflict, "conflict", "console model selection revision is stale");
  std::optional<std::string> registry_entry;
  if (pinned) {
    statement registry;
    if (auto prepared = registry.prepare(connection, R"sql(
SELECT id FROM model_registry_entries
WHERE provider = ?1 AND model = ?2 AND status = 'active'
  AND chat_support_status = 'supported' AND interaction_mode = 'text_chat'
ORDER BY created_at DESC, registry_generation DESC LIMIT 1
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, registry.get(), 1, *selection.provider_, "bind pinned provider"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (auto bound = bind_text(connection, registry.get(), 2, *selection.model_, "bind pinned model"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(registry.get()) != SQLITE_ROW)
      return durable_failure(error_code::invalid_data, "invalid_argument", "requested model is not selectable");
    registry_entry = *required_text(registry.get(), 0, "model_registry_entries.id");
  }
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO console_model_selections (
 id, console_session_id, revision, mode, provider, model,
 selected_registry_entry_id, principal, rpc_request_id, created_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] : std::array{std::pair{1, std::string_view(selection.selection_id_)},
                                               std::pair{2, std::string_view(selection.console_session_id_)},
                                               std::pair{4, pinned ? std::string_view("pinned") : std::string_view("auto")},
                                               std::pair{8, std::string_view(request.principal_)}}) {
    if (auto bound = bind_text(connection, insert.get(), index, value, "bind console model selection"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert.get(), 3, static_cast<sqlite3_int64>(selection.expected_revision_ + 1U)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind selection revision"));
  const auto bind_optional = [&](int index, const std::optional<std::string>& value) -> std::expected<void, error> {
    return value ? bind_text(connection, insert.get(), index, *value, "bind optional selection value")
           : sqlite3_bind_null(insert.get(), index) == SQLITE_OK
               ? std::expected<void, error>{}
               : std::unexpected(sqlite_error(connection, "bind null selection value"));
  };
  if (auto bound = bind_optional(5, selection.provider_); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional(6, selection.model_); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional(7, registry_entry); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert.get(), 9, ledger->row_id) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 10, to_milliseconds(selection.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "append console model selection"));
  if (auto completed = complete_ledger(connection, ledger->row_id, "centurion.store.ConsoleModelSelection",
                                       selection.selection_id_, selection.created_at_);
      !completed)
    return std::unexpected(std::move(completed.error()));
  auto result =
      find_console_model_selection(connection, request.principal_, selection.console_session_id_, selection.selection_id_);
  if (!result || !*result)
    return std::unexpected(result ? error(error_code::sqlite, "created selection cannot be read") : std::move(result.error()));
  if (auto committed = transaction.commit("commit console model selection"); !committed)
    return std::unexpected(std::move(committed.error()));
  return std::move(**result);
}

auto model_registry_repository::compatible_routes(std::string_view                generation_id,
                                                  const model_route_requirements& requirements) const
    -> std::expected<std::vector<console_turn_route_candidate>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot derive routes on a closed database"));
  if (requirements.allowed_endpoint_adapters_.empty() ||
      requirements.pinned_provider_.has_value() != requirements.pinned_model_.has_value())
    return std::unexpected(error(error_code::invalid_data, "model route requirements are invalid"));
  statement query;
  if (auto prepared = query.prepare(_database->_impl->connection, R"sql(
SELECT routes.ordinal, routes.registry_entry_id, routes.provider, routes.model,
 routes.endpoint_adapter, registry.entry_version, registry.registry_generation,
 generations.snapshot_id, routes.qualification_hash, registry.tool_calls,
 registry.context_limit, registry.output_limit
FROM model_qualified_routes AS routes
INNER JOIN model_route_generations AS generations ON generations.id = routes.generation_id
INNER JOIN model_registry_entries AS registry ON registry.id = routes.registry_entry_id
WHERE routes.generation_id = ?1 AND generations.active = 1 AND registry.status = 'active'
 AND registry.chat_support_status = 'supported' AND registry.interaction_mode = 'text_chat'
ORDER BY routes.ordinal
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(_database->_impl->connection, query.get(), 1, generation_id, "bind compatible generation"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<console_turn_route_candidate> result;
  while (sqlite3_step(query.get()) == SQLITE_ROW) {
    const auto provider = *required_text(query.get(), 2, "compatible.provider");
    const auto model    = *required_text(query.get(), 3, "compatible.model");
    const auto adapter  = *required_text(query.get(), 4, "compatible.adapter");
    if (requirements.pinned_provider_ && (*requirements.pinned_provider_ != provider || *requirements.pinned_model_ != model))
      continue;
    if (!std::ranges::contains(requirements.allowed_endpoint_adapters_, adapter))
      continue;
    if (requirements.tools_required_ && sqlite3_column_int(query.get(), 9) == 0)
      continue;
    if (sqlite3_column_type(query.get(), 10) != SQLITE_NULL &&
        requirements.context_tokens_ > static_cast<std::size_t>(sqlite3_column_int64(query.get(), 10)))
      continue;
    if (sqlite3_column_type(query.get(), 11) != SQLITE_NULL &&
        requirements.output_tokens_ > static_cast<std::size_t>(sqlite3_column_int64(query.get(), 11)))
      continue;
    result.push_back({.ordinal_                 = result.size() + 1U,
                      .qualified_generation_id_ = std::string(generation_id),
                      .qualified_route_ordinal_ = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 0)),
                      .registry_entry_id_       = *required_text(query.get(), 1, "compatible.registry_entry"),
                      .provider_                = provider,
                      .model_                   = model,
                      .endpoint_adapter_        = adapter,
                      .registry_entry_version_  = *required_text(query.get(), 5, "compatible.entry_version"),
                      .registry_generation_     = *required_text(query.get(), 6, "compatible.registry_generation"),
                      .discovery_snapshot_id_   = *required_text(query.get(), 7, "compatible.discovery_snapshot"),
                      .qualification_hash_      = *required_text(query.get(), 8, "compatible.qualification_hash")});
  }
  return result;
}

auto console_turn_route_candidate_set_digest(std::span<const console_turn_route_candidate> candidates) -> std::string {
  std::string canonical;
  const auto  append = [&](std::string_view value) { canonical += std::format("{}:{}", value.size(), value); };
  append(std::to_string(candidates.size()));
  for (const auto& candidate : candidates) {
    append(std::to_string(candidate.ordinal_));
    append(candidate.qualified_generation_id_);
    append(std::to_string(candidate.qualified_route_ordinal_));
    append(candidate.registry_entry_id_);
    append(candidate.provider_);
    append(candidate.model_);
    append(candidate.endpoint_adapter_);
    append(candidate.registry_entry_version_);
    append(candidate.registry_generation_);
    append(candidate.discovery_snapshot_id_);
    append(candidate.qualification_hash_);
  }
  return crypto::sha256_hex(canonical);
}

auto model_registry_repository::create_turn_routing_snapshot(const console_turn_routing_snapshot& snapshot)
    -> std::expected<void, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot create routing snapshot on a closed database"));
  if (!is_canonical_uuid_v7(snapshot.id_) || snapshot.candidates_.empty() ||
      (snapshot.selection_mode_ == console_model_selection_mode::pinned && snapshot.candidates_.size() != 1U))
    return std::unexpected(error(error_code::invalid_data, "turn routing snapshot is invalid"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin turn routing snapshot"); !begun)
    return std::unexpected(std::move(begun.error()));
  for (std::size_t index = 0; index < snapshot.candidates_.size(); ++index) {
    if (snapshot.candidates_[index].ordinal_ != index + 1U)
      return std::unexpected(error(error_code::invalid_data, "turn routing candidate ordinals must be gap-free"));
  }
  const auto computed_digest = console_turn_route_candidate_set_digest(snapshot.candidates_);
  if (snapshot.candidate_set_digest_ != computed_digest)
    return std::unexpected(error(error_code::invalid_data, "turn routing candidate digest does not match canonical candidates"));
  statement authority;
  if (auto prepared = authority.prepare(connection, R"sql(
SELECT 1 FROM model_route_generations
WHERE id = ?1 AND active = 1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, authority.get(), 1, snapshot.route_generation_id_, "bind active routing generation");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(authority.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::conflict, "turn routing generation is not active"));
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO console_turn_routing_snapshots (
 id, turn_id, selection_id, selection_revision, selection_mode, route_generation_id,
 routing_policy_version, candidate_set_digest, candidate_count, created_at
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] :
       std::array{std::pair{1, std::string_view(snapshot.id_)}, std::pair{2, std::string_view(snapshot.turn_id_)},
                  std::pair{3, std::string_view(snapshot.selection_id_)},
                  std::pair{5, snapshot.selection_mode_ == console_model_selection_mode::automatic ? std::string_view("auto")
                                                                                                   : std::string_view("pinned")},
                  std::pair{6, std::string_view(snapshot.route_generation_id_)},
                  std::pair{7, std::string_view(snapshot.routing_policy_version_)},
                  std::pair{8, std::string_view(snapshot.candidate_set_digest_)}}) {
    if (auto bound = bind_text(connection, insert.get(), index, value, "bind turn routing snapshot"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(insert.get(), 4, static_cast<sqlite3_int64>(snapshot.selection_revision_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 9, static_cast<sqlite3_int64>(snapshot.candidates_.size())) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 10, to_milliseconds(snapshot.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert turn routing snapshot"));
  statement candidate;
  if (auto prepared = candidate.prepare(connection, R"sql(
INSERT INTO console_turn_route_candidates (
 routing_snapshot_id, ordinal, qualified_route_generation_id, qualified_route_ordinal,
 registry_entry_id, provider, model, endpoint_adapter, registry_entry_version,
 registry_generation, discovery_snapshot_id, qualification_hash
) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& value : snapshot.candidates_) {
    sqlite3_reset(candidate.get());
    sqlite3_clear_bindings(candidate.get());
    for (const auto& [index, text_value] :
         std::array{std::pair{1, std::string_view(snapshot.id_)}, std::pair{3, std::string_view(value.qualified_generation_id_)},
                    std::pair{5, std::string_view(value.registry_entry_id_)}, std::pair{6, std::string_view(value.provider_)},
                    std::pair{7, std::string_view(value.model_)}, std::pair{8, std::string_view(value.endpoint_adapter_)},
                    std::pair{9, std::string_view(value.registry_entry_version_)},
                    std::pair{10, std::string_view(value.registry_generation_)},
                    std::pair{11, std::string_view(value.discovery_snapshot_id_)},
                    std::pair{12, std::string_view(value.qualification_hash_)}}) {
      if (auto bound = bind_text(connection, candidate.get(), index, text_value, "bind turn route candidate"); !bound)
        return std::unexpected(std::move(bound.error()));
    }
    if (sqlite3_bind_int64(candidate.get(), 2, static_cast<sqlite3_int64>(value.ordinal_)) != SQLITE_OK ||
        sqlite3_bind_int64(candidate.get(), 4, static_cast<sqlite3_int64>(value.qualified_route_ordinal_)) != SQLITE_OK ||
        sqlite3_step(candidate.get()) != SQLITE_DONE)
      return std::unexpected(constraint_error(connection, "insert turn route candidate"));
  }
  return transaction.commit("commit turn routing snapshot");
}

auto model_registry_repository::turn_routing_snapshot(std::string_view turn_id) const
    -> std::expected<std::optional<console_turn_routing_snapshot>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read routing snapshot on a closed database"));
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT id, turn_id, selection_id, selection_revision, selection_mode, route_generation_id,
       routing_policy_version, candidate_set_digest, created_at
FROM console_turn_routing_snapshots WHERE turn_id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, turn_id, "bind routing snapshot turn"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read turn routing snapshot"));
  console_turn_routing_snapshot result{
      .id_                     = *required_text(query.get(), 0, "console_turn_routing_snapshots.id"),
      .turn_id_                = *required_text(query.get(), 1, "console_turn_routing_snapshots.turn_id"),
      .selection_id_           = *required_text(query.get(), 2, "console_turn_routing_snapshots.selection_id"),
      .selection_revision_     = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 3)),
      .selection_mode_         = *required_text(query.get(), 4, "console_turn_routing_snapshots.selection_mode") == "auto"
                                     ? console_model_selection_mode::automatic
                                     : console_model_selection_mode::pinned,
      .route_generation_id_    = *required_text(query.get(), 5, "console_turn_routing_snapshots.route_generation_id"),
      .routing_policy_version_ = *required_text(query.get(), 6, "console_turn_routing_snapshots.routing_policy_version"),
      .candidate_set_digest_   = *required_text(query.get(), 7, "console_turn_routing_snapshots.candidate_set_digest"),
      .created_at_             = from_milliseconds(sqlite3_column_int64(query.get(), 8)),
      .candidates_             = {}};
  statement candidates;
  if (auto prepared = candidates.prepare(connection, R"sql(
SELECT ordinal, qualified_route_generation_id, qualified_route_ordinal, registry_entry_id,
 provider, model, endpoint_adapter, registry_entry_version, registry_generation,
 discovery_snapshot_id, qualification_hash
FROM console_turn_route_candidates WHERE routing_snapshot_id = ?1 ORDER BY ordinal
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, candidates.get(), 1, result.id_, "bind routing candidates snapshot"); !bound)
    return std::unexpected(std::move(bound.error()));
  while (sqlite3_step(candidates.get()) == SQLITE_ROW) {
    result.candidates_.push_back({.ordinal_                 = static_cast<std::size_t>(sqlite3_column_int64(candidates.get(), 0)),
                                  .qualified_generation_id_ = *required_text(candidates.get(), 1, "candidate.generation"),
                                  .qualified_route_ordinal_ = static_cast<std::size_t>(sqlite3_column_int64(candidates.get(), 2)),
                                  .registry_entry_id_       = *required_text(candidates.get(), 3, "candidate.registry_entry"),
                                  .provider_                = *required_text(candidates.get(), 4, "candidate.provider"),
                                  .model_                   = *required_text(candidates.get(), 5, "candidate.model"),
                                  .endpoint_adapter_        = *required_text(candidates.get(), 6, "candidate.adapter"),
                                  .registry_entry_version_  = *required_text(candidates.get(), 7, "candidate.entry_version"),
                                  .registry_generation_   = *required_text(candidates.get(), 8, "candidate.registry_generation"),
                                  .discovery_snapshot_id_ = *required_text(candidates.get(), 9, "candidate.discovery_snapshot"),
                                  .qualification_hash_ = *required_text(candidates.get(), 10, "candidate.qualification_hash")});
  }
  if (result.candidate_set_digest_ != console_turn_route_candidate_set_digest(result.candidates_))
    return std::unexpected(error(error_code::conflict, "turn routing candidate digest does not match persisted candidates"));
  return result;
}

auto model_registry_repository::catalog(std::size_t page_size, std::optional<std::string_view> page_token,
                                        std::optional<std::string_view>    provider,
                                        std::optional<model_catalog_state> state_filter) const
    -> std::expected<model_catalog_page, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read catalog on a closed database"));
  if (page_size == 0U || page_size > 256U)
    return std::unexpected(error(error_code::invalid_data, "catalog page size is invalid"));
  auto*                connection = _database->_impl->connection;
  snapshot_transaction transaction(connection);
  if (auto begun = transaction.begin("begin atomic model catalog read"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement boundary;
  if (auto prepared = boundary.prepare(connection, R"sql(
WITH current AS (
  SELECT sequence, source_kind, registry_generation, discovery_snapshot_id, readiness_state, reason
  FROM model_catalog_revisions ORDER BY sequence DESC LIMIT 1
), latest_refresh AS (
  SELECT sequence, source_kind, discovery_snapshot_id
  FROM model_catalog_revisions
  WHERE source_kind IN ('refresh_succeeded', 'refresh_failed') ORDER BY sequence DESC LIMIT 1
), last_success AS (
  SELECT discovery_snapshot_id FROM model_catalog_revisions
  WHERE source_kind = 'refresh_succeeded' ORDER BY sequence DESC LIMIT 1
)
SELECT current.sequence, current.source_kind, current.registry_generation,
       current.discovery_snapshot_id, current.readiness_state, current.reason,
       latest_refresh.sequence, latest_refresh.source_kind, latest_refresh.discovery_snapshot_id,
       last_success.discovery_snapshot_id
FROM current
LEFT JOIN latest_refresh ON 1 = 1
LEFT JOIN last_success ON 1 = 1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_step(boundary.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::not_found, "model catalog has no authoritative revision"));
  const auto parse_source = [](std::string_view source) {
    return source == "manifest_reconciled" ? model_catalog_revision_source::manifest_reconciled
           : source == "refresh_succeeded" ? model_catalog_revision_source::refresh_succeeded
                                           : model_catalog_revision_source::refresh_failed;
  };
  auto catalog_source = required_text(boundary.get(), 1, "model_catalog_revisions.source_kind");
  auto generation     = required_text(boundary.get(), 2, "model_catalog_revisions.registry_generation");
  auto readiness      = required_text(boundary.get(), 4, "model_catalog_revisions.readiness_state");
  auto reason         = required_text(boundary.get(), 5, "model_catalog_revisions.reason");
  if (!catalog_source || !generation || !readiness || !reason)
    return std::unexpected(error(error_code::sqlite, "current catalog revision is malformed"));
  model_catalog_snapshot snapshot{.catalog_revision_    = static_cast<std::uint64_t>(sqlite3_column_int64(boundary.get(), 0)),
                                  .catalog_source_      = parse_source(*catalog_source),
                                  .registry_generation_ = *generation,
                                  .catalog_discovery_snapshot_id_ = optional_text(boundary.get(), 3),
                                  .refresh_revision_ = sqlite3_column_type(boundary.get(), 6) == SQLITE_NULL
                                                           ? 0U
                                                           : static_cast<std::uint64_t>(sqlite3_column_int64(boundary.get(), 6)),
                                  .refresh_outcome_ =
                                      sqlite3_column_type(boundary.get(), 7) == SQLITE_NULL
                                          ? model_catalog_revision_source::manifest_reconciled
                                          : parse_source(*required_text(boundary.get(), 7, "latest_refresh.source_kind")),
                                  .refresh_discovery_snapshot_id_         = optional_text(boundary.get(), 8),
                                  .last_successful_discovery_snapshot_id_ = optional_text(boundary.get(), 9),
                                  .readiness_state_                       = *readiness,
                                  .readiness_reason_                      = *reason};
  const auto             stale = snapshot.refresh_outcome_ == model_catalog_revision_source::refresh_failed;

  std::string boundary_provider;
  std::string boundary_model;
  if (page_token) {
    const auto parts = parse_catalog_page_token(*page_token);
    if (!parts || parts->at(0) != snapshot.registry_generation_ || parts->at(1) != std::to_string(snapshot.catalog_revision_) ||
        parts->at(2) != catalog_revision_source_name(snapshot.catalog_source_) ||
        parts->at(3) != snapshot.catalog_discovery_snapshot_id_.value_or("") ||
        parts->at(4) != std::to_string(snapshot.refresh_revision_) ||
        parts->at(5) != catalog_revision_source_name(snapshot.refresh_outcome_) ||
        parts->at(6) != snapshot.refresh_discovery_snapshot_id_.value_or("") ||
        parts->at(7) != snapshot.last_successful_discovery_snapshot_id_.value_or("") ||
        parts->at(8) != snapshot.readiness_state_ || parts->at(9) != snapshot.readiness_reason_ ||
        parts->at(10) != provider.value_or("") || parts->at(11) != catalog_state_name(state_filter) ||
        parts->at(12) != "provider-model-v2")
      return std::unexpected(error(error_code::conflict, "catalog page token does not match the current snapshot"));
    boundary_provider = parts->at(13);
    boundary_model    = parts->at(14);
  }

  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
WITH registry AS (
 SELECT candidate.*
 FROM model_registry_entries AS candidate
 WHERE candidate.registry_generation = ?1
    OR (
      candidate.status = 'retired'
      AND NOT EXISTS (
        SELECT 1 FROM model_registry_entries AS active
        WHERE active.provider = candidate.provider
          AND active.model = candidate.model
          AND active.status = 'active'
      )
      AND NOT EXISTS (
        SELECT 1 FROM model_registry_entries AS newer
        WHERE newer.provider = candidate.provider
          AND newer.model = candidate.model
          AND newer.status = 'retired'
          AND (
            newer.created_at > candidate.created_at
            OR (newer.created_at = candidate.created_at AND newer.registry_generation > candidate.registry_generation)
            OR (
              newer.created_at = candidate.created_at
              AND newer.registry_generation = candidate.registry_generation
              AND newer.id > candidate.id
            )
          )
      )
    )
), inventory AS (
 SELECT * FROM model_discovery_entries WHERE snapshot_id = ?2
)
	SELECT coalesce(registry.provider, inventory.provider), coalesce(registry.model, inventory.model),
   registry.id, registry.status,
	 registry.chat_support_status, registry.interaction_mode, registry.support_reason,
	 inventory.snapshot_id,
	 CASE WHEN routes.provider IS NOT NULL AND generations.active = 1 THEN 1 ELSE 0 END AS qualified,
	 registry.model_family, registry.streaming_review, registry.tool_calls_review,
	 registry.structured_output_review, registry.context_limit, registry.output_limit,
	 registry.priority, registry.registry_generation, registry.entry_version,
	 inventory.provider, inventory.model, inventory.qualification_status,
	 inventory.qualification_reason, generations.id, routes.qualification_hash
FROM registry
FULL OUTER JOIN inventory ON inventory.provider = registry.provider AND inventory.model = registry.model
LEFT JOIN model_route_generations AS generations ON generations.active = 1
LEFT JOIN model_qualified_routes AS routes ON routes.generation_id = generations.id
 AND routes.registry_entry_id = registry.id
WHERE (?3 IS NULL OR coalesce(registry.provider, inventory.provider) = ?3)
ORDER BY coalesce(registry.provider, inventory.provider), coalesce(registry.model, inventory.model)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, snapshot.registry_generation_, "bind catalog registry generation");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (snapshot.last_successful_discovery_snapshot_id_) {
    if (auto bound =
            bind_text(connection, query.get(), 2, *snapshot.last_successful_discovery_snapshot_id_, "bind catalog snapshot");
        !bound)
      return std::unexpected(std::move(bound.error()));
  } else if (sqlite3_bind_text(query.get(), 2, "", 0, SQLITE_STATIC) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind empty catalog snapshot"));
  }
  if (provider) {
    if (auto bound = bind_text(connection, query.get(), 3, *provider, "bind catalog provider"); !bound)
      return std::unexpected(std::move(bound.error()));
  } else if (sqlite3_bind_null(query.get(), 3) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind empty catalog provider"));
  }

  model_catalog_page result{.entries_ = {}, .next_page_token_ = std::nullopt, .snapshot_ = snapshot};
  while (sqlite3_step(query.get()) == SQLITE_ROW) {
    const auto trusted        = sqlite3_column_type(query.get(), 2) != SQLITE_NULL;
    const auto retired        = trusted && *required_text(query.get(), 3, "registry.status") == "retired";
    const auto supported      = trusted && *required_text(query.get(), 4, "registry.chat_support") == "supported" &&
                                *required_text(query.get(), 5, "registry.interaction_mode") == "text_chat";
    const auto qualified      = sqlite3_column_int(query.get(), 8) != 0;
    const auto state          = !trusted     ? model_catalog_state::inventory_only
                                : retired    ? model_catalog_state::retired
                                : !supported ? model_catalog_state::unsupported
                                : qualified  ? model_catalog_state::qualified
                                             : model_catalog_state::unavailable;
    auto       reason_code    = !trusted     ? std::string{"inventory_only"}
                                : retired    ? std::string{"retired"}
                                : !supported ? *required_text(query.get(), 6, "registry.support_reason")
                                : qualified  ? std::string{"qualified"}
                                             : std::string{"unavailable"};
    auto       entry_provider = *required_text(query.get(), 0, "catalog.provider");
    auto       entry_model    = *required_text(query.get(), 1, "catalog.model");
    if ((!boundary_provider.empty() &&
         (entry_provider < boundary_provider || (entry_provider == boundary_provider && entry_model <= boundary_model))) ||
        (state_filter && *state_filter != state))
      continue;
    result.entries_.push_back(
        {.provider_              = std::move(entry_provider),
         .model_                 = std::move(entry_model),
         .state_                 = state,
         .reason_                = std::move(reason_code),
         .availability_stale_    = stale,
         .registry_entry_id_     = optional_text(query.get(), 2),
         .discovery_snapshot_id_ = optional_text(query.get(), 7),
         .model_family_          = optional_text(query.get(), 9),
         .chat_support_status_ =
             trusted ? std::optional{supported ? model_chat_support::supported : model_chat_support::unsupported} : std::nullopt,
         .interaction_mode_ = trusted ? std::optional{*required_text(query.get(), 5, "registry.interaction_mode") == "text_chat"
                                                          ? model_interaction_mode::text_chat
                                                          : model_interaction_mode::image}
                                      : std::nullopt,
         .streaming_review_ =
             trusted ? std::optional{parse_capability_review(*required_text(query.get(), 10, "registry.streaming_review"))}
                     : std::nullopt,
         .tool_calls_review_ =
             trusted ? std::optional{parse_capability_review(*required_text(query.get(), 11, "registry.tool_calls_review"))}
                     : std::nullopt,
         .structured_output_review_ = trusted ? std::optional{parse_capability_review(
                                                    *required_text(query.get(), 12, "registry.structured_output_review"))}
                                              : std::nullopt,
         .context_limit_            = trusted && sqlite3_column_type(query.get(), 13) != SQLITE_NULL
                                          ? std::optional{static_cast<std::size_t>(sqlite3_column_int64(query.get(), 13))}
                                          : std::nullopt,
         .output_limit_             = trusted && sqlite3_column_type(query.get(), 14) != SQLITE_NULL
                                          ? std::optional{static_cast<std::size_t>(sqlite3_column_int64(query.get(), 14))}
                                          : std::nullopt,
         .priority_ = trusted ? std::optional{static_cast<std::size_t>(sqlite3_column_int64(query.get(), 15))} : std::nullopt,
         .selection_eligible_     = trusted && !retired && supported,
         .selection_reason_       = !trusted    ? "inventory_only"
                                    : retired   ? "retired"
                                    : supported ? "selectable"
                                                : "unsupported",
         .registry_generation_    = optional_text(query.get(), 16),
         .registry_entry_version_ = optional_text(query.get(), 17),
         .discovery_provider_     = optional_text(query.get(), 18),
         .discovery_model_        = optional_text(query.get(), 19),
         .discovery_qualification_status_ =
             sqlite3_column_type(query.get(), 20) == SQLITE_NULL
                 ? std::nullopt
                 : std::optional{*required_text(query.get(), 20, "inventory.qualification_status") == "qualified"
                                     ? model_qualification_status::qualified
                                     : model_qualification_status::unqualified},
         .discovery_qualification_reason_ = optional_text(query.get(), 21),
         .route_generation_id_            = qualified ? optional_text(query.get(), 22) : std::nullopt,
         .qualification_hash_             = qualified ? optional_text(query.get(), 23) : std::nullopt,
         .selected_in_console_            = false,
         .console_selection_mode_         = std::nullopt,
         .console_selection_revision_     = std::nullopt,
         .historical_frozen_uses_         = {}});
    if (result.entries_.size() > page_size)
      break;
  }
  if (result.entries_.size() > page_size) {
    result.entries_.pop_back();
    const auto& last        = result.entries_.back();
    result.next_page_token_ = catalog_page_token(snapshot, provider, state_filter, last.provider_, last.model_);
  }
  if (auto committed = transaction.commit("commit atomic model catalog read"); !committed)
    return std::unexpected(std::move(committed.error()));
  return result;
}

auto model_registry_repository::explain_model(std::string_view provider, std::string_view model) const
    -> std::expected<std::optional<model_catalog_explanation>, error> {
  std::optional<std::string> token;
  do {
    auto page = catalog(256U, token ? std::optional<std::string_view>(*token) : std::nullopt, provider);
    if (!page)
      return std::unexpected(std::move(page.error()));
    const auto found = std::ranges::find(page->entries_, model, &model_catalog_entry::model_);
    if (found != page->entries_.end())
      return model_catalog_explanation{.entry_ = *found, .snapshot_ = page->snapshot_};
    token = std::move(page->next_page_token_);
  } while (token);
  return std::nullopt;
}

auto model_registry_repository::explain_model(std::string_view provider, std::string_view model,
                                              const model_catalog_explain_context& context) const
    -> std::expected<std::optional<model_catalog_explanation>, error> {
  if (context.console_session_id_.empty() || context.principal_.empty() || context.historical_use_limit_ == 0U ||
      context.historical_use_limit_ > 128U)
    return std::unexpected(error(error_code::invalid_data, "model explain authorization context is invalid"));
  auto*     connection = _database->_impl->connection;
  statement authorized;
  if (auto prepared = authorized.prepare(connection, R"sql(
SELECT 1 FROM console_sessions WHERE id = ?1 AND owner_principal = ?2
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, authorized.get(), 1, context.console_session_id_, "bind explain console"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, authorized.get(), 2, context.principal_, "bind explain principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(authorized.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::not_found, "model explain console is unavailable"));

  auto explained = explain_model(provider, model);
  if (!explained || !*explained)
    return explained;

  statement selection;
  if (auto prepared = selection.prepare(connection, R"sql(
SELECT mode, provider, model, revision FROM console_model_selections
WHERE console_session_id = ?1 ORDER BY revision DESC LIMIT 1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, selection.get(), 1, context.console_session_id_, "bind explain selection"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(selection.get()) == SQLITE_ROW) {
    const auto mode = *required_text(selection.get(), 0, "console_model_selections.mode");
    (**explained).entry_.console_selection_mode_ =
        mode == "auto" ? console_model_selection_mode::automatic : console_model_selection_mode::pinned;
    (**explained).entry_.console_selection_revision_ = static_cast<std::size_t>(sqlite3_column_int64(selection.get(), 3));
    (**explained).entry_.selected_in_console_ = mode == "pinned" &&
                                                optional_text(selection.get(), 1) == std::optional{std::string(provider)} &&
                                                optional_text(selection.get(), 2) == std::optional{std::string(model)};
  }
  if (!context.include_historical_use_)
    return explained;

  statement history;
  if (auto prepared = history.prepare(connection, R"sql(
SELECT snapshots.turn_id, snapshots.selection_revision, snapshots.selection_mode,
       snapshots.route_generation_id, candidates.registry_entry_id,
       candidates.registry_entry_version, candidates.registry_generation,
       candidates.discovery_snapshot_id, candidates.qualification_hash
FROM console_turn_routing_snapshots AS snapshots
INNER JOIN console_turns AS turns ON turns.id = snapshots.turn_id
INNER JOIN console_turn_route_candidates AS candidates ON candidates.routing_snapshot_id = snapshots.id
WHERE turns.console_session_id = ?1 AND candidates.provider = ?2 AND candidates.model = ?3
ORDER BY snapshots.created_at DESC, snapshots.turn_id DESC, candidates.ordinal
LIMIT ?4
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] :
       std::array{std::pair{1, std::string_view(context.console_session_id_)}, std::pair{2, provider}, std::pair{3, model}}) {
    if (auto bound = bind_text(connection, history.get(), index, value, "bind explain history"); !bound)
      return std::unexpected(std::move(bound.error()));
  }
  if (sqlite3_bind_int64(history.get(), 4, static_cast<sqlite3_int64>(context.historical_use_limit_)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind explain history limit"));
  while (sqlite3_step(history.get()) == SQLITE_ROW) {
    (**explained)
        .entry_.historical_frozen_uses_.push_back(
            {.turn_id_                = *required_text(history.get(), 0, "routing_snapshot.turn_id"),
             .selection_revision_     = static_cast<std::size_t>(sqlite3_column_int64(history.get(), 1)),
             .selection_mode_         = *required_text(history.get(), 2, "routing_snapshot.selection_mode") == "auto"
                                            ? console_model_selection_mode::automatic
                                            : console_model_selection_mode::pinned,
             .route_generation_id_    = *required_text(history.get(), 3, "routing_snapshot.route_generation_id"),
             .registry_entry_id_      = *required_text(history.get(), 4, "route_candidate.registry_entry_id"),
             .registry_entry_version_ = *required_text(history.get(), 5, "route_candidate.registry_entry_version"),
             .registry_generation_    = *required_text(history.get(), 6, "route_candidate.registry_generation"),
             .discovery_snapshot_id_  = *required_text(history.get(), 7, "route_candidate.discovery_snapshot_id"),
             .qualification_hash_     = *required_text(history.get(), 8, "route_candidate.qualification_hash")});
  }
  return explained;
}

auto model_registry_repository::catalog_revisions_after(std::uint64_t sequence, std::size_t limit) const
    -> std::expected<std::vector<model_catalog_revision>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot replay catalog revisions on a closed database"));
  if (limit == 0U || limit > 1024U)
    return std::unexpected(error(error_code::invalid_data, "catalog revision limit is invalid"));
  statement query;
  if (auto prepared = query.prepare(_database->_impl->connection, R"sql(
SELECT sequence, source_kind, registry_generation, discovery_snapshot_id,
 route_generation_id, readiness_state, reason, created_at
FROM model_catalog_revisions WHERE sequence > ?1 ORDER BY sequence LIMIT ?2
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  sqlite3_bind_int64(query.get(), 1, static_cast<sqlite3_int64>(sequence));
  sqlite3_bind_int64(query.get(), 2, static_cast<sqlite3_int64>(limit));
  std::vector<model_catalog_revision> result;
  while (sqlite3_step(query.get()) == SQLITE_ROW) {
    const auto source = *required_text(query.get(), 1, "model_catalog_revisions.source_kind");
    result.push_back({.sequence_            = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 0)),
                      .source_              = source == "manifest_reconciled" ? model_catalog_revision_source::manifest_reconciled
                                              : source == "refresh_succeeded" ? model_catalog_revision_source::refresh_succeeded
                                                                              : model_catalog_revision_source::refresh_failed,
                      .registry_generation_ = *required_text(query.get(), 2, "model_catalog_revisions.registry_generation"),
                      .discovery_snapshot_id_ = optional_text(query.get(), 3),
                      .route_generation_id_   = optional_text(query.get(), 4),
                      .readiness_state_       = *required_text(query.get(), 5, "model_catalog_revisions.readiness_state"),
                      .reason_                = *required_text(query.get(), 6, "model_catalog_revisions.reason"),
                      .created_at_            = from_milliseconds(sqlite3_column_int64(query.get(), 7))});
  }
  return result;
}

auto model_registry_repository::latest_catalog_revision_sequence() const -> std::expected<std::uint64_t, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read the catalog high-water on a closed database"));
  statement query;
  if (auto prepared = query.prepare(_database->_impl->connection, R"sql(
SELECT COALESCE(MAX(sequence), 0) FROM model_catalog_revisions
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const auto step = sqlite3_step(query.get());
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(_database->_impl->connection, "read catalog revision high-water"));
  return static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 0));
}

auto model_registry_repository::catalog_revision_for_snapshot(std::string_view snapshot_id) const
    -> std::expected<std::optional<model_catalog_revision>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read catalog revision from a closed database"));
  if (!is_canonical_uuid_v7(snapshot_id))
    return std::unexpected(error(error_code::invalid_data, "model discovery snapshot identity is invalid"));
  statement query;
  if (auto prepared = query.prepare(_database->_impl->connection, R"sql(
SELECT sequence, source_kind, registry_generation, discovery_snapshot_id,
       route_generation_id, readiness_state, reason, created_at
FROM model_catalog_revisions WHERE discovery_snapshot_id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(_database->_impl->connection, query.get(), 1, snapshot_id, "bind catalog revision snapshot"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(_database->_impl->connection, "read catalog revision by snapshot"));
  const auto             source = *required_text(query.get(), 1, "model_catalog_revisions.source_kind");
  model_catalog_revision result{.sequence_ = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 0)),
                                .source_   = source == "refresh_succeeded" ? model_catalog_revision_source::refresh_succeeded
                                                                           : model_catalog_revision_source::refresh_failed,
                                .registry_generation_ =
                                    *required_text(query.get(), 2, "model_catalog_revisions.registry_generation"),
                                .discovery_snapshot_id_ = optional_text(query.get(), 3),
                                .route_generation_id_   = optional_text(query.get(), 4),
                                .readiness_state_ = *required_text(query.get(), 5, "model_catalog_revisions.readiness_state"),
                                .reason_          = *required_text(query.get(), 6, "model_catalog_revisions.reason"),
                                .created_at_      = from_milliseconds(sqlite3_column_int64(query.get(), 7))};
  if (sqlite3_step(query.get()) != SQLITE_DONE)
    return std::unexpected(error(error_code::sqlite, "refresh snapshot has multiple catalog revisions"));
  return result;
}

auto model_registry_repository::clear_catalog_revision_hook() noexcept -> void {
  std::scoped_lock lock(_hook_mutex);
  _hook = {};
}

namespace {

auto agent_turn_status_name(agent_turn_status value) noexcept -> std::string_view {
  switch (value) {
  case agent_turn_status::prepared:
    return "prepared";
  case agent_turn_status::model_pending:
    return "model_pending";
  case agent_turn_status::model_streaming:
    return "model_streaming";
  case agent_turn_status::tool_calls_pending:
    return "tool_calls_pending";
  case agent_turn_status::tool_results_recorded:
    return "tool_results_recorded";
  case agent_turn_status::response_complete:
    return "response_complete";
  case agent_turn_status::response_partial:
    return "response_partial";
  case agent_turn_status::response_ambiguous:
    return "response_ambiguous";
  case agent_turn_status::failed:
    return "failed";
  case agent_turn_status::cancelled:
    return "cancelled";
  case agent_turn_status::deadline_exceeded:
    return "deadline_exceeded";
  }
  std::unreachable();
}

auto parse_agent_turn_status(std::string_view value) -> std::expected<agent_turn_status, error> {
  constexpr std::array values{
      std::pair{std::string_view("prepared"), agent_turn_status::prepared},
      std::pair{std::string_view("model_pending"), agent_turn_status::model_pending},
      std::pair{std::string_view("model_streaming"), agent_turn_status::model_streaming},
      std::pair{std::string_view("tool_calls_pending"), agent_turn_status::tool_calls_pending},
      std::pair{std::string_view("tool_results_recorded"), agent_turn_status::tool_results_recorded},
      std::pair{std::string_view("response_complete"), agent_turn_status::response_complete},
      std::pair{std::string_view("response_partial"), agent_turn_status::response_partial},
      std::pair{std::string_view("response_ambiguous"), agent_turn_status::response_ambiguous},
      std::pair{std::string_view("failed"), agent_turn_status::failed},
      std::pair{std::string_view("cancelled"), agent_turn_status::cancelled},
      std::pair{std::string_view("deadline_exceeded"), agent_turn_status::deadline_exceeded},
  };
  const auto found = std::ranges::find(values, value, &decltype(values)::value_type::first);
  if (found == values.end())
    return std::unexpected(error(error_code::sqlite, "agent turn row has unknown status"));
  return found->second;
}

auto agent_turn_checkpoint_kind_name(agent_turn_checkpoint_kind value) noexcept -> std::string_view {
  switch (value) {
  case agent_turn_checkpoint_kind::input:
    return "input";
  case agent_turn_checkpoint_kind::tool_results:
    return "tool_results";
  case agent_turn_checkpoint_kind::handoff:
    return "handoff";
  case agent_turn_checkpoint_kind::response:
    return "response";
  }
  std::unreachable();
}

auto parse_agent_turn_checkpoint_kind(std::string_view value) -> std::expected<agent_turn_checkpoint_kind, error> {
  if (value == "input")
    return agent_turn_checkpoint_kind::input;
  if (value == "tool_results")
    return agent_turn_checkpoint_kind::tool_results;
  if (value == "handoff")
    return agent_turn_checkpoint_kind::handoff;
  if (value == "response")
    return agent_turn_checkpoint_kind::response;
  return std::unexpected(error(error_code::sqlite, "agent turn checkpoint row has unknown kind"));
}

auto is_terminal_agent_turn_status(agent_turn_status value) noexcept -> bool {
  return value == agent_turn_status::response_complete || value == agent_turn_status::response_partial ||
         value == agent_turn_status::response_ambiguous || value == agent_turn_status::failed ||
         value == agent_turn_status::cancelled || value == agent_turn_status::deadline_exceeded;
}

auto legal_agent_turn_transition(agent_turn_status from, agent_turn_status to) noexcept -> bool {
  if (is_terminal_agent_turn_status(from) || is_terminal_agent_turn_status(to) || from == to)
    return false;
  switch (from) {
  case agent_turn_status::prepared:
    return to == agent_turn_status::model_pending;
  case agent_turn_status::model_pending:
    return to == agent_turn_status::model_streaming;
  case agent_turn_status::model_streaming:
    return to == agent_turn_status::tool_calls_pending || to == agent_turn_status::model_pending;
  case agent_turn_status::tool_calls_pending:
    return to == agent_turn_status::tool_results_recorded;
  case agent_turn_status::tool_results_recorded:
    return to == agent_turn_status::model_pending;
  case agent_turn_status::response_complete:
  case agent_turn_status::response_partial:
  case agent_turn_status::response_ambiguous:
  case agent_turn_status::failed:
  case agent_turn_status::cancelled:
  case agent_turn_status::deadline_exceeded:
    return false;
  }
  std::unreachable();
}

auto json_string_array(std::span<const std::string> values) -> std::string {
  std::string result{"["};
  for (std::size_t index = 0; index < values.size(); ++index) {
    if (index != 0U)
      result += ',';
    result += tool_json_string(values[index]);
  }
  result += ']';
  return result;
}

auto checkpoint_source_manifest(const new_agent_turn_checkpoint& checkpoint) -> std::string {
  return std::format("{{\"artifacts\":{},\"context\":{},\"entries\":{},\"tool_calls\":{}}}",
                     json_string_array(checkpoint.artifact_references_), json_string_array(checkpoint.context_references_),
                     json_string_array(checkpoint.entry_references_), json_string_array(checkpoint.tool_call_references_));
}

auto valid_sha256(std::string_view value) noexcept -> bool {
  return value.size() == 64U && std::ranges::all_of(value, is_lower_hex);
}

auto validate_canonical_json(sqlite3* connection, std::string_view value, std::size_t maximum_bytes,
                             std::string_view required_type, std::string_view field) -> std::expected<void, error> {
  if (auto valid = valid_bounded_json(connection, value, maximum_bytes, field); !valid)
    return valid;
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT json(?1), json_type(?1)"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, value, "bind canonical JSON validation"); !bound)
    return bound;
  if (sqlite3_step(query.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "validate canonical JSON"));
  auto canonical = required_text(query.get(), 0, "canonical JSON");
  auto type      = required_text(query.get(), 1, "canonical JSON type");
  if (!canonical || !type)
    return std::unexpected(error(error_code::sqlite, "canonical JSON validation returned malformed data"));
  if (*canonical != value || *type != required_type)
    return std::unexpected(error(error_code::invalid_data, std::format("{} is not canonical {} JSON", field, required_type)));
  return {};
}

auto validate_reference_list(std::span<const std::string> values, std::string_view field) -> std::expected<void, error> {
  if (values.size() > 4096U)
    return std::unexpected(error(error_code::invalid_data, std::format("{} has too many references", field)));
  std::unordered_set<std::string_view> seen;
  for (const auto& value : values) {
    if (!is_canonical_uuid_v7(value) || !seen.insert(value).second)
      return std::unexpected(error(error_code::invalid_data, std::format("{} contains invalid or duplicate identities", field)));
  }
  return {};
}

auto json_object_has_exact_keys(sqlite3* connection, std::string_view json, std::string_view path,
                                std::initializer_list<std::string_view> expected, std::string_view field)
    -> std::expected<void, error> {
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT key FROM json_each(?1, ?2) ORDER BY key"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, json, "bind closed checkpoint object"); !bound)
    return bound;
  if (auto bound = bind_text(connection, query.get(), 2, path, "bind closed checkpoint path"); !bound)
    return bound;
  std::vector<std::string> actual;
  while (sqlite3_step(query.get()) == SQLITE_ROW) {
    auto key = required_text(query.get(), 0, field);
    if (!key)
      return std::unexpected(error(error_code::invalid_data, std::format("{} contains a malformed field", field)));
    actual.push_back(std::move(*key));
  }
  std::vector<std::string> wanted;
  wanted.reserve(expected.size());
  for (const auto key : expected)
    wanted.emplace_back(key);
  std::ranges::sort(wanted);
  if (actual != wanted)
    return std::unexpected(error(error_code::invalid_data, std::format("{} contains missing or unknown fields", field)));
  return {};
}

auto json_array_objects_have_exact_keys(sqlite3* connection, std::string_view json, std::string_view path,
                                        std::initializer_list<std::string_view> expected, std::string_view field)
    -> std::expected<void, error> {
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT value, type FROM json_each(?1, ?2) ORDER BY key"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, json, "bind checkpoint object array"); !bound)
    return bound;
  if (auto bound = bind_text(connection, query.get(), 2, path, "bind checkpoint object-array path"); !bound)
    return bound;
  while (sqlite3_step(query.get()) == SQLITE_ROW) {
    auto value = required_text(query.get(), 0, field);
    auto type  = required_text(query.get(), 1, field);
    if (!value || !type || *type != "object")
      return std::unexpected(error(error_code::invalid_data, std::format("{} must contain only objects", field)));
    if (auto valid = json_object_has_exact_keys(connection, *value, "$", expected, field); !valid)
      return valid;
  }
  return {};
}

auto checkpoint_json_references(sqlite3* connection, std::string_view json, std::string_view member, std::string_view field)
    -> std::expected<std::vector<std::string>, error> {
  statement  extract;
  const auto path = std::format("$.references.{}", member);
  if (auto prepared = extract.prepare(connection, "SELECT json_extract(?1, ?2), json_type(?1, ?2)"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, extract.get(), 1, json, "bind checkpoint references"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, extract.get(), 2, path, "bind checkpoint reference path"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_step(extract.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "extract checkpoint references"));
  auto value = required_text(extract.get(), 0, field);
  auto type  = required_text(extract.get(), 1, field);
  if (!value || !type || *type != "array")
    return std::unexpected(error(error_code::invalid_data, std::format("{} is not an array", field)));
  auto result = read_json_string_array(connection, *value, field);
  if (!result)
    return std::unexpected(error(error_code::invalid_data, std::format("{} is malformed", field)));
  return result;
}

auto validate_checkpoint(sqlite3* connection, const new_agent_turn_checkpoint& checkpoint) -> std::expected<void, error> {
  if (!is_canonical_uuid_v7(checkpoint.id_) || !valid_sha256(checkpoint.content_sha256_) ||
      !valid_sha256(checkpoint.source_reference_sha256_) ||
      checkpoint.content_sha256_ != crypto::sha256_hex(checkpoint.checkpoint_json_) ||
      checkpoint.source_reference_sha256_ != crypto::sha256_hex(checkpoint_source_manifest(checkpoint)))
    return std::unexpected(error(error_code::invalid_data, "checkpoint identity or digest is invalid"));
  if (auto valid =
          validate_canonical_json(connection, checkpoint.checkpoint_json_, 1024U * 1024U, "object", "checkpoint content");
      !valid)
    return valid;
  if (auto valid =
          validate_canonical_json(connection, checkpoint.remaining_budget_json_, 16384U, "object", "checkpoint remaining budget");
      !valid)
    return valid;
  statement exclusions;
  if (auto prepared = exclusions.prepare(connection, R"sql(
SELECT count(*) FROM json_tree(?1)
WHERE lower(key) IN (
  'delta','partial','partial_delta','reasoning','raw_error','provider_error','error_message',
  'secret','secrets','credential','credentials','api_key','access_token','refresh_token'
)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, exclusions.get(), 1, checkpoint.checkpoint_json_, "bind checkpoint exclusions"); !bound)
    return bound;
  if (sqlite3_step(exclusions.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "validate checkpoint exclusions"));
  if (sqlite3_column_int64(exclusions.get(), 0) != 0)
    return std::unexpected(error(error_code::invalid_data, "checkpoint contains forbidden non-authoritative content"));

  statement shape;
  if (auto prepared = shape.prepare(connection, R"sql(
SELECT CASE ?2
  WHEN 'input' THEN
    json_type(?1, '$.record_version') = 'integer' AND json_extract(?1, '$.record_version') = 2
    AND json_type(?1, '$.context') = 'object'
    AND json_type(?1, '$.context.kind') = 'text'
    AND json_type(?1, '$.context.snapshot_id') = 'text'
    AND json_type(?1, '$.context.snapshot_sha256') = 'text'
    AND json_type(?1, '$.definition') = 'object'
    AND json_type(?1, '$.definition.id') = 'text'
    AND json_type(?1, '$.definition.version') = 'integer'
    AND json_type(?1, '$.definition.policy_sha256') = 'text'
    AND json_type(?1, '$.routing') = 'object'
    AND json_type(?1, '$.tool') = 'object'
    AND json_type(?1, '$.tool.snapshot_id') = 'text'
    AND json_type(?1, '$.tool.snapshot_sha256') = 'text'
    AND json_type(?1, '$.references') = 'object'
    AND json_type(?1, '$.remaining_budget') = 'object'
  WHEN 'tool_results' THEN
    json_type(?1, '$.record_version') = 'integer' AND json_extract(?1, '$.record_version') = 2
    AND json_type(?1, '$.predecessor') = 'object'
    AND json_type(?1, '$.predecessor.id') = 'text'
    AND json_type(?1, '$.predecessor.content_sha256') = 'text'
    AND json_type(?1, '$.tool_calls') = 'array' AND json_array_length(?1, '$.tool_calls') > 0
    AND json_type(?1, '$.remaining_budget') = 'object'
  WHEN 'handoff' THEN
    json_type(?1, '$.record_version') = 'integer' AND json_extract(?1, '$.record_version') = 2
    AND json_type(?1, '$.context') = 'object'
    AND json_type(?1, '$.context.payload') IN ('array','object')
    AND json_type(?1, '$.context.snapshot_id') = 'text'
    AND json_type(?1, '$.context.snapshot_sha256') = 'text'
    AND json_type(?1, '$.decisions') = 'array' AND json_type(?1, '$.entries') = 'array'
    AND json_type(?1, '$.artifacts') = 'array' AND json_type(?1, '$.tool_calls') = 'array'
    AND json_type(?1, '$.predecessor') = 'object'
    AND json_type(?1, '$.predecessor.id') = 'text'
    AND json_type(?1, '$.predecessor.content_sha256') = 'text'
    AND json_type(?1, '$.remaining_budget') = 'object'
    AND json_type(?1, '$.response_schema') IN ('null','object')
  WHEN 'response' THEN
    json_type(?1, '$.record_version') = 'integer' AND json_extract(?1, '$.record_version') = 2
    AND json_type(?1, '$.predecessor') = 'object'
    AND json_type(?1, '$.predecessor.id') = 'text'
    AND json_type(?1, '$.predecessor.content_sha256') = 'text'
    AND json_type(?1, '$.response') = 'object'
    AND json_type(?1, '$.response.reference') = 'text'
    AND json_type(?1, '$.response.content_sha256') = 'text'
    AND json_type(?1, '$.remaining_budget') = 'object'
  ELSE 0
END
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, shape.get(), 1, checkpoint.checkpoint_json_, "bind checkpoint shape"); !bound)
    return bound;
  if (auto bound =
          bind_text(connection, shape.get(), 2, agent_turn_checkpoint_kind_name(checkpoint.kind_), "bind checkpoint kind");
      !bound)
    return bound;
  if (sqlite3_step(shape.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "validate checkpoint shape"));
  if (sqlite3_column_int(shape.get(), 0) != 1)
    return std::unexpected(error(error_code::invalid_data, "checkpoint kind-specific authority shape is invalid"));

  if (auto valid = json_object_has_exact_keys(connection, checkpoint.checkpoint_json_, "$.references",
                                              {"artifacts", "context", "entries", "tool_calls"}, "checkpoint reference manifest");
      !valid)
    return valid;
  const std::array embedded_references{
      std::tuple{std::string_view("context"), std::span<const std::string>(checkpoint.context_references_),
                 std::string_view("checkpoint context references")},
      std::tuple{std::string_view("entries"), std::span<const std::string>(checkpoint.entry_references_),
                 std::string_view("checkpoint entry references")},
      std::tuple{std::string_view("tool_calls"), std::span<const std::string>(checkpoint.tool_call_references_),
                 std::string_view("checkpoint tool-call references")},
      std::tuple{std::string_view("artifacts"), std::span<const std::string>(checkpoint.artifact_references_),
                 std::string_view("checkpoint artifact references")},
  };
  for (const auto& [member, durable, field] : embedded_references) {
    auto embedded = checkpoint_json_references(connection, checkpoint.checkpoint_json_, member, field);
    if (!embedded)
      return std::unexpected(std::move(embedded.error()));
    if (!std::ranges::equal(*embedded, durable))
      return std::unexpected(error(error_code::invalid_data, std::format("{} disagree with durable columns", field)));
  }
  statement budget;
  if (auto prepared = budget.prepare(connection, "SELECT json_extract(?1, '$.remaining_budget')"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, budget.get(), 1, checkpoint.checkpoint_json_, "bind checkpoint budget projection");
      !bound)
    return bound;
  if (sqlite3_step(budget.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "extract checkpoint budget projection"));
  auto embedded_budget = required_text(budget.get(), 0, "checkpoint remaining budget");
  if (!embedded_budget || *embedded_budget != checkpoint.remaining_budget_json_)
    return std::unexpected(error(error_code::invalid_data, "checkpoint remaining budget disagrees with durable column"));

  switch (checkpoint.kind_) {
  case agent_turn_checkpoint_kind::input:
    if (auto valid = json_object_has_exact_keys(
            connection, checkpoint.checkpoint_json_, "$",
            {"context", "definition", "record_version", "references", "remaining_budget", "routing", "tool"}, "input checkpoint");
        !valid)
      return valid;
    if (auto valid = json_object_has_exact_keys(connection, checkpoint.checkpoint_json_, "$.context",
                                                {"kind", "snapshot_id", "snapshot_sha256"}, "input context");
        !valid)
      return valid;
    if (auto valid = json_object_has_exact_keys(connection, checkpoint.checkpoint_json_, "$.definition",
                                                {"id", "policy_sha256", "version"}, "input definition");
        !valid)
      return valid;
    if (auto valid = json_object_has_exact_keys(connection, checkpoint.checkpoint_json_, "$.tool",
                                                {"snapshot_id", "snapshot_sha256"}, "input tool authority");
        !valid)
      return valid;
    break;
  case agent_turn_checkpoint_kind::tool_results:
    if (auto valid = json_object_has_exact_keys(
            connection, checkpoint.checkpoint_json_, "$",
            {"predecessor", "record_version", "references", "remaining_budget", "source_reference_sha256", "tool_calls"},
            "tool-results checkpoint");
        !valid)
      return valid;
    if (auto valid = json_array_objects_have_exact_keys(
            connection, checkpoint.checkpoint_json_, "$.tool_calls",
            {"arguments", "arguments_sha256", "batch", "id", "name", "position", "status", "terminal", "terminal_sha256"},
            "tool-results calls");
        !valid)
      return valid;
    {
      statement source_digest;
      if (auto prepared = source_digest.prepare(connection, "SELECT json_extract(?1, '$.source_reference_sha256')"); !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound =
              bind_text(connection, source_digest.get(), 1, checkpoint.checkpoint_json_, "bind checkpoint source digest");
          !bound)
        return bound;
      if (sqlite3_step(source_digest.get()) != SQLITE_ROW)
        return std::unexpected(sqlite_error(connection, "read checkpoint source digest"));
      auto embedded = required_text(source_digest.get(), 0, "checkpoint source digest");
      if (!embedded || *embedded != checkpoint.source_reference_sha256_)
        return std::unexpected(error(error_code::invalid_data, "checkpoint source digest disagrees with durable column"));
    }
    break;
  case agent_turn_checkpoint_kind::handoff:
    if (auto valid = json_object_has_exact_keys(connection, checkpoint.checkpoint_json_, "$",
                                                {"artifacts", "context", "decisions", "entries", "predecessor", "record_version",
                                                 "references", "remaining_budget", "response_schema", "tool_calls"},
                                                "handoff checkpoint");
        !valid)
      return valid;
    if (auto valid = json_object_has_exact_keys(connection, checkpoint.checkpoint_json_, "$.context",
                                                {"payload", "snapshot_id", "snapshot_sha256"}, "handoff context");
        !valid)
      return valid;
    for (const auto path : {"$.entries", "$.decisions"})
      if (auto valid = json_array_objects_have_exact_keys(
              connection, checkpoint.checkpoint_json_, path,
              {"content", "content_sha256", "id", "kind", "reference_ordinal", "sequence"}, "handoff entries");
          !valid)
        return valid;
    if (auto valid = json_array_objects_have_exact_keys(
            connection, checkpoint.checkpoint_json_, "$.tool_calls",
            {"arguments", "arguments_sha256", "batch", "id", "name", "position", "status", "terminal", "terminal_sha256"},
            "handoff tool calls");
        !valid)
      return valid;
    if (auto valid = json_array_objects_have_exact_keys(connection, checkpoint.checkpoint_json_, "$.artifacts",
                                                        {"byte_size", "content_sha256", "id", "kind", "media_type", "title"},
                                                        "handoff artifacts");
        !valid)
      return valid;
    {
      statement response_schema;
      if (auto prepared = response_schema.prepare(connection, "SELECT json_type(?1, '$.response_schema')"); !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound =
              bind_text(connection, response_schema.get(), 1, checkpoint.checkpoint_json_, "bind handoff response schema");
          !bound)
        return bound;
      if (sqlite3_step(response_schema.get()) != SQLITE_ROW)
        return std::unexpected(sqlite_error(connection, "read handoff response schema"));
      auto type = required_text(response_schema.get(), 0, "handoff response schema type");
      if (type && *type == "object")
        if (auto valid = json_object_has_exact_keys(connection, checkpoint.checkpoint_json_, "$.response_schema",
                                                    {"schema", "sha256", "snapshot_id"}, "handoff response schema");
            !valid)
          return valid;
    }
    break;
  case agent_turn_checkpoint_kind::response:
    if (auto valid = json_object_has_exact_keys(connection, checkpoint.checkpoint_json_, "$",
                                                {"predecessor", "record_version", "references", "remaining_budget", "response"},
                                                "response checkpoint");
        !valid)
      return valid;
    if (auto valid = json_object_has_exact_keys(connection, checkpoint.checkpoint_json_, "$.response",
                                                {"content_sha256", "reference"}, "checkpoint response");
        !valid)
      return valid;
    break;
  }
  if (checkpoint.kind_ != agent_turn_checkpoint_kind::input)
    if (auto valid = json_object_has_exact_keys(connection, checkpoint.checkpoint_json_, "$.predecessor",
                                                {"content_sha256", "id"}, "checkpoint predecessor");
        !valid)
      return valid;
  for (const auto& [values, field] : std::array{
           std::pair{std::span<const std::string>(checkpoint.context_references_), std::string_view("context references")},
           std::pair{std::span<const std::string>(checkpoint.entry_references_), std::string_view("entry references")},
           std::pair{std::span<const std::string>(checkpoint.tool_call_references_), std::string_view("tool-call references")},
           std::pair{std::span<const std::string>(checkpoint.artifact_references_), std::string_view("artifact references")}}) {
    if (auto valid = validate_reference_list(values, field); !valid)
      return valid;
  }
  return {};
}

auto validate_checkpoint_predecessor(sqlite3* connection, std::string_view turn_id, const new_agent_turn_checkpoint& checkpoint)
    -> std::expected<void, error> {
  if (checkpoint.kind_ == agent_turn_checkpoint_kind::input)
    return {};
  statement predecessor;
  if (auto prepared = predecessor.prepare(connection, R"sql(
SELECT previous.id, previous.content_sha256,
       json_extract(?3, '$.predecessor.id'), json_extract(?3, '$.predecessor.content_sha256')
FROM agent_turn_checkpoints previous
JOIN agent_turns turns ON turns.id = ?1 AND turns.current_checkpoint_id = previous.id
WHERE previous.turn_id = ?1 AND previous.id = ?2
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, predecessor.get(), 1, turn_id, "bind checkpoint predecessor turn"); !bound)
    return bound;
  statement current;
  if (auto prepared = current.prepare(connection, "SELECT current_checkpoint_id FROM agent_turns WHERE id = ?1"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, current.get(), 1, turn_id, "bind checkpoint current boundary"); !bound)
    return bound;
  if (sqlite3_step(current.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::conflict, "checkpoint owning turn is missing"));
  auto current_id = required_text(current.get(), 0, "current checkpoint id");
  if (!current_id)
    return std::unexpected(error(error_code::conflict, "checkpoint current boundary is malformed"));
  if (auto bound = bind_text(connection, predecessor.get(), 2, *current_id, "bind current checkpoint predecessor"); !bound)
    return bound;
  if (auto bound = bind_text(connection, predecessor.get(), 3, checkpoint.checkpoint_json_, "bind predecessor payload"); !bound)
    return bound;
  if (sqlite3_step(predecessor.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::conflict, "checkpoint predecessor is not the current accepted boundary"));
  std::array<std::expected<std::string, error>, 4> values{
      required_text(predecessor.get(), 0, "durable predecessor id"),
      required_text(predecessor.get(), 1, "durable predecessor digest"),
      required_text(predecessor.get(), 2, "embedded predecessor id"),
      required_text(predecessor.get(), 3, "embedded predecessor digest"),
  };
  if (std::ranges::any_of(values, [](const auto& value) { return !value; }) || *values[0] != *values[2] ||
      *values[1] != *values[3])
    return std::unexpected(error(error_code::conflict, "checkpoint predecessor disagrees with durable authority"));
  return {};
}

auto checkpoint_embedded_ids(sqlite3* connection, std::string_view json, std::string_view path, std::string_view field)
    -> std::expected<std::vector<std::string>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT json_extract(value, '$.id') FROM json_each(?1, ?2) ORDER BY key");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, json, "bind checkpoint embedded references"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, path, "bind checkpoint embedded-reference path"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<std::string> result;
  while (sqlite3_step(query.get()) == SQLITE_ROW) {
    auto id = required_text(query.get(), 0, field);
    if (!id || !is_canonical_uuid_v7(*id))
      return std::unexpected(error(error_code::invalid_data, std::format("{} contains an invalid identity", field)));
    result.push_back(std::move(*id));
  }
  return result;
}

auto validate_checkpoint_authority(sqlite3* connection, std::string_view turn_id, const new_agent_turn_checkpoint& checkpoint)
    -> std::expected<void, error> {
  statement owner;
  if (auto prepared = owner.prepare(connection, R"sql(
SELECT contexts.id, contexts.console_session_id, turns.run_id, turns.session_id, contexts.snapshot_sha256,
       runs.definition_id, definitions.version, definitions.default_policy_json
FROM agent_turns turns
JOIN agent_sessions sessions ON sessions.id = turns.session_id
JOIN agent_context_snapshots contexts ON contexts.id = sessions.context_snapshot_id
JOIN console_run_links links ON links.console_session_id = contexts.console_session_id AND links.run_id = turns.run_id
JOIN workflow_runs runs ON runs.id = turns.run_id
JOIN workflow_definitions definitions ON definitions.id = runs.definition_id
WHERE turns.id = ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, owner.get(), 1, turn_id, "bind checkpoint owning turn"); !bound)
    return bound;
  if (sqlite3_step(owner.get()) != SQLITE_ROW)
    return std::unexpected(error(error_code::conflict, "checkpoint owning console/run context is unavailable"));
  auto context_id  = required_text(owner.get(), 0, "checkpoint context id");
  auto console_id  = required_text(owner.get(), 1, "checkpoint console id");
  auto run_id      = required_text(owner.get(), 2, "checkpoint run id");
  auto session_id  = required_text(owner.get(), 3, "checkpoint session id");
  auto context_sha = required_text(owner.get(), 4, "checkpoint context digest");
  if (!context_id || !console_id || !run_id || !session_id || !context_sha ||
      checkpoint.context_references_ != std::vector<std::string>{*context_id})
    return std::unexpected(error(error_code::conflict, "checkpoint context reference is incomplete or foreign"));
  if (checkpoint.kind_ == agent_turn_checkpoint_kind::input || checkpoint.kind_ == agent_turn_checkpoint_kind::handoff) {
    statement embedded_context;
    if (auto prepared = embedded_context.prepare(
            connection, "SELECT json_extract(?1, '$.context.snapshot_id'), json_extract(?1, '$.context.snapshot_sha256')");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound =
            bind_text(connection, embedded_context.get(), 1, checkpoint.checkpoint_json_, "bind embedded checkpoint context");
        !bound)
      return bound;
    if (sqlite3_step(embedded_context.get()) != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read embedded checkpoint context"));
    auto embedded_id  = required_text(embedded_context.get(), 0, "embedded checkpoint context id");
    auto embedded_sha = required_text(embedded_context.get(), 1, "embedded checkpoint context digest");
    if (!embedded_id || !embedded_sha || *embedded_id != *context_id || *embedded_sha != *context_sha)
      return std::unexpected(error(error_code::conflict, "embedded checkpoint context disagrees with durable authority"));
  }
  if (checkpoint.kind_ == agent_turn_checkpoint_kind::input) {
    statement embedded;
    if (auto prepared = embedded.prepare(connection, R"sql(
SELECT json_extract(?1, '$.definition.id'), json_extract(?1, '$.definition.version'),
       json_extract(?1, '$.definition.policy_sha256')
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, embedded.get(), 1, checkpoint.checkpoint_json_, "bind input embedded authority");
        !bound)
      return bound;
    if (sqlite3_step(embedded.get()) != SQLITE_ROW || sqlite3_column_type(embedded.get(), 1) != SQLITE_INTEGER ||
        sqlite3_column_int64(embedded.get(), 1) != sqlite3_column_int64(owner.get(), 6))
      return std::unexpected(error(error_code::conflict, "input definition version disagrees with durable authority"));
    auto definition_id      = required_text(embedded.get(), 0, "input embedded definition id");
    auto policy_sha         = required_text(embedded.get(), 2, "input embedded policy digest");
    auto durable_definition = required_text(owner.get(), 5, "durable definition id");
    auto policy_json        = required_text(owner.get(), 7, "durable definition policy");
    if (!definition_id || !policy_sha || !durable_definition || !policy_json || *definition_id != *durable_definition ||
        *policy_sha != crypto::sha256_hex(*policy_json))
      return std::unexpected(error(error_code::conflict, "input embedded authority disagrees with durable snapshots"));
  }
  if (checkpoint.kind_ == agent_turn_checkpoint_kind::input &&
      (!checkpoint.tool_call_references_.empty() || !checkpoint.artifact_references_.empty()))
    return std::unexpected(error(error_code::invalid_data, "input checkpoint cites post-admission authority"));
  if (checkpoint.kind_ == agent_turn_checkpoint_kind::tool_results && checkpoint.tool_call_references_.empty())
    return std::unexpected(error(error_code::invalid_data, "tool-results checkpoint has no terminal tool authority"));

  if (checkpoint.kind_ == agent_turn_checkpoint_kind::tool_results || checkpoint.kind_ == agent_turn_checkpoint_kind::handoff) {
    auto tools = checkpoint_embedded_ids(connection, checkpoint.checkpoint_json_, "$.tool_calls", "embedded tool calls");
    if (!tools || *tools != checkpoint.tool_call_references_)
      return std::unexpected(error(error_code::conflict, "embedded tool-call order disagrees with durable references"));
  }
  if (checkpoint.kind_ == agent_turn_checkpoint_kind::handoff) {
    auto artifacts = checkpoint_embedded_ids(connection, checkpoint.checkpoint_json_, "$.artifacts", "embedded artifacts");
    if (!artifacts || *artifacts != checkpoint.artifact_references_)
      return std::unexpected(error(error_code::conflict, "embedded artifact order disagrees with durable references"));
    statement entries;
    if (auto prepared = entries.prepare(connection, R"sql(
SELECT json_extract(value, '$.id'), json_extract(value, '$.reference_ordinal')
FROM (
  SELECT value FROM json_each(?1, '$.entries')
  UNION ALL
  SELECT value FROM json_each(?1, '$.decisions')
)
ORDER BY json_extract(value, '$.reference_ordinal')
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, entries.get(), 1, checkpoint.checkpoint_json_, "bind handoff entry references");
        !bound)
      return bound;
    std::vector<std::string> ordered_entries;
    std::size_t              ordinal = 1U;
    while (sqlite3_step(entries.get()) == SQLITE_ROW) {
      auto id = required_text(entries.get(), 0, "handoff embedded entry id");
      if (!id || sqlite3_column_type(entries.get(), 1) != SQLITE_INTEGER ||
          sqlite3_column_int64(entries.get(), 1) != static_cast<sqlite3_int64>(ordinal++))
        return std::unexpected(error(error_code::invalid_data, "handoff entry ordinals are malformed or non-contiguous"));
      ordered_entries.push_back(std::move(*id));
    }
    if (ordered_entries != checkpoint.entry_references_)
      return std::unexpected(error(error_code::conflict, "embedded entry order disagrees with durable references"));
  }

  for (const auto& id : checkpoint.tool_call_references_) {
    statement call;
    if (auto prepared = call.prepare(connection, R"sql(
SELECT batch_ordinal, batch_position, tool_name, arguments_json, arguments_sha256, status,
       CASE status WHEN 'tool_succeeded' THEN result_json ELSE error_json END,
       result_sha256
FROM tool_calls
WHERE id = ?1 AND turn_id = ?2 AND record_version = 2
  AND status IN ('tool_succeeded', 'tool_failed') AND completed_at IS NOT NULL
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, call.get(), 1, id, "bind checkpoint tool authority"); !bound)
      return bound;
    if (auto bound = bind_text(connection, call.get(), 2, turn_id, "bind checkpoint tool turn"); !bound)
      return bound;
    if (sqlite3_step(call.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::conflict, "checkpoint tool reference is foreign or nonterminal"));
    if (checkpoint.kind_ == agent_turn_checkpoint_kind::tool_results || checkpoint.kind_ == agent_turn_checkpoint_kind::handoff) {
      statement embedded;
      if (auto prepared = embedded.prepare(connection, R"sql(
SELECT json_extract(value, '$.batch'), json_extract(value, '$.position'),
       json_extract(value, '$.name'), json_extract(value, '$.arguments'),
       json_extract(value, '$.arguments_sha256'), json_extract(value, '$.status'),
       json_extract(value, '$.terminal'), json_extract(value, '$.terminal_sha256')
FROM json_each(?1, '$.tool_calls') WHERE json_extract(value, '$.id') = ?2
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, embedded.get(), 1, checkpoint.checkpoint_json_, "bind embedded tool status"); !bound)
        return bound;
      if (auto bound = bind_text(connection, embedded.get(), 2, id, "bind embedded tool id"); !bound)
        return bound;
      if (sqlite3_step(embedded.get()) != SQLITE_ROW || sqlite3_column_type(embedded.get(), 0) != SQLITE_INTEGER ||
          sqlite3_column_type(embedded.get(), 1) != SQLITE_INTEGER ||
          sqlite3_column_int64(embedded.get(), 0) != sqlite3_column_int64(call.get(), 0) ||
          sqlite3_column_int64(embedded.get(), 1) != sqlite3_column_int64(call.get(), 1))
        return std::unexpected(error(error_code::conflict, "checkpoint embedded tool ordering disagrees with durable result"));
      for (const auto& [index, field] :
           std::array{std::pair{2, std::string_view("name")}, std::pair{3, std::string_view("arguments")},
                      std::pair{4, std::string_view("arguments digest")}, std::pair{5, std::string_view("status")},
                      std::pair{6, std::string_view("terminal content")}}) {
        auto durable = required_text(call.get(), index, std::format("durable tool {}", field));
        auto payload = required_text(embedded.get(), index, std::format("embedded tool {}", field));
        if (!durable || !payload || *durable != *payload)
          return std::unexpected(
              error(error_code::conflict, std::format("checkpoint embedded tool {} disagrees with durable result", field)));
      }
      auto       durable_status = required_text(call.get(), 5, "durable tool status");
      auto       terminal       = required_text(call.get(), 6, "durable terminal content");
      auto       payload_digest = required_text(embedded.get(), 7, "embedded terminal digest");
      const auto durable_digest = durable_status && *durable_status == "tool_succeeded" ? optional_text(call.get(), 7)
                                  : terminal ? std::optional<std::string>{crypto::sha256_hex(*terminal)}
                                             : std::nullopt;
      if (!payload_digest || !durable_digest || *payload_digest != *durable_digest)
        return std::unexpected(
            error(error_code::conflict, "checkpoint embedded tool terminal digest disagrees with durable result"));
    }
  }

  for (const auto& id : checkpoint.entry_references_) {
    statement entry;
    if (auto prepared = entry.prepare(connection, R"sql(
SELECT entries.kind, entries.sequence, entries.content_json,
       EXISTS(SELECT 1 FROM agent_context_snapshot_entries cited
              WHERE cited.snapshot_id = ?3 AND cited.entry_id = entries.id),
       EXISTS(SELECT 1 FROM console_turns accepted
              WHERE accepted.response_entry_id = entries.id AND accepted.console_session_id = ?2
                AND accepted.status = 'completed'),
       EXISTS(SELECT 1 FROM rpc_requests accepted
              WHERE accepted.id = entries.rpc_request_id AND accepted.status = 'completed'
                AND accepted.response_ref = entries.id)
FROM console_entries entries
WHERE entries.id = ?1 AND entries.console_session_id = ?2
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    for (const auto& [index, value] : std::array{std::pair{1, std::string_view(id)}, std::pair{2, std::string_view(*console_id)},
                                                 std::pair{3, std::string_view(*context_id)}})
      if (auto bound = bind_text(connection, entry.get(), index, value, "bind checkpoint entry authority"); !bound)
        return bound;
    if (sqlite3_step(entry.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::conflict, "checkpoint transcript reference is missing or foreign"));
    auto kind = required_text(entry.get(), 0, "checkpoint entry kind");
    if (!kind || (*kind == "user_input" && sqlite3_column_int(entry.get(), 3) == 0) ||
        (*kind == "assistant_output" && sqlite3_column_int(entry.get(), 4) == 0) ||
        (*kind == "command_result" && sqlite3_column_int(entry.get(), 5) == 0) ||
        (*kind != "user_input" && *kind != "assistant_output" && *kind != "command_result"))
      return std::unexpected(error(error_code::conflict, "checkpoint transcript reference is not accepted authority"));
    if (checkpoint.kind_ == agent_turn_checkpoint_kind::handoff) {
      statement embedded;
      if (auto prepared = embedded.prepare(connection, R"sql(
SELECT section, json_extract(value, '$.kind'), json_extract(value, '$.sequence'),
       json_extract(value, '$.content'), json_extract(value, '$.content_sha256')
FROM (
  SELECT 'entries' AS section, value FROM json_each(?1, '$.entries')
  UNION ALL
  SELECT 'decisions' AS section, value FROM json_each(?1, '$.decisions')
) WHERE json_extract(value, '$.id') = ?2
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, embedded.get(), 1, checkpoint.checkpoint_json_, "bind handoff entry payload");
          !bound)
        return bound;
      if (auto bound = bind_text(connection, embedded.get(), 2, id, "bind handoff embedded entry id"); !bound)
        return bound;
      if (sqlite3_step(embedded.get()) != SQLITE_ROW || sqlite3_column_type(embedded.get(), 2) != SQLITE_INTEGER ||
          sqlite3_column_int64(embedded.get(), 2) != sqlite3_column_int64(entry.get(), 1))
        return std::unexpected(error(error_code::conflict, "handoff embedded transcript sequence disagrees with authority"));
      auto       section          = required_text(embedded.get(), 0, "handoff embedded transcript section");
      auto       embedded_kind    = required_text(embedded.get(), 1, "handoff embedded transcript kind");
      auto       durable_content  = required_text(entry.get(), 2, "durable transcript content");
      auto       payload_content  = required_text(embedded.get(), 3, "handoff embedded transcript content");
      auto       payload_digest   = required_text(embedded.get(), 4, "handoff embedded transcript digest");
      const auto expected_section = *kind == "command_result" ? std::string_view("decisions") : std::string_view("entries");
      if (!section || !embedded_kind || !durable_content || !payload_content || !payload_digest || *section != expected_section ||
          *embedded_kind != *kind || *payload_content != *durable_content ||
          *payload_digest != crypto::sha256_hex(*durable_content))
        return std::unexpected(error(error_code::conflict, "handoff embedded transcript disagrees with accepted authority"));
    }
  }
  for (const auto& id : checkpoint.artifact_references_) {
    statement artifact;
    if (auto prepared = artifact.prepare(connection, R"sql(
SELECT kind, title, content_sha256, byte_size, media_type, storage_class, inline_content FROM artifacts
WHERE id = ?1 AND run_id = ?2 AND (session_id IS NULL OR session_id = ?3)
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    for (const auto& [index, value] : std::array{std::pair{1, std::string_view(id)}, std::pair{2, std::string_view(*run_id)},
                                                 std::pair{3, std::string_view(*session_id)}})
      if (auto bound = bind_text(connection, artifact.get(), index, value, "bind checkpoint artifact authority"); !bound)
        return bound;
    if (sqlite3_step(artifact.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::conflict, "checkpoint artifact reference is foreign"));
    auto kind       = required_text(artifact.get(), 0, "durable artifact kind");
    auto title      = required_text(artifact.get(), 1, "durable artifact title");
    auto digest     = required_text(artifact.get(), 2, "durable artifact digest");
    auto media_type = required_text(artifact.get(), 4, "durable artifact media type");
    auto storage    = required_text(artifact.get(), 5, "durable artifact storage class");
    if (!kind || !title || !digest || !media_type || !storage || !valid_sha256(*digest))
      return std::unexpected(error(error_code::conflict, "checkpoint artifact authority is malformed"));
    if (*storage == "inline") {
      auto content = required_text(artifact.get(), 6, "durable inline artifact content");
      if (!content || content->size() != static_cast<std::size_t>(sqlite3_column_int64(artifact.get(), 3)) ||
          crypto::sha256_hex(*content) != *digest)
        return std::unexpected(error(error_code::conflict, "checkpoint inline artifact digest is invalid"));
    }
    if (checkpoint.kind_ == agent_turn_checkpoint_kind::handoff) {
      statement embedded;
      if (auto prepared = embedded.prepare(connection, R"sql(
SELECT json_extract(value, '$.kind'), json_extract(value, '$.title'),
       json_extract(value, '$.content_sha256'), json_extract(value, '$.byte_size'),
       json_extract(value, '$.media_type')
FROM json_each(?1, '$.artifacts') WHERE json_extract(value, '$.id') = ?2
)sql");
          !prepared)
        return std::unexpected(std::move(prepared.error()));
      if (auto bound = bind_text(connection, embedded.get(), 1, checkpoint.checkpoint_json_, "bind handoff artifact payload");
          !bound)
        return bound;
      if (auto bound = bind_text(connection, embedded.get(), 2, id, "bind handoff embedded artifact id"); !bound)
        return bound;
      if (sqlite3_step(embedded.get()) != SQLITE_ROW || sqlite3_column_type(embedded.get(), 3) != SQLITE_INTEGER ||
          sqlite3_column_int64(embedded.get(), 3) != sqlite3_column_int64(artifact.get(), 3))
        return std::unexpected(error(error_code::conflict, "handoff embedded artifact size disagrees with authority"));
      for (const auto& [index, expected, field] :
           std::array{std::tuple{0, std::string_view(*kind), std::string_view("kind")},
                      std::tuple{1, std::string_view(*title), std::string_view("title")},
                      std::tuple{2, std::string_view(*digest), std::string_view("digest")},
                      std::tuple{4, std::string_view(*media_type), std::string_view("media type")}}) {
        auto payload = required_text(embedded.get(), index, std::format("handoff embedded artifact {}", field));
        if (!payload || *payload != expected)
          return std::unexpected(
              error(error_code::conflict, std::format("handoff embedded artifact {} disagrees with authority", field)));
      }
    }
  }
  if (checkpoint.kind_ == agent_turn_checkpoint_kind::handoff) {
    statement schema;
    if (auto prepared = schema.prepare(connection, R"sql(
SELECT json_type(?1, '$.response_schema'), json_extract(?1, '$.response_schema.snapshot_id'),
       json_extract(?1, '$.response_schema.sha256'), json_extract(?1, '$.response_schema.schema'),
       snapshots.id, snapshots.response_schema_sha256, snapshots.response_schema_json, snapshots.record_version
FROM (SELECT 1)
LEFT JOIN (
  SELECT adapter.id, adapter.response_schema_sha256, adapter.response_schema_json, adapter.record_version
  FROM model_attempt_adapter_snapshots adapter
  WHERE adapter.turn_id = ?2 AND adapter.id = json_extract(?1, '$.response_schema.snapshot_id')
) snapshots ON 1
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, schema.get(), 1, checkpoint.checkpoint_json_, "bind handoff response schema"); !bound)
      return bound;
    if (auto bound = bind_text(connection, schema.get(), 2, turn_id, "bind handoff response-schema turn"); !bound)
      return bound;
    if (sqlite3_step(schema.get()) != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read handoff response-schema authority"));
    auto       type            = required_text(schema.get(), 0, "handoff response-schema type");
    auto       payload_id      = optional_text(schema.get(), 1);
    auto       payload_sha     = optional_text(schema.get(), 2);
    auto       payload_json    = optional_text(schema.get(), 3);
    auto       durable_id      = optional_text(schema.get(), 4);
    auto       durable_sha     = optional_text(schema.get(), 5);
    auto       durable_json    = optional_text(schema.get(), 6);
    const auto durable_version = sqlite3_column_type(schema.get(), 7) == SQLITE_INTEGER
                                     ? std::optional{sqlite3_column_int64(schema.get(), 7)}
                                     : std::nullopt;
    const auto no_schema       = type && *type == "null" && !payload_id && !payload_sha && !payload_json && !durable_id &&
                                 !durable_sha && !durable_json && !durable_version;
    const auto exact_schema =
        type && *type == "object" && payload_id && payload_sha && payload_json && durable_id && durable_sha && durable_json &&
        durable_version == 2 && *payload_id == *durable_id && *payload_sha == *durable_sha && *payload_json == *durable_json &&
        *payload_sha == crypto::sha256_hex(*payload_json) &&
        validate_canonical_json(connection, *payload_json, 128U * 1024U, "object", "handoff response schema");
    if (!no_schema && !exact_schema)
      return std::unexpected(error(error_code::conflict, "handoff response schema disagrees with durable adapter authority"));
  }
  if (checkpoint.kind_ == agent_turn_checkpoint_kind::response) {
    statement response;
    if (auto prepared = response.prepare(connection, R"sql(
SELECT json_extract(?1, '$.response.reference'), json_extract(?1, '$.response.content_sha256')
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, response.get(), 1, checkpoint.checkpoint_json_, "bind checkpoint response"); !bound)
      return bound;
    if (sqlite3_step(response.get()) != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read checkpoint response"));
    auto                       reference         = required_text(response.get(), 0, "checkpoint response reference");
    auto                       digest            = required_text(response.get(), 1, "checkpoint response digest");
    constexpr std::string_view console_prefix    = "console-entry:";
    constexpr std::string_view activity_prefix   = "activity-result:";
    const auto                 console_response  = reference && reference->starts_with(console_prefix);
    const auto                 activity_response = reference && reference->starts_with(activity_prefix);
    const auto                 authority_id = console_response    ? std::string_view(*reference).substr(console_prefix.size())
                                              : activity_response ? std::string_view(*reference).substr(activity_prefix.size())
                                                                  : std::string_view{};
    if (!reference || !digest || !valid_sha256(*digest) || !is_canonical_uuid_v7(authority_id))
      return std::unexpected(error(error_code::invalid_data, "checkpoint response reference is malformed"));
    statement  accepted;
    const auto sql = console_response ? R"sql(
SELECT entries.content_json
FROM console_entries entries
JOIN console_turns accepted ON accepted.response_entry_id = entries.id
WHERE entries.id = ?1 AND entries.console_session_id = ?2 AND entries.kind = 'assistant_output'
  AND accepted.run_id = ?3 AND accepted.status = 'completed'
)sql"
                                      : R"sql(
SELECT result_json FROM activities
WHERE id = ?1 AND run_id = ?3 AND status IN ('running', 'completed') AND result_json IS NOT NULL
)sql";
    if (auto prepared = accepted.prepare(connection, sql); !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, accepted.get(), 1, authority_id, "bind checkpoint response authority"); !bound)
      return bound;
    if (console_response)
      if (auto bound = bind_text(connection, accepted.get(), 2, *console_id, "bind checkpoint response console"); !bound)
        return bound;
    if (auto bound = bind_text(connection, accepted.get(), 3, *run_id, "bind checkpoint response run"); !bound)
      return bound;
    if (sqlite3_step(accepted.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::conflict, "checkpoint response is foreign or unaccepted"));
    auto content = required_text(accepted.get(), 0, "checkpoint accepted response content");
    if (!content || crypto::sha256_hex(*content) != *digest)
      return std::unexpected(error(error_code::conflict, "checkpoint response digest disagrees with accepted content"));
  }
  return {};
}

auto verify_live_turn_fence(sqlite3* connection, std::string_view turn_id, std::uint64_t turn_generation,
                            std::uint64_t run_control_generation, std::uint64_t cancellation_generation)
    -> std::expected<void, error> {
  statement fence;
  if (auto prepared = fence.prepare(connection, R"sql(
SELECT count(*)
FROM agent_turns turns
JOIN workflow_runs runs ON runs.id = turns.run_id
WHERE turns.id = ?1 AND turns.generation = ?2
  AND turns.run_control_generation = ?3 AND turns.cancellation_generation = ?4
  AND runs.control_generation = ?3 AND runs.cancellation_generation = ?4
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, fence.get(), 1, turn_id, "bind live turn fence"); !bound)
    return bound;
  if (sqlite3_bind_int64(fence.get(), 2, static_cast<sqlite3_int64>(turn_generation)) != SQLITE_OK ||
      sqlite3_bind_int64(fence.get(), 3, static_cast<sqlite3_int64>(run_control_generation)) != SQLITE_OK ||
      sqlite3_bind_int64(fence.get(), 4, static_cast<sqlite3_int64>(cancellation_generation)) != SQLITE_OK ||
      sqlite3_step(fence.get()) != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "verify live turn fence"));
  if (sqlite3_column_int64(fence.get(), 0) != 1)
    return std::unexpected(error(error_code::conflict, "live workflow run rejected stale generalized-turn writer"));
  return {};
}

auto read_json_string_array(sqlite3* connection, std::string_view json, std::string_view field)
    -> std::expected<std::vector<std::string>, error> {
  statement query;
  if (auto prepared = query.prepare(connection, "SELECT value, type FROM json_each(?1) ORDER BY key"); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, json, "bind stored reference array"); !bound)
    return std::unexpected(std::move(bound.error()));
  std::vector<std::string> result;
  while (sqlite3_step(query.get()) == SQLITE_ROW) {
    auto value = required_text(query.get(), 0, field);
    auto type  = required_text(query.get(), 1, field);
    if (!value || !type || *type != "text")
      return std::unexpected(error(error_code::conflict, std::format("stored {} is malformed", field)));
    result.push_back(std::move(*value));
  }
  return result;
}

auto read_agent_turn_row(sqlite3_stmt* row) -> std::expected<agent_turn, error> {
  auto id          = required_text(row, 0, "agent_turns.id");
  auto session     = required_text(row, 1, "agent_turns.session_id");
  auto run         = required_text(row, 3, "agent_turns.run_id");
  auto activity    = required_text(row, 4, "agent_turns.activity_id");
  auto status      = required_text(row, 6, "agent_turns.status");
  auto initial     = required_text(row, 8, "agent_turns.initial_checkpoint_id");
  auto current     = required_text(row, 9, "agent_turns.current_checkpoint_id");
  auto budget      = required_text(row, 10, "agent_turns.budget_json");
  auto budget_hash = required_text(row, 11, "agent_turns.budget_sha256");
  if (!id || !session || !run || !activity || !status || !initial || !current || !budget || !budget_hash)
    return std::unexpected(error(error_code::sqlite, "agent turn row is malformed"));
  auto parsed = parse_agent_turn_status(*status);
  if (!parsed)
    return std::unexpected(std::move(parsed.error()));
  return agent_turn{
      .id_                       = std::move(*id),
      .session_id_               = std::move(*session),
      .ordinal_                  = static_cast<std::size_t>(sqlite3_column_int64(row, 2)),
      .run_id_                   = std::move(*run),
      .activity_id_              = std::move(*activity),
      .console_turn_id_          = optional_text(row, 5),
      .status_                   = *parsed,
      .generation_               = static_cast<std::uint64_t>(sqlite3_column_int64(row, 7)),
      .initial_checkpoint_id_    = std::move(*initial),
      .current_checkpoint_id_    = std::move(*current),
      .budget_json_              = std::move(*budget),
      .budget_sha256_            = std::move(*budget_hash),
      .accepted_response_sha256_ = optional_text(row, 12),
      .accepted_response_ref_    = optional_text(row, 13),
      .failure_class_            = optional_text(row, 14),
      .run_control_generation_   = static_cast<std::uint64_t>(sqlite3_column_int64(row, 15)),
      .cancellation_generation_  = static_cast<std::uint64_t>(sqlite3_column_int64(row, 16)),
      .deadline_at_              = column_timestamp(row, 17),
      .created_at_               = from_milliseconds(sqlite3_column_int64(row, 18)),
      .updated_at_               = from_milliseconds(sqlite3_column_int64(row, 19)),
      .completed_at_             = column_timestamp(row, 20),
  };
}

constexpr std::string_view agent_turn_columns =
    "id, session_id, ordinal, run_id, activity_id, console_turn_id, status, generation, initial_checkpoint_id, "
    "current_checkpoint_id, budget_json, budget_sha256, accepted_response_sha256, accepted_response_ref, failure_class, "
    "run_control_generation, cancellation_generation, deadline_at, created_at, updated_at, completed_at";

auto select_agent_turn(sqlite3* connection, std::string_view id) -> std::expected<std::optional<agent_turn>, error> {
  statement  query;
  const auto sql = std::format("SELECT {} FROM agent_turns WHERE id = ?1", agent_turn_columns);
  if (auto prepared = query.prepare(connection, sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind agent turn lookup"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read agent turn"));
  auto result = read_agent_turn_row(query.get());
  if (!result)
    return std::unexpected(std::move(result.error()));
  return std::move(*result);
}

auto read_agent_turn_checkpoint_row(sqlite3* connection, sqlite3_stmt* row) -> std::expected<agent_turn_checkpoint, error> {
  auto id           = required_text(row, 0, "agent_turn_checkpoints.id");
  auto turn         = required_text(row, 1, "agent_turn_checkpoints.turn_id");
  auto kind         = required_text(row, 3, "agent_turn_checkpoints.kind");
  auto content      = required_text(row, 4, "agent_turn_checkpoints.checkpoint_json");
  auto content_hash = required_text(row, 5, "agent_turn_checkpoints.content_sha256");
  auto source_hash  = required_text(row, 6, "agent_turn_checkpoints.source_reference_sha256");
  auto contexts     = required_text(row, 7, "agent_turn_checkpoints.context_references_json");
  auto entries      = required_text(row, 8, "agent_turn_checkpoints.entry_references_json");
  auto calls        = required_text(row, 9, "agent_turn_checkpoints.tool_call_references_json");
  auto artifacts    = required_text(row, 10, "agent_turn_checkpoints.artifact_references_json");
  auto budget       = required_text(row, 11, "agent_turn_checkpoints.remaining_budget_json");
  if (!id || !turn || !kind || !content || !content_hash || !source_hash || !contexts || !entries || !calls || !artifacts ||
      !budget)
    return std::unexpected(error(error_code::sqlite, "agent turn checkpoint row is malformed"));
  auto parsed_kind   = parse_agent_turn_checkpoint_kind(*kind);
  auto context_refs  = read_json_string_array(connection, *contexts, "checkpoint context references");
  auto entry_refs    = read_json_string_array(connection, *entries, "checkpoint entry references");
  auto call_refs     = read_json_string_array(connection, *calls, "checkpoint tool-call references");
  auto artifact_refs = read_json_string_array(connection, *artifacts, "checkpoint artifact references");
  if (!parsed_kind || !context_refs || !entry_refs || !call_refs || !artifact_refs)
    return std::unexpected(error(error_code::conflict, "agent turn checkpoint enum or references are malformed"));
  new_agent_turn_checkpoint validation{.id_                      = *id,
                                       .kind_                    = *parsed_kind,
                                       .checkpoint_json_         = *content,
                                       .content_sha256_          = *content_hash,
                                       .source_reference_sha256_ = *source_hash,
                                       .context_references_      = *context_refs,
                                       .entry_references_        = *entry_refs,
                                       .tool_call_references_    = *call_refs,
                                       .artifact_references_     = *artifact_refs,
                                       .remaining_budget_json_   = *budget,
                                       .created_at_              = from_milliseconds(sqlite3_column_int64(row, 12))};
  if (auto valid = validate_checkpoint(connection, validation); !valid)
    return std::unexpected(error(error_code::conflict, "durable checkpoint digest or canonical form is invalid"));
  const auto ordinal = static_cast<std::size_t>(sqlite3_column_int64(row, 2));
  if (ordinal == 1U) {
    if (*parsed_kind != agent_turn_checkpoint_kind::input)
      return std::unexpected(error(error_code::conflict, "durable initial checkpoint kind is invalid"));
  } else {
    statement predecessor;
    if (auto prepared = predecessor.prepare(connection, R"sql(
SELECT previous.id, previous.content_sha256,
       json_extract(?3, '$.predecessor.id'), json_extract(?3, '$.predecessor.content_sha256')
FROM agent_turn_checkpoints previous
WHERE previous.turn_id = ?1 AND previous.ordinal = ?2
)sql");
        !prepared)
      return std::unexpected(std::move(prepared.error()));
    if (auto bound = bind_text(connection, predecessor.get(), 1, *turn, "bind durable checkpoint turn"); !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_bind_int64(predecessor.get(), 2, static_cast<sqlite3_int64>(ordinal - 1U)) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind durable checkpoint predecessor ordinal"));
    if (auto bound = bind_text(connection, predecessor.get(), 3, validation.checkpoint_json_, "bind durable checkpoint payload");
        !bound)
      return std::unexpected(std::move(bound.error()));
    if (sqlite3_step(predecessor.get()) != SQLITE_ROW)
      return std::unexpected(error(error_code::conflict, "durable checkpoint predecessor is missing"));
    std::array<std::expected<std::string, error>, 4> values{
        required_text(predecessor.get(), 0, "durable predecessor id"),
        required_text(predecessor.get(), 1, "durable predecessor digest"),
        required_text(predecessor.get(), 2, "embedded predecessor id"),
        required_text(predecessor.get(), 3, "embedded predecessor digest"),
    };
    if (std::ranges::any_of(values, [](const auto& value) { return !value; }) || *values[0] != *values[2] ||
        *values[1] != *values[3])
      return std::unexpected(error(error_code::conflict, "durable checkpoint predecessor binding is invalid"));
  }
  if (auto valid = validate_checkpoint_authority(connection, *turn, validation); !valid)
    return std::unexpected(error(error_code::conflict,
                                 std::format("durable checkpoint accepted authority is invalid: {}", valid.error().message())));
  return agent_turn_checkpoint{.id_                      = std::move(*id),
                               .turn_id_                 = std::move(*turn),
                               .ordinal_                 = ordinal,
                               .kind_                    = *parsed_kind,
                               .checkpoint_json_         = std::move(*content),
                               .content_sha256_          = std::move(*content_hash),
                               .source_reference_sha256_ = std::move(*source_hash),
                               .context_references_      = std::move(*context_refs),
                               .entry_references_        = std::move(*entry_refs),
                               .tool_call_references_    = std::move(*call_refs),
                               .artifact_references_     = std::move(*artifact_refs),
                               .remaining_budget_json_   = std::move(*budget),
                               .created_at_              = validation.created_at_};
}

constexpr std::string_view agent_turn_checkpoint_columns =
    "id, turn_id, ordinal, kind, checkpoint_json, content_sha256, source_reference_sha256, context_references_json, "
    "entry_references_json, tool_call_references_json, artifact_references_json, remaining_budget_json, created_at";

auto select_agent_turn_checkpoint(sqlite3* connection, std::string_view id)
    -> std::expected<std::optional<agent_turn_checkpoint>, error> {
  statement  query;
  const auto sql = std::format("SELECT {} FROM agent_turn_checkpoints WHERE id = ?1", agent_turn_checkpoint_columns);
  if (auto prepared = query.prepare(connection, sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind agent turn checkpoint lookup"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read agent turn checkpoint"));
  auto result = read_agent_turn_checkpoint_row(connection, query.get());
  if (!result)
    return std::unexpected(std::move(result.error()));
  return std::move(*result);
}

auto read_adapter_snapshot_row(sqlite3_stmt* row) -> std::expected<model_attempt_adapter_snapshot, error> {
  if (sqlite3_column_type(row, 19) != SQLITE_INTEGER || sqlite3_column_int64(row, 19) != 2 ||
      sqlite3_column_type(row, 20) != SQLITE_TEXT || sqlite3_column_type(row, 21) != SQLITE_TEXT ||
      sqlite3_column_type(row, 22) != SQLITE_TEXT || sqlite3_column_type(row, 23) != SQLITE_TEXT ||
      sqlite3_column_type(row, 24) != SQLITE_TEXT)
    return std::unexpected(
        error(error_code::conflict, "generalized adapter snapshot lacks reconstructable executable authority"));
  std::array<std::expected<std::string, error>, 21> required{
      required_text(row, 0, "model_attempt_adapter_snapshots.id"),
      required_text(row, 1, "model_attempt_adapter_snapshots.attempt_id"),
      required_text(row, 2, "model_attempt_adapter_snapshots.turn_id"),
      required_text(row, 3, "model_attempt_adapter_snapshots.provider"),
      required_text(row, 4, "model_attempt_adapter_snapshots.model"),
      required_text(row, 5, "model_attempt_adapter_snapshots.adapter_profile"),
      required_text(row, 6, "model_attempt_adapter_snapshots.adapter_version"),
      required_text(row, 7, "model_attempt_adapter_snapshots.adapter_sha256"),
      required_text(row, 8, "model_attempt_adapter_snapshots.capabilities_json"),
      required_text(row, 9, "model_attempt_adapter_snapshots.capabilities_sha256"),
      required_text(row, 10, "model_attempt_adapter_snapshots.prompt_compiler_version"),
      required_text(row, 11, "model_attempt_adapter_snapshots.tokenizer_version"),
      required_text(row, 12, "model_attempt_adapter_snapshots.tool_presentation_sha256"),
      required_text(row, 13, "model_attempt_adapter_snapshots.response_schema_sha256"),
      required_text(row, 14, "model_attempt_adapter_snapshots.identity_rules_json"),
      required_text(row, 15, "model_attempt_adapter_snapshots.routing_snapshot_id"),
      required_text(row, 17, "model_attempt_adapter_snapshots.input_checkpoint_sha256"),
      required_text(row, 20, "model_attempt_adapter_snapshots.response_schema_json"),
      required_text(row, 22, "model_attempt_adapter_snapshots.adapter_manifest_json"),
      required_text(row, 23, "model_attempt_adapter_snapshots.tool_presentation_json"),
      required_text(row, 24, "model_attempt_adapter_snapshots.identity_rules_sha256"),
  };
  if (!std::ranges::all_of(required, &decltype(required)::value_type::has_value))
    return std::unexpected(error(error_code::sqlite, "attempt adapter snapshot row is malformed"));
  return model_attempt_adapter_snapshot{
      .record_version_           = 2U,
      .id_                       = std::move(*required[0]),
      .attempt_id_               = std::move(*required[1]),
      .turn_id_                  = std::move(*required[2]),
      .provider_                 = std::move(*required[3]),
      .model_                    = std::move(*required[4]),
      .adapter_profile_          = std::move(*required[5]),
      .adapter_version_          = std::move(*required[6]),
      .adapter_manifest_json_    = std::move(*required[18]),
      .adapter_sha256_           = std::move(*required[7]),
      .capabilities_json_        = std::move(*required[8]),
      .capabilities_sha256_      = std::move(*required[9]),
      .prompt_compiler_version_  = std::move(*required[10]),
      .tokenizer_version_        = std::move(*required[11]),
      .tool_presentation_json_   = std::move(*required[19]),
      .tool_presentation_sha256_ = std::move(*required[12]),
      .response_schema_json_     = std::move(*required[17]),
      .response_schema_sha256_   = std::move(*required[13]),
      .identity_rules_json_      = std::move(*required[14]),
      .identity_rules_sha256_    = std::move(*required[20]),
      .routing_snapshot_id_      = std::move(*required[15]),
      .route_candidate_ordinal_  = static_cast<std::size_t>(sqlite3_column_int64(row, 16)),
      .input_checkpoint_sha256_  = std::move(*required[16]),
      .created_at_               = from_milliseconds(sqlite3_column_int64(row, 18)),
      .routing_authority_kind_   = std::string(reinterpret_cast<const char*>(sqlite3_column_text(row, 21))),
  };
}

constexpr std::string_view adapter_snapshot_columns =
    "id, attempt_id, turn_id, provider, model, adapter_profile, adapter_version, adapter_sha256, capabilities_json, "
    "capabilities_sha256, prompt_compiler_version, tokenizer_version, tool_presentation_sha256, response_schema_sha256, "
    "identity_rules_json, routing_snapshot_id, route_candidate_ordinal, input_checkpoint_sha256, created_at, record_version, "
    "response_schema_json, routing_authority_kind, adapter_manifest_json, tool_presentation_json, identity_rules_sha256";

auto select_adapter_snapshot(sqlite3* connection, std::string_view id)
    -> std::expected<std::optional<model_attempt_adapter_snapshot>, error> {
  statement  query;
  const auto sql = std::format("SELECT {} FROM model_attempt_adapter_snapshots WHERE id = ?1", adapter_snapshot_columns);
  if (auto prepared = query.prepare(connection, sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind adapter snapshot lookup"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read adapter snapshot"));
  auto snapshot = read_adapter_snapshot_row(query.get());
  if (!snapshot)
    return std::unexpected(std::move(snapshot.error()));
  return std::move(*snapshot);
}

auto select_frozen_model_attempt(sqlite3* connection, std::string_view attempt_id)
    -> std::expected<std::optional<frozen_model_attempt>, error> {
  auto attempt = select_model_attempt(connection, attempt_id);
  if (!attempt)
    return std::unexpected(std::move(attempt.error()));
  if (!*attempt)
    return std::nullopt;
  statement query;
  if (auto prepared = query.prepare(connection, R"sql(
SELECT continuation_ordinal, input_checkpoint_id, adapter_snapshot_id, turn_id
FROM model_attempts WHERE id = ?1 AND record_version = 2
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, attempt_id, "bind frozen model attempt lookup"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::nullopt;
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read frozen model attempt"));
  auto input_id    = required_text(query.get(), 1, "model_attempts.input_checkpoint_id");
  auto snapshot_id = required_text(query.get(), 2, "model_attempts.adapter_snapshot_id");
  auto turn_id     = required_text(query.get(), 3, "model_attempts.turn_id");
  if (!input_id || !snapshot_id || !turn_id)
    return std::unexpected(error(error_code::conflict, "frozen model attempt aggregate is malformed"));
  auto snapshot = select_adapter_snapshot(connection, *snapshot_id);
  if (!snapshot || !*snapshot)
    return std::unexpected(snapshot ? error(error_code::conflict, "frozen adapter snapshot is missing")
                                    : std::move(snapshot.error()));
  auto checkpoint = select_agent_turn_checkpoint(connection, *input_id);
  if (!checkpoint || !*checkpoint)
    return std::unexpected(checkpoint ? error(error_code::conflict, "frozen adapter checkpoint is missing")
                                      : std::move(checkpoint.error()));
  const auto& adapter = **snapshot;
  const auto  route_matches =
      (adapter.routing_authority_kind_ == "console_turn" && (*attempt)->turn_routing_snapshot_id_ &&
       (*attempt)->turn_route_candidate_ordinal_ && adapter.routing_snapshot_id_ == *(*attempt)->turn_routing_snapshot_id_ &&
       adapter.route_candidate_ordinal_ == *(*attempt)->turn_route_candidate_ordinal_) ||
      (adapter.routing_authority_kind_ == "workflow_profile" && !(*attempt)->turn_routing_snapshot_id_ &&
       !(*attempt)->turn_route_candidate_ordinal_ && adapter.routing_snapshot_id_ == adapter.turn_id_);
  if (adapter.attempt_id_ != (*attempt)->id_ || adapter.turn_id_ != *turn_id || adapter.provider_ != (*attempt)->provider_ ||
      adapter.model_ != (*attempt)->model_ || !route_matches ||
      adapter.input_checkpoint_sha256_ != (**checkpoint).content_sha256_ ||
      adapter.adapter_sha256_ != crypto::sha256_hex(adapter.adapter_manifest_json_) ||
      adapter.capabilities_sha256_ != crypto::sha256_hex(adapter.capabilities_json_) ||
      adapter.tool_presentation_sha256_ != crypto::sha256_hex(adapter.tool_presentation_json_) ||
      adapter.identity_rules_sha256_ != crypto::sha256_hex(adapter.identity_rules_json_) ||
      !valid_sha256(adapter.adapter_sha256_) || !valid_sha256(adapter.capabilities_sha256_) ||
      !valid_sha256(adapter.tool_presentation_sha256_) ||
      adapter.response_schema_sha256_ != crypto::sha256_hex(adapter.response_schema_json_) ||
      !valid_sha256(adapter.response_schema_sha256_) || !valid_sha256(adapter.input_checkpoint_sha256_) ||
      !valid_sha256(adapter.identity_rules_sha256_) ||
      !validate_canonical_json(connection, adapter.adapter_manifest_json_, 65536U, "object", "adapter manifest") ||
      !validate_canonical_json(connection, adapter.capabilities_json_, 65536U, "object", "adapter capabilities") ||
      !validate_canonical_json(connection, adapter.tool_presentation_json_, 262144U, "object", "tool presentation") ||
      !validate_canonical_json(connection, adapter.response_schema_json_, 131072U, "object", "adapter response schema") ||
      !validate_canonical_json(connection, adapter.identity_rules_json_, 65536U, "object", "adapter identity rules"))
    return std::unexpected(error(error_code::conflict, "frozen adapter snapshot failed integrity validation"));
  statement  route;
  const auto route_sql = adapter.routing_authority_kind_ == "console_turn" ? R"sql(
SELECT count(*) FROM console_turn_route_candidates
WHERE routing_snapshot_id = ?1 AND ordinal = ?2 AND provider = ?3 AND model = ?4
)sql"
                                                                           : R"sql(
SELECT count(*)
FROM agent_turns turns
JOIN agent_sessions sessions ON sessions.id = turns.session_id
JOIN agent_turn_checkpoints input ON input.id = turns.initial_checkpoint_id
JOIN json_each(input.checkpoint_json, '$.routing.candidates') candidate
JOIN model_attempts attempt ON attempt.id = ?6
WHERE turns.id = ?1 AND turns.id = ?5
  AND json_extract(input.checkpoint_json, '$.routing.mode') = 'workflow'
  AND json_extract(input.checkpoint_json, '$.routing.profile') = sessions.model_profile
  AND cast(candidate.key AS integer) + 1 = ?2
  AND json_extract(candidate.value, '$.provider') = ?3
  AND json_extract(candidate.value, '$.model') = ?4
  AND json_extract(candidate.value, '$.endpoint_adapter') = attempt.endpoint_adapter
  AND json_extract(candidate.value, '$.registry_entry_version') = attempt.registry_entry_version
  AND json_extract(candidate.value, '$.registry_generation') = attempt.registry_generation
  AND json_extract(candidate.value, '$.discovery_snapshot_id') = attempt.discovery_snapshot_id
  AND json_extract(candidate.value, '$.qualification_hash') = attempt.qualification_hash
)sql";
  if (auto prepared = route.prepare(connection, route_sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  for (const auto& [index, value] :
       std::array{std::pair{1, std::string_view(adapter.routing_snapshot_id_)}, std::pair{3, std::string_view(adapter.provider_)},
                  std::pair{4, std::string_view(adapter.model_)}})
    if (auto bound = bind_text(connection, route.get(), index, value, "bind frozen adapter route evidence"); !bound)
      return std::unexpected(std::move(bound.error()));
  if (adapter.routing_authority_kind_ == "workflow_profile")
    for (const auto& [index, value] :
         std::array{std::pair{5, std::string_view(adapter.turn_id_)}, std::pair{6, std::string_view(adapter.attempt_id_)}})
      if (auto bound = bind_text(connection, route.get(), index, value, "bind frozen workflow route authority"); !bound)
        return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(route.get(), 2, static_cast<sqlite3_int64>(adapter.route_candidate_ordinal_)) != SQLITE_OK ||
      sqlite3_step(route.get()) != SQLITE_ROW || sqlite3_column_int64(route.get(), 0) != 1)
    return std::unexpected(error(error_code::conflict, "frozen adapter route evidence is invalid"));

  auto      dispatch_authority = model_attempt_dispatch_authority::pending;
  statement dispatch;
  if (auto prepared = dispatch.prepare(connection, R"sql(
SELECT ordinal, provider_request_id
FROM model_effects
WHERE attempt_id = ?1 AND kind = 'request_dispatched'
ORDER BY ordinal
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, dispatch.get(), 1, attempt_id, "bind frozen attempt dispatch authority"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto dispatch_step = sqlite3_step(dispatch.get());
  if (dispatch_step == SQLITE_ROW) {
    auto provider_request_id = required_text(dispatch.get(), 1, "model_effects.provider_request_id");
    // A terminal provider response may replace the attempt's dispatch identity; a running attempt may not.
    if (sqlite3_column_int64(dispatch.get(), 0) != 1 || !provider_request_id || !(*attempt)->provider_request_id_ ||
        ((*attempt)->status_ == model_attempt_status::running && *provider_request_id != *(*attempt)->provider_request_id_) ||
        sqlite3_step(dispatch.get()) != SQLITE_DONE)
      return std::unexpected(error(error_code::conflict, "frozen attempt dispatch authority is inconsistent"));
    dispatch_authority = model_attempt_dispatch_authority::dispatched;
  } else if (dispatch_step != SQLITE_DONE || (*attempt)->provider_request_id_) {
    return std::unexpected(error(error_code::conflict, "frozen attempt dispatch authority is inconsistent"));
  }
  std::vector<model_usage> usage;
  statement                usages;
  if (auto prepared = usages.prepare(connection, R"sql(
SELECT id, attempt_id, effect_id, input_tokens, output_tokens, cached_tokens, latency_ms, created_at
FROM model_usage WHERE attempt_id = ?1 ORDER BY created_at, id LIMIT 257
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, usages.get(), 1, attempt_id, "bind frozen attempt usage"); !bound)
    return std::unexpected(std::move(bound.error()));
  int usage_step{};
  while ((usage_step = sqlite3_step(usages.get())) == SQLITE_ROW) {
    auto id               = required_text(usages.get(), 0, "model_usage.id");
    auto attempt_identity = required_text(usages.get(), 1, "model_usage.attempt_id");
    auto effect_id        = required_text(usages.get(), 2, "model_usage.effect_id");
    if (!id || !attempt_identity || !effect_id)
      return std::unexpected(error(error_code::sqlite, "model usage row is malformed"));
    usage.push_back(model_usage{.id_            = std::move(*id),
                                .attempt_id_    = std::move(*attempt_identity),
                                .effect_id_     = std::move(*effect_id),
                                .input_tokens_  = static_cast<std::size_t>(sqlite3_column_int64(usages.get(), 3)),
                                .output_tokens_ = static_cast<std::size_t>(sqlite3_column_int64(usages.get(), 4)),
                                .cached_tokens_ = static_cast<std::size_t>(sqlite3_column_int64(usages.get(), 5)),
                                .latency_ms_    = static_cast<std::size_t>(sqlite3_column_int64(usages.get(), 6)),
                                .created_at_    = from_milliseconds(sqlite3_column_int64(usages.get(), 7))});
  }
  if (usage_step != SQLITE_DONE)
    return std::unexpected(sqlite_error(connection, "read frozen attempt usage"));
  const auto usage_overflow = usage.size() > 256U;
  return frozen_model_attempt{.attempt_              = std::move(**attempt),
                              .continuation_ordinal_ = static_cast<std::size_t>(sqlite3_column_int64(query.get(), 0)),
                              .input_checkpoint_id_  = std::move(*input_id),
                              .adapter_snapshot_     = std::move(**snapshot),
                              .dispatch_authority_   = dispatch_authority,
                              .usage_overflow_       = usage_overflow,
                              .usage_                = std::move(usage)};
}

} // namespace

auto agent_turn_checkpoint_source_digest(std::span<const std::string> context_references,
                                         std::span<const std::string> entry_references,
                                         std::span<const std::string> tool_call_references,
                                         std::span<const std::string> artifact_references) -> std::string {
  return crypto::sha256_hex(std::format("{{\"artifacts\":{},\"context\":{},\"entries\":{},\"tool_calls\":{}}}",
                                        json_string_array(artifact_references), json_string_array(context_references),
                                        json_string_array(entry_references), json_string_array(tool_call_references)));
}

auto ensure_workflow_agent_run_definition(workflow_repository& workflows, timestamp created_at) -> std::expected<void, error> {
  const std::array expected_definitions{
      workflow_definition{
          .id_                    = std::string(workflow_agent_run_v1_definition_id),
          .name_                  = std::string(workflow_agent_run_name),
          .version_               = workflow_agent_run_v1_version,
          .source_                = std::string(workflow_agent_run_source),
          .source_sha256_         = std::string(workflow_agent_run_source_sha256),
          .lua_version_           = "5.5",
          .engine_version_        = "lua-5.5-v1",
          .capabilities_json_     = std::string(workflow_agent_run_capabilities),
          .default_policy_json_   = std::string(workflow_agent_run_v1_default_policy),
          .origin_                = workflow_origin::builtin,
          .created_by_session_id_ = std::nullopt,
          .created_at_            = created_at,
      },
      workflow_definition{
          .id_                    = std::string(workflow_agent_run_definition_id),
          .name_                  = std::string(workflow_agent_run_name),
          .version_               = workflow_agent_run_version,
          .source_                = std::string(workflow_agent_run_source),
          .source_sha256_         = std::string(workflow_agent_run_source_sha256),
          .lua_version_           = "5.5",
          .engine_version_        = "lua-5.5-v1",
          .capabilities_json_     = std::string(workflow_agent_run_capabilities),
          .default_policy_json_   = std::string(workflow_agent_run_default_policy),
          .origin_                = workflow_origin::builtin,
          .created_by_session_id_ = std::nullopt,
          .created_at_            = created_at,
      },
  };
  for (const auto& expected : expected_definitions) {
    auto existing = workflows.definition(expected.id_);
    if (!existing)
      return std::unexpected(std::move(existing.error()));
    if (!*existing) {
      if (auto inserted = workflows.insert_definition(expected); !inserted)
        return inserted;
      continue;
    }
    const auto& frozen = **existing;
    if (frozen.id_ != expected.id_ || frozen.name_ != expected.name_ || frozen.version_ != expected.version_ ||
        frozen.source_ != expected.source_ || frozen.source_sha256_ != expected.source_sha256_ ||
        frozen.lua_version_ != expected.lua_version_ || frozen.engine_version_ != expected.engine_version_ ||
        frozen.capabilities_json_ != expected.capabilities_json_ ||
        frozen.default_policy_json_ != expected.default_policy_json_ || frozen.origin_ != expected.origin_ ||
        frozen.created_by_session_id_)
      return std::unexpected(error(
          error_code::conflict,
          std::format("builtin workflow agent.run version {} does not match its frozen definition contract", expected.version_)));
  }
  return {};
}

namespace {

auto artifact_kind_text(artifact_kind kind) -> std::string_view {
  switch (kind) {
  case artifact_kind::text:
    return "text";
  case artifact_kind::binary:
    return "binary";
  case artifact_kind::structured:
    return "structured";
  }
  std::unreachable();
}

auto artifact_kind_from_text(std::string_view value) -> std::expected<artifact_kind, error> {
  if (value == "text")
    return artifact_kind::text;
  if (value == "binary")
    return artifact_kind::binary;
  if (value == "structured")
    return artifact_kind::structured;
  return std::unexpected(error(error_code::sqlite, "artifact kind is not a known value"));
}

auto artifact_upload_status_from_text(std::string_view value) -> std::expected<artifact_upload_status, error> {
  if (value == "staging")
    return artifact_upload_status::staging;
  if (value == "committing")
    return artifact_upload_status::committing;
  if (value == "committed")
    return artifact_upload_status::committed;
  if (value == "aborted")
    return artifact_upload_status::aborted;
  if (value == "expired")
    return artifact_upload_status::expired;
  if (value == "failed")
    return artifact_upload_status::failed;
  return std::unexpected(error(error_code::sqlite, "artifact upload status is not a known value"));
}

constexpr std::string_view artifact_upload_columns =
    "uploads.id, uploads.principal, uploads.console_session_id, uploads.run_id, uploads.workspace_id, uploads.kind, "
    "uploads.media_type, uploads.declared_size, uploads.declared_sha256, uploads.temp_object_key, uploads.status, "
    "uploads.generation, uploads.committed_offset, uploads.chunk_size, uploads.artifact_id, uploads.created_at, "
    "uploads.updated_at, uploads.expires_at, uploads.commit_object_key";

auto read_artifact_upload_row(sqlite3_stmt* row) -> std::expected<artifact_upload, error> {
  auto id                 = required_text(row, 0, "artifact_uploads.id");
  auto principal          = required_text(row, 1, "artifact_uploads.principal");
  auto console_session_id = required_text(row, 2, "artifact_uploads.console_session_id");
  auto run_id             = required_text(row, 3, "artifact_uploads.run_id");
  auto media_type         = required_text(row, 6, "artifact_uploads.media_type");
  auto declared_sha256    = required_text(row, 8, "artifact_uploads.declared_sha256");
  auto temp_object_key    = required_text(row, 9, "artifact_uploads.temp_object_key");
  auto status_text        = required_text(row, 10, "artifact_uploads.status");
  auto kind_text          = required_text(row, 5, "artifact_uploads.kind");
  if (!id || !principal || !console_session_id || !run_id || !media_type || !declared_sha256 || !temp_object_key ||
      !status_text || !kind_text)
    return std::unexpected(error(error_code::sqlite, "artifact upload row is malformed"));
  auto kind = artifact_kind_from_text(*kind_text);
  if (!kind)
    return std::unexpected(std::move(kind.error()));
  auto status = artifact_upload_status_from_text(*status_text);
  if (!status)
    return std::unexpected(std::move(status.error()));
  return artifact_upload{
      .id_                 = std::move(*id),
      .principal_          = std::move(*principal),
      .console_session_id_ = std::move(*console_session_id),
      .run_id_             = std::move(*run_id),
      .workspace_id_       = optional_text(row, 4),
      .kind_               = *kind,
      .media_type_         = std::move(*media_type),
      .declared_size_      = static_cast<std::uint64_t>(sqlite3_column_int64(row, 7)),
      .declared_sha256_    = std::move(*declared_sha256),
      .temp_object_key_    = std::move(*temp_object_key),
      .status_             = *status,
      .generation_         = static_cast<std::uint64_t>(sqlite3_column_int64(row, 11)),
      .committed_offset_   = static_cast<std::uint64_t>(sqlite3_column_int64(row, 12)),
      .chunk_size_         = static_cast<std::uint32_t>(sqlite3_column_int64(row, 13)),
      .artifact_id_        = optional_text(row, 14),
      .commit_object_key_  = optional_text(row, 18),
      .created_at_         = from_milliseconds(sqlite3_column_int64(row, 15)),
      .updated_at_         = from_milliseconds(sqlite3_column_int64(row, 16)),
      .expires_at_         = from_milliseconds(sqlite3_column_int64(row, 17)),
  };
}

auto read_artifact_upload_by_id(sqlite3* connection, std::string_view id)
    -> std::expected<std::optional<artifact_upload>, error> {
  statement query;
  if (auto prepared = query.prepare(
          connection, std::format("SELECT {} FROM artifact_uploads AS uploads WHERE uploads.id = ?1", artifact_upload_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, id, "bind artifact upload id"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<artifact_upload>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "read artifact upload"));
  auto record = read_artifact_upload_row(query.get());
  if (!record)
    return std::unexpected(std::move(record.error()));
  return std::optional<artifact_upload>{std::move(*record)};
}

constexpr std::string_view artifact_columns =
    "artifacts.id, artifacts.run_id, artifacts.workspace_id, artifacts.kind, artifacts.media_type, artifacts.byte_size, "
    "artifacts.content_sha256, artifacts.chunk_size, artifacts.storage_uri, artifacts.storage_class, artifacts.inline_content, "
    "artifacts.retention_expires_at, artifacts.audit_hold, artifacts.created_at";

auto read_artifact_record_row(sqlite3_stmt* row) -> std::expected<artifact_record, error> {
  auto id             = required_text(row, 0, "artifacts.id");
  auto run_id         = required_text(row, 1, "artifacts.run_id");
  auto kind_text      = required_text(row, 3, "artifacts.kind");
  auto media_type     = required_text(row, 4, "artifacts.media_type");
  auto content_sha256 = required_text(row, 6, "artifacts.content_sha256");
  auto storage_uri    = required_text(row, 8, "artifacts.storage_uri");
  auto storage_class  = required_text(row, 9, "artifacts.storage_class");
  if (!id || !run_id || !kind_text || !media_type || !content_sha256 || !storage_uri || !storage_class)
    return std::unexpected(error(error_code::sqlite, "artifact row is malformed"));
  auto kind = artifact_kind_from_text(*kind_text);
  if (!kind)
    return std::unexpected(std::move(kind.error()));
  return artifact_record{
      .id_                   = std::move(*id),
      .run_id_               = std::move(*run_id),
      .workspace_id_         = optional_text(row, 2),
      .kind_                 = *kind,
      .media_type_           = std::move(*media_type),
      .byte_size_            = static_cast<std::uint64_t>(sqlite3_column_int64(row, 5)),
      .content_sha256_       = std::move(*content_sha256),
      .chunk_size_           = static_cast<std::uint32_t>(sqlite3_column_int64(row, 7)),
      .storage_uri_          = std::move(*storage_uri),
      .storage_class_        = std::move(*storage_class),
      .inline_content_       = optional_text(row, 10),
      .retention_expires_at_ = sqlite3_column_type(row, 11) == SQLITE_NULL
                                   ? std::optional<timestamp>{}
                                   : std::optional<timestamp>{from_milliseconds(sqlite3_column_int64(row, 11))},
      .audit_hold_           = sqlite3_column_int64(row, 12) != 0,
      .created_at_           = from_milliseconds(sqlite3_column_int64(row, 13)),
  };
}

} // namespace

artifact_repository::artifact_repository(database& target) noexcept : _database(std::addressof(target)) {
}

auto artifact_repository::begin_upload(const new_artifact_upload& request, const rpc_request_identity& identity)
    -> std::expected<artifact_upload_admission, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot begin an artifact upload in a closed database"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin artifact upload admission"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto admitted = admit_ledger(connection, identity, request.created_at_, true, true);
  if (!admitted)
    return std::unexpected(std::move(admitted.error()));
  if (admitted->replay_failure)
    return std::unexpected(std::move(*admitted->replay_failure));
  if (admitted->replay_ref) {
    auto replayed = read_artifact_upload_by_id(connection, *admitted->replay_ref);
    if (!replayed)
      return std::unexpected(std::move(replayed.error()));
    if (!*replayed)
      return std::unexpected(error(error_code::sqlite, "durable RPC response references a missing artifact upload"));
    auto result = std::move(**replayed);
    if (auto committed = transaction.commit("commit artifact upload replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return artifact_upload_admission{.upload_ = std::move(result), .replayed_ = true};
  }
  auto declared_size = sqlite_integer(request.declared_size_, "artifact upload declared size");
  if (!declared_size)
    return std::unexpected(std::move(declared_size.error()));
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO artifact_uploads
  (id, principal, begin_rpc_request_id, console_session_id, run_id, workspace_id, kind, media_type, declared_size,
   declared_sha256, temp_object_key, status, generation, committed_offset, chunk_size, artifact_id, created_at, updated_at,
   expires_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, 'staging', 1, 0, ?12, NULL, ?13, ?13, ?14)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array texts{
      std::tuple{1, std::string_view(request.id_), std::string_view("bind artifact upload id")},
      std::tuple{2, std::string_view(request.principal_), std::string_view("bind artifact upload principal")},
      std::tuple{4, std::string_view(request.console_session_id_), std::string_view("bind artifact upload console")},
      std::tuple{5, std::string_view(request.run_id_), std::string_view("bind artifact upload run")},
      std::tuple{7, artifact_kind_text(request.kind_), std::string_view("bind artifact upload kind")},
      std::tuple{8, std::string_view(request.media_type_), std::string_view("bind artifact upload media type")},
      std::tuple{10, std::string_view(request.declared_sha256_), std::string_view("bind artifact upload digest")},
      std::tuple{11, std::string_view(request.temp_object_key_), std::string_view("bind artifact upload temp key")},
  };
  for (const auto& [index, value, context] : texts)
    if (auto bound = bind_text(connection, insert.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, insert.get(), 6, request.workspace_id_, "bind artifact upload workspace");
      !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert.get(), 3, admitted->row_id) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 9, *declared_size) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 12, static_cast<std::int64_t>(request.chunk_size_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 13, to_milliseconds(request.created_at_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 14, to_milliseconds(request.expires_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert artifact upload staging record"));
  if (auto completed =
          complete_ledger(connection, admitted->row_id, "centurion.v1.ArtifactUpload", request.id_, request.created_at_);
      !completed)
    return std::unexpected(std::move(completed.error()));
  auto stored = read_artifact_upload_by_id(connection, request.id_);
  if (!stored || !*stored)
    return std::unexpected(stored ? error(error_code::sqlite, "artifact upload disappeared after admission")
                                  : std::move(stored.error()));
  auto result = std::move(**stored);
  if (auto committed = transaction.commit("commit artifact upload admission"); !committed)
    return std::unexpected(std::move(committed.error()));
  return artifact_upload_admission{.upload_ = std::move(result), .replayed_ = false};
}

auto artifact_repository::linked_upload(std::string_view principal, std::string_view console_session_id,
                                        std::string_view upload_id) const
    -> std::expected<std::optional<artifact_upload>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot query an artifact upload from a closed database"));
  auto*     connection = _database->_impl->connection;
  statement query;
  // Non-leaking authorization: the upload is visible only when its run is linked
  // through `console_run_links` to the exact console the caller owns and named.
  if (auto prepared = query.prepare(connection, std::format(R"sql(
SELECT {}
FROM artifact_uploads AS uploads
JOIN console_run_links AS links ON links.run_id = uploads.run_id
JOIN console_sessions AS sessions ON sessions.id = links.console_session_id
WHERE sessions.owner_principal = ?1 AND sessions.id = ?2 AND uploads.id = ?3
LIMIT 1
)sql",
                                                            artifact_upload_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, principal, "bind artifact upload principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, console_session_id, "bind artifact upload console"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 3, upload_id, "bind artifact upload id"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<artifact_upload>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "query authorized artifact upload"));
  auto record = read_artifact_upload_row(query.get());
  if (!record)
    return std::unexpected(std::move(record.error()));
  return std::optional<artifact_upload>{std::move(*record)};
}

auto artifact_repository::advance_offset(std::string_view upload_id, std::uint64_t expected_generation, std::uint64_t new_offset,
                                         timestamp updated_at) -> std::expected<artifact_upload, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot advance an artifact upload in a closed database"));
  auto generation = sqlite_integer(expected_generation, "artifact upload generation");
  if (!generation)
    return std::unexpected(std::move(generation.error()));
  auto offset = sqlite_integer(new_offset, "artifact upload committed offset");
  if (!offset)
    return std::unexpected(std::move(offset.error()));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin artifact upload flush"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE artifact_uploads
SET committed_offset = ?1, updated_at = ?2
WHERE id = ?3 AND generation = ?4 AND status = 'staging' AND ?1 > committed_offset AND ?1 <= declared_size
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(update.get(), 1, *offset) != SQLITE_OK ||
      sqlite3_bind_int64(update.get(), 2, to_milliseconds(updated_at)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind artifact upload offset"));
  if (auto bound = bind_text(connection, update.get(), 3, upload_id, "bind artifact upload id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 4, *generation) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "advance artifact upload offset"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "artifact upload offset or generation fence did not hold"));
  auto stored = read_artifact_upload_by_id(connection, upload_id);
  if (!stored || !*stored)
    return std::unexpected(stored ? error(error_code::sqlite, "artifact upload disappeared after flush")
                                  : std::move(stored.error()));
  auto result = std::move(**stored);
  if (auto committed = transaction.commit("commit artifact upload flush"); !committed)
    return std::unexpected(std::move(committed.error()));
  return result;
}

auto artifact_repository::begin_committing(std::string_view upload_id, std::uint64_t expected_generation,
                                           std::string_view commit_object_key, timestamp updated_at)
    -> std::expected<artifact_upload, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot commit an artifact upload in a closed database"));
  auto generation = sqlite_integer(expected_generation, "artifact upload generation");
  if (!generation)
    return std::unexpected(std::move(generation.error()));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin artifact upload committing"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement update;
  // Durably record the pre-allocated rename target with the state transition so a
  // crash between the out-of-transaction rename and the publication transaction
  // still leaves a deterministic pointer for startup reconciliation (ADR-0032).
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE artifact_uploads
SET status = 'committing', commit_object_key = ?4, updated_at = ?1
WHERE id = ?2 AND generation = ?3 AND status = 'staging' AND committed_offset = declared_size
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(update.get(), 1, to_milliseconds(updated_at)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind committing update time"));
  if (auto bound = bind_text(connection, update.get(), 2, upload_id, "bind artifact upload id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, update.get(), 4, commit_object_key, "bind artifact commit object key"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 3, *generation) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "fence artifact upload for committing"));
  if (sqlite3_changes(connection) != 1) {
    // Classify the fence failure without leaking beyond the caller.
    auto current = read_artifact_upload_by_id(connection, upload_id);
    if (!current)
      return std::unexpected(std::move(current.error()));
    if (!*current)
      return std::unexpected(error(error_code::not_found, "artifact upload does not exist"));
    if ((**current).status_ == artifact_upload_status::committing || (**current).status_ == artifact_upload_status::committed)
      return std::unexpected(error(error_code::conflict, "artifact upload is already being published"));
    if ((**current).committed_offset_ != (**current).declared_size_)
      return std::unexpected(error(error_code::invalid_state, "artifact upload is not fully staged"));
    return std::unexpected(error(error_code::invalid_state, "artifact upload generation is stale"));
  }
  auto stored = read_artifact_upload_by_id(connection, upload_id);
  if (!stored || !*stored)
    return std::unexpected(stored ? error(error_code::sqlite, "artifact upload disappeared while committing")
                                  : std::move(stored.error()));
  auto result = std::move(**stored);
  if (auto committed = transaction.commit("commit artifact upload committing"); !committed)
    return std::unexpected(std::move(committed.error()));
  return result;
}

auto artifact_repository::publish(std::string_view upload_id, std::uint64_t expected_generation,
                                  const new_published_artifact& artifact, timestamp published_at)
    -> std::expected<artifact_upload_admission, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot publish an artifact in a closed database"));
  auto generation = sqlite_integer(expected_generation, "artifact upload generation");
  if (!generation)
    return std::unexpected(std::move(generation.error()));
  auto byte_size = sqlite_integer(artifact.byte_size_, "artifact byte size");
  if (!byte_size)
    return std::unexpected(std::move(byte_size.error()));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin artifact publication"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO artifacts
  (id, run_id, session_id, workspace_id, kind, title, storage_uri, git_sha, content_sha256, byte_size, media_type,
   storage_class, chunk_size, inline_content, metadata_json, retention_expires_at, audit_hold, created_at)
VALUES (?1, ?2, NULL, ?3, ?4, ?5, ?6, NULL, ?7, ?8, ?9, 'managed_file', ?10, NULL, '{}', NULL, 0, ?11)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array texts{
      std::tuple{1, std::string_view(artifact.id_), std::string_view("bind artifact id")},
      std::tuple{2, std::string_view(artifact.run_id_), std::string_view("bind artifact run")},
      std::tuple{4, artifact_kind_text(artifact.kind_), std::string_view("bind artifact kind")},
      std::tuple{5, std::string_view(artifact.title_), std::string_view("bind artifact title")},
      std::tuple{6, std::string_view(artifact.storage_uri_), std::string_view("bind artifact storage uri")},
      std::tuple{7, std::string_view(artifact.content_sha256_), std::string_view("bind artifact digest")},
      std::tuple{9, std::string_view(artifact.media_type_), std::string_view("bind artifact media type")},
  };
  for (const auto& [index, value, context] : texts)
    if (auto bound = bind_text(connection, insert.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, insert.get(), 3, artifact.workspace_id_, "bind artifact workspace"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(insert.get(), 8, *byte_size) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 10, static_cast<std::int64_t>(artifact.chunk_size_)) != SQLITE_OK ||
      sqlite3_bind_int64(insert.get(), 11, to_milliseconds(artifact.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert published artifact"));
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE artifact_uploads
SET status = 'committed', artifact_id = ?1, updated_at = ?2
WHERE id = ?3 AND generation = ?4 AND status = 'committing'
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, update.get(), 1, artifact.id_, "bind published artifact id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 2, to_milliseconds(published_at)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind artifact publication time"));
  if (auto bound = bind_text(connection, update.get(), 3, upload_id, "bind artifact upload id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 4, *generation) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "mark artifact upload committed"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "artifact upload was not in the fenced committing state"));
  auto stored = read_artifact_upload_by_id(connection, upload_id);
  if (!stored || !*stored)
    return std::unexpected(stored ? error(error_code::sqlite, "artifact upload disappeared after publication")
                                  : std::move(stored.error()));
  auto result = std::move(**stored);
  if (auto committed = transaction.commit("commit artifact publication"); !committed)
    return std::unexpected(std::move(committed.error()));
  return artifact_upload_admission{.upload_ = std::move(result), .replayed_ = false};
}

auto artifact_repository::abort_upload(std::string_view upload_id, std::uint64_t expected_generation, timestamp updated_at)
    -> std::expected<artifact_upload_admission, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot abort an artifact upload in a closed database"));
  auto generation = sqlite_integer(expected_generation, "artifact upload generation");
  if (!generation)
    return std::unexpected(std::move(generation.error()));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin artifact upload abort"); !begun)
    return std::unexpected(std::move(begun.error()));
  auto current = read_artifact_upload_by_id(connection, upload_id);
  if (!current)
    return std::unexpected(std::move(current.error()));
  if (!*current)
    return std::unexpected(error(error_code::not_found, "artifact upload does not exist"));
  if ((**current).status_ == artifact_upload_status::aborted) {
    auto result = std::move(**current);
    if (auto committed = transaction.commit("commit artifact upload abort replay"); !committed)
      return std::unexpected(std::move(committed.error()));
    return artifact_upload_admission{.upload_ = std::move(result), .replayed_ = true};
  }
  if ((**current).status_ == artifact_upload_status::committed)
    return std::unexpected(error(error_code::invalid_state, "a published artifact upload cannot be aborted"));
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE artifact_uploads
SET status = 'aborted', updated_at = ?1
WHERE id = ?2 AND generation = ?3 AND status IN ('staging', 'committing')
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(update.get(), 1, to_milliseconds(updated_at)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind artifact upload abort time"));
  if (auto bound = bind_text(connection, update.get(), 2, upload_id, "bind artifact upload id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 3, *generation) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "abort artifact upload"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "artifact upload abort generation fence did not hold"));
  auto stored = read_artifact_upload_by_id(connection, upload_id);
  if (!stored || !*stored)
    return std::unexpected(stored ? error(error_code::sqlite, "artifact upload disappeared after abort")
                                  : std::move(stored.error()));
  auto result = std::move(**stored);
  if (auto committed = transaction.commit("commit artifact upload abort"); !committed)
    return std::unexpected(std::move(committed.error()));
  return artifact_upload_admission{.upload_ = std::move(result), .replayed_ = false};
}

auto artifact_repository::pending_uploads() const -> std::expected<std::vector<artifact_upload>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot enumerate artifact uploads in a closed database"));
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared =
          query.prepare(connection, std::format("SELECT {} FROM artifact_uploads AS uploads WHERE uploads.status IN ('staging', "
                                                "'committing') ORDER BY uploads.id ASC",
                                                artifact_upload_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  std::vector<artifact_upload> records;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      break;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "enumerate non-terminal artifact uploads"));
    auto record = read_artifact_upload_row(query.get());
    if (!record)
      return std::unexpected(std::move(record.error()));
    records.push_back(std::move(*record));
  }
  return records;
}

auto artifact_repository::fail_upload(std::string_view upload_id, std::uint64_t expected_generation, timestamp updated_at)
    -> std::expected<artifact_upload, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot fail an artifact upload in a closed database"));
  auto generation = sqlite_integer(expected_generation, "artifact upload generation");
  if (!generation)
    return std::unexpected(std::move(generation.error()));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin artifact upload fail"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement update;
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE artifact_uploads
SET status = 'failed', updated_at = ?1
WHERE id = ?2 AND generation = ?3 AND status IN ('staging', 'committing')
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(update.get(), 1, to_milliseconds(updated_at)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind artifact upload fail time"));
  if (auto bound = bind_text(connection, update.get(), 2, upload_id, "bind artifact upload id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 3, *generation) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "fail artifact upload"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "artifact upload fail generation fence did not hold"));
  auto stored = read_artifact_upload_by_id(connection, upload_id);
  if (!stored || !*stored)
    return std::unexpected(stored ? error(error_code::sqlite, "artifact upload disappeared after fail")
                                  : std::move(stored.error()));
  auto result = std::move(**stored);
  if (auto committed = transaction.commit("commit artifact upload fail"); !committed)
    return std::unexpected(std::move(committed.error()));
  return result;
}

auto artifact_repository::expire_staging(std::string_view upload_id, std::uint64_t expected_generation, timestamp now)
    -> std::expected<artifact_upload, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot expire an artifact upload in a closed database"));
  auto generation = sqlite_integer(expected_generation, "artifact upload generation");
  if (!generation)
    return std::unexpected(std::move(generation.error()));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin artifact upload expiry"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement update;
  // The conditional fence: only a still-`staging` row at the observed generation
  // whose bounded TTL has elapsed expires. A commit that raced ahead to
  // `committing` no longer matches `status = 'staging'`, so exactly one of the two
  // writers wins and the loser observes zero changed rows (ADR-0032).
  if (auto prepared = update.prepare(connection, R"sql(
UPDATE artifact_uploads
SET status = 'expired', updated_at = ?1
WHERE id = ?2 AND generation = ?3 AND status = 'staging' AND expires_at <= ?1
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (sqlite3_bind_int64(update.get(), 1, to_milliseconds(now)) != SQLITE_OK)
    return std::unexpected(sqlite_error(connection, "bind artifact upload expiry time"));
  if (auto bound = bind_text(connection, update.get(), 2, upload_id, "bind artifact upload id"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (sqlite3_bind_int64(update.get(), 3, *generation) != SQLITE_OK || sqlite3_step(update.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "expire artifact upload"));
  if (sqlite3_changes(connection) != 1)
    return std::unexpected(error(error_code::conflict, "artifact upload expiry fence or TTL predicate did not hold"));
  auto stored = read_artifact_upload_by_id(connection, upload_id);
  if (!stored || !*stored)
    return std::unexpected(stored ? error(error_code::sqlite, "artifact upload disappeared after expiry")
                                  : std::move(stored.error()));
  auto result = std::move(**stored);
  if (auto committed = transaction.commit("commit artifact upload expiry"); !committed)
    return std::unexpected(std::move(committed.error()));
  return result;
}

auto artifact_repository::linked_artifact(std::string_view principal, std::string_view console_session_id,
                                          std::string_view artifact_id) const
    -> std::expected<std::optional<artifact_record>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot query an artifact from a closed database"));
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(connection, std::format(R"sql(
SELECT {}
FROM artifacts
JOIN console_run_links AS links ON links.run_id = artifacts.run_id
JOIN console_sessions AS sessions ON sessions.id = links.console_session_id
WHERE sessions.owner_principal = ?1 AND sessions.id = ?2 AND artifacts.id = ?3
LIMIT 1
)sql",
                                                            artifact_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, principal, "bind artifact principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, console_session_id, "bind artifact console"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 3, artifact_id, "bind artifact id"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto step = sqlite3_step(query.get());
  if (step == SQLITE_DONE)
    return std::optional<artifact_record>{};
  if (step != SQLITE_ROW)
    return std::unexpected(sqlite_error(connection, "query authorized artifact"));
  auto record = read_artifact_record_row(query.get());
  if (!record)
    return std::unexpected(std::move(record.error()));
  return std::optional<artifact_record>{std::move(*record)};
}

auto artifact_repository::linked_artifacts_page(std::string_view principal, std::string_view console_session_id,
                                                std::optional<std::string_view> run_filter,
                                                std::optional<std::string_view> workspace_filter,
                                                std::span<const artifact_kind> kinds, std::optional<std::string_view> after_id,
                                                std::size_t limit) const -> std::expected<std::vector<artifact_record>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot query artifacts from a closed database"));
  if (limit == 0U || limit > 101U)
    return std::unexpected(error(error_code::invalid_data, "artifact page limit is out of range"));
  auto*       connection = _database->_impl->connection;
  std::string sql        = std::format(R"sql(
SELECT DISTINCT {}
FROM artifacts
JOIN console_run_links AS links ON links.run_id = artifacts.run_id
JOIN console_sessions AS sessions ON sessions.id = links.console_session_id
WHERE sessions.owner_principal = ?1 AND sessions.id = ?2
)sql",
                                       artifact_columns);
  int         next_index = 3;
  int         run_index{};
  int         workspace_index{};
  int         after_index{};
  if (run_filter) {
    run_index = next_index++;
    sql += std::format(" AND artifacts.run_id = ?{}", run_index);
  }
  if (workspace_filter) {
    workspace_index = next_index++;
    sql += std::format(" AND artifacts.workspace_id = ?{}", workspace_index);
  }
  if (!kinds.empty()) {
    sql += " AND artifacts.kind IN (";
    for (std::size_t index = 0; index < kinds.size(); ++index)
      sql += std::format("{}'{}'", index == 0U ? "" : ", ", artifact_kind_text(kinds[index]));
    sql += ")";
  }
  if (after_id) {
    after_index = next_index++;
    sql += std::format(" AND artifacts.id > ?{}", after_index);
  }
  sql += std::format(" ORDER BY artifacts.id ASC LIMIT {}", limit);
  statement query;
  if (auto prepared = query.prepare(connection, sql); !prepared)
    return std::unexpected(std::move(prepared.error()));
  if (auto bound = bind_text(connection, query.get(), 1, principal, "bind artifacts principal"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_text(connection, query.get(), 2, console_session_id, "bind artifacts console"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (run_filter)
    if (auto bound = bind_text(connection, query.get(), run_index, *run_filter, "bind artifacts run filter"); !bound)
      return std::unexpected(std::move(bound.error()));
  if (workspace_filter)
    if (auto bound = bind_text(connection, query.get(), workspace_index, *workspace_filter, "bind artifacts workspace filter");
        !bound)
      return std::unexpected(std::move(bound.error()));
  if (after_id)
    if (auto bound = bind_text(connection, query.get(), after_index, *after_id, "bind artifacts cursor"); !bound)
      return std::unexpected(std::move(bound.error()));
  std::vector<artifact_record> records;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      break;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "list authorized artifacts"));
    auto record = read_artifact_record_row(query.get());
    if (!record)
      return std::unexpected(std::move(record.error()));
    records.push_back(std::move(*record));
  }
  return records;
}

namespace {

auto rpc_audit_transport_text(rpc_audit_transport value) -> std::string_view {
  switch (value) {
  case rpc_audit_transport::embedded:
    return "embedded";
  case rpc_audit_transport::loopback:
    return "loopback";
  case rpc_audit_transport::grpc_in_process:
    return "grpc_in_process";
  case rpc_audit_transport::unix:
    return "unix";
  case rpc_audit_transport::tls:
    return "tls";
  }
  return "embedded";
}

auto rpc_audit_authorization_text(rpc_audit_authorization value) -> std::string_view {
  return value == rpc_audit_authorization::allowed ? "allowed" : "denied";
}

auto rpc_audit_deadline_text(rpc_audit_deadline_class value) -> std::string_view {
  switch (value) {
  case rpc_audit_deadline_class::none:
    return "none";
  case rpc_audit_deadline_class::client:
    return "client";
  case rpc_audit_deadline_class::server:
    return "server";
  }
  return "none";
}

auto rpc_audit_cancellation_text(rpc_audit_cancellation_class value) -> std::string_view {
  switch (value) {
  case rpc_audit_cancellation_class::none:
    return "none";
  case rpc_audit_cancellation_class::pre_commit:
    return "pre_commit";
  case rpc_audit_cancellation_class::post_commit:
    return "post_commit";
  }
  return "none";
}

auto rpc_audit_stream_termination_text(rpc_audit_stream_termination value) -> std::string_view {
  switch (value) {
  case rpc_audit_stream_termination::completed:
    return "completed";
  case rpc_audit_stream_termination::cancelled:
    return "cancelled";
  case rpc_audit_stream_termination::deadline_exceeded:
    return "deadline_exceeded";
  case rpc_audit_stream_termination::resource_exhausted:
    return "resource_exhausted";
  case rpc_audit_stream_termination::transport_closed:
    return "transport_closed";
  }
  return "completed";
}

auto parse_rpc_audit_transport(std::string_view value) -> std::expected<rpc_audit_transport, error> {
  if (value == "embedded")
    return rpc_audit_transport::embedded;
  if (value == "loopback")
    return rpc_audit_transport::loopback;
  if (value == "grpc_in_process")
    return rpc_audit_transport::grpc_in_process;
  if (value == "unix")
    return rpc_audit_transport::unix;
  if (value == "tls")
    return rpc_audit_transport::tls;
  return std::unexpected(error(error_code::invalid_data, "audit entry has an unknown transport"));
}

auto parse_rpc_audit_deadline(std::string_view value) -> std::expected<rpc_audit_deadline_class, error> {
  if (value == "none")
    return rpc_audit_deadline_class::none;
  if (value == "client")
    return rpc_audit_deadline_class::client;
  if (value == "server")
    return rpc_audit_deadline_class::server;
  return std::unexpected(error(error_code::invalid_data, "audit entry has an unknown deadline class"));
}

auto parse_rpc_audit_cancellation(std::string_view value) -> std::expected<rpc_audit_cancellation_class, error> {
  if (value == "none")
    return rpc_audit_cancellation_class::none;
  if (value == "pre_commit")
    return rpc_audit_cancellation_class::pre_commit;
  if (value == "post_commit")
    return rpc_audit_cancellation_class::post_commit;
  return std::unexpected(error(error_code::invalid_data, "audit entry has an unknown cancellation class"));
}

auto parse_rpc_audit_stream_termination(std::string_view value) -> std::expected<rpc_audit_stream_termination, error> {
  if (value == "completed")
    return rpc_audit_stream_termination::completed;
  if (value == "cancelled")
    return rpc_audit_stream_termination::cancelled;
  if (value == "deadline_exceeded")
    return rpc_audit_stream_termination::deadline_exceeded;
  if (value == "resource_exhausted")
    return rpc_audit_stream_termination::resource_exhausted;
  if (value == "transport_closed")
    return rpc_audit_stream_termination::transport_closed;
  return std::unexpected(error(error_code::invalid_data, "audit entry has an unknown stream termination"));
}

auto read_optional_column_text(sqlite3_stmt* row, int index) -> std::optional<std::string> {
  if (sqlite3_column_type(row, index) == SQLITE_NULL)
    return std::nullopt;
  const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(row, index));
  return text == nullptr ? std::optional<std::string>{} : std::optional<std::string>{std::string(text)};
}

auto read_column_text(sqlite3_stmt* row, int index) -> std::string {
  const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(row, index));
  return text == nullptr ? std::string{} : std::string(text);
}

constexpr std::string_view rpc_audit_columns =
    "id, rpc_request_id, principal, transport, service, method, target_kind, target_id, authorization, peer_json, "
    "status_code, deadline_class, cancellation_class, stream_termination, created_at";

auto read_rpc_audit_row(sqlite3_stmt* row) -> std::expected<rpc_audit_entry, error> {
  rpc_audit_entry entry;
  entry.id_ = read_column_text(row, 0);
  if (sqlite3_column_type(row, 1) != SQLITE_NULL)
    entry.rpc_request_id_ = sqlite3_column_int64(row, 1);
  entry.principal_ = read_column_text(row, 2);
  auto transport   = parse_rpc_audit_transport(read_column_text(row, 3));
  if (!transport)
    return std::unexpected(std::move(transport.error()));
  entry.transport_         = *transport;
  entry.service_           = read_column_text(row, 4);
  entry.method_            = read_column_text(row, 5);
  entry.target_kind_       = read_optional_column_text(row, 6);
  entry.target_id_         = read_optional_column_text(row, 7);
  const auto authorization = read_column_text(row, 8);
  if (authorization == "allowed")
    entry.authorization_ = rpc_audit_authorization::allowed;
  else if (authorization == "denied")
    entry.authorization_ = rpc_audit_authorization::denied;
  else
    return std::unexpected(error(error_code::invalid_data, "audit entry has an unknown authorization outcome"));
  entry.peer_json_   = read_column_text(row, 9);
  entry.status_code_ = read_column_text(row, 10);
  if (auto text = read_optional_column_text(row, 11)) {
    auto parsed = parse_rpc_audit_deadline(*text);
    if (!parsed)
      return std::unexpected(std::move(parsed.error()));
    entry.deadline_class_ = *parsed;
  }
  if (auto text = read_optional_column_text(row, 12)) {
    auto parsed = parse_rpc_audit_cancellation(*text);
    if (!parsed)
      return std::unexpected(std::move(parsed.error()));
    entry.cancellation_class_ = *parsed;
  }
  if (auto text = read_optional_column_text(row, 13)) {
    auto parsed = parse_rpc_audit_stream_termination(*text);
    if (!parsed)
      return std::unexpected(std::move(parsed.error()));
    entry.stream_termination_ = *parsed;
  }
  entry.created_at_ = timestamp{std::chrono::milliseconds{sqlite3_column_int64(row, 14)}};
  return entry;
}

} // namespace

rpc_audit_repository::rpc_audit_repository(database& target) noexcept : _database(std::addressof(target)) {
}

auto rpc_audit_repository::record(const rpc_audit_entry& entry) -> std::expected<void, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot record an RPC audit entry in a closed database"));
  auto*              connection = _database->_impl->connection;
  writer_transaction transaction(connection);
  if (auto begun = transaction.begin("begin RPC audit record"); !begun)
    return std::unexpected(std::move(begun.error()));
  statement insert;
  if (auto prepared = insert.prepare(connection, R"sql(
INSERT INTO rpc_audit_entries
  (id, rpc_request_id, principal, transport, service, method, target_kind, target_id, authorization, peer_json,
   status_code, deadline_class, cancellation_class, stream_termination, created_at)
VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15)
)sql");
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  const std::array texts{
      std::tuple{1, std::string_view(entry.id_), std::string_view("bind audit entry id")},
      std::tuple{3, std::string_view(entry.principal_), std::string_view("bind audit entry principal")},
      std::tuple{4, rpc_audit_transport_text(entry.transport_), std::string_view("bind audit entry transport")},
      std::tuple{5, std::string_view(entry.service_), std::string_view("bind audit entry service")},
      std::tuple{6, std::string_view(entry.method_), std::string_view("bind audit entry method")},
      std::tuple{9, rpc_audit_authorization_text(entry.authorization_), std::string_view("bind audit entry authorization")},
      std::tuple{10, std::string_view(entry.peer_json_), std::string_view("bind audit entry peer")},
      std::tuple{11, std::string_view(entry.status_code_), std::string_view("bind audit entry status")},
  };
  for (const auto& [index, value, context] : texts)
    if (auto bound = bind_text(connection, insert.get(), index, value, context); !bound)
      return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, insert.get(), 7, entry.target_kind_, "bind audit entry target kind"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (auto bound = bind_optional_text(connection, insert.get(), 8, entry.target_id_, "bind audit entry target id"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto deadline = entry.deadline_class_.transform([](auto value) { return std::string(rpc_audit_deadline_text(value)); });
  if (auto bound = bind_optional_text(connection, insert.get(), 12, deadline, "bind audit entry deadline class"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto cancellation =
      entry.cancellation_class_.transform([](auto value) { return std::string(rpc_audit_cancellation_text(value)); });
  if (auto bound = bind_optional_text(connection, insert.get(), 13, cancellation, "bind audit entry cancellation class"); !bound)
    return std::unexpected(std::move(bound.error()));
  const auto termination =
      entry.stream_termination_.transform([](auto value) { return std::string(rpc_audit_stream_termination_text(value)); });
  if (auto bound = bind_optional_text(connection, insert.get(), 14, termination, "bind audit entry stream termination"); !bound)
    return std::unexpected(std::move(bound.error()));
  if (entry.rpc_request_id_) {
    if (sqlite3_bind_int64(insert.get(), 2, *entry.rpc_request_id_) != SQLITE_OK)
      return std::unexpected(sqlite_error(connection, "bind audit entry request id"));
  } else if (sqlite3_bind_null(insert.get(), 2) != SQLITE_OK) {
    return std::unexpected(sqlite_error(connection, "bind audit entry request id"));
  }
  if (sqlite3_bind_int64(insert.get(), 15, to_milliseconds(entry.created_at_)) != SQLITE_OK ||
      sqlite3_step(insert.get()) != SQLITE_DONE)
    return std::unexpected(constraint_error(connection, "insert RPC audit entry"));
  if (auto committed = transaction.commit("commit RPC audit record"); !committed)
    return std::unexpected(std::move(committed.error()));
  return {};
}

auto rpc_audit_repository::entries() const -> std::expected<std::vector<rpc_audit_entry>, error> {
  if (!_database->is_open())
    return std::unexpected(error(error_code::closed, "cannot read RPC audit entries in a closed database"));
  auto*     connection = _database->_impl->connection;
  statement query;
  if (auto prepared = query.prepare(
          connection, std::format("SELECT {} FROM rpc_audit_entries ORDER BY created_at ASC, id ASC", rpc_audit_columns));
      !prepared)
    return std::unexpected(std::move(prepared.error()));
  std::vector<rpc_audit_entry> records;
  while (true) {
    const auto step = sqlite3_step(query.get());
    if (step == SQLITE_DONE)
      break;
    if (step != SQLITE_ROW)
      return std::unexpected(sqlite_error(connection, "read RPC audit entries"));
    auto record = read_rpc_audit_row(query.get());
    if (!record)
      return std::unexpected(std::move(record.error()));
    records.push_back(std::move(*record));
  }
  return records;
}

} // namespace centurion::store
